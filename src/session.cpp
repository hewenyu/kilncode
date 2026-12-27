#include "session.hpp"
#include <algorithm>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>

namespace kiln {
std::string new_id() {
    std::string date = timestamp();
    std::erase_if(date, [](char c) { return c == '-' || c == ':' || c == 'Z'; });
    std::ostringstream id;
    id << date << "-" << std::hex << std::setw(8) << std::setfill('0') << std::random_device{}();
    return id.str();
}

namespace {
void lock(int fd) {
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) throw Error("session is in use by another process");
}

fs::path storage(const Config& config) {
    auto dir = config.home / "sessions";
    private_dir(dir);
    return dir;
}

Json parse_event(const std::string& line, const fs::path& file) {
    auto data = Json::parse(line, nullptr, false);
    if (!data.is_object() || !data.contains("type"))
        throw Error("invalid session record in " + file.string());
    return data;
}
}

std::vector<Recording> recordings(const Config& config) {
    std::vector<Recording> files;
    auto dir = config.home / "sessions";
    if (!fs::exists(dir)) return files;
    for (const auto& item : fs::directory_iterator(storage(config))) {
        if (item.is_symlink() || !item.is_regular_file() || item.path().extension() != ".jsonl")
            continue;
        std::ifstream input(item.path());
        std::string line;
        if (!std::getline(input, line)) continue;
        auto header = Json::parse(line, nullptr, false);
        if (!header.is_object() || header.value("type", "") != "session" ||
            header.value("root", "") != config.root.string())
            continue;
        auto id = item.path().stem().string();
        if (header.value("id", "") != id) continue;
        files.push_back({id, item.path(), item.last_write_time(), header.value("role", "main"),
                         header.value("agent", "")});
    }
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return a.updated > b.updated || (a.updated == b.updated && a.id > b.id);
    });
    return files;
}

Recording find_session(const Config& config, const std::string& id) {
    for (const auto& rec : recordings(config)) {
        if (rec.id == id || (id == "last" && rec.role == "main" &&
                             (config.name.empty() || rec.agent == config.name)))
            return rec;
    }
    throw Error("session not found in this workspace: " + id);
}

Events read_events(const Recording& recording, bool strict) {
    std::ifstream input(recording.file);
    if (!input) throw Error("cannot read session " + recording.id);
    Events events;
    std::string line;
    while (std::getline(input, line)) {
        try {
            if (input.eof()) throw Error("incomplete last line in " + recording.file.string());
            events.push_back(parse_event(line, recording.file));
        } catch (const Error& e) {
            if (strict || events.empty()) throw;
            std::cerr << "kilncode: " << printable(e.what()) << " (using complete records only)\n";
            break;
        }
    }
    if (input.bad() || events.empty() || events.front().value("schema", 0) != 1)
        throw Error("unreadable or unsupported session " + recording.id);
    return events;
}

void private_dir(const fs::path& dir) {
    fs::create_directories(dir.parent_path());
    if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) system_error("create private directory");
    struct stat st{};
    if (lstat(dir.c_str(), &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
        (st.st_mode & 0077) != 0)
        throw Error("directory must be private (0700): " + dir.string());
}

void Session::start(const std::string& instructions, const Json& tools) {
    auto id = new_id();
    if (config_.save) {
        auto file = storage(config_) / (id + ".jsonl");
        log_ = Fd(open(file.c_str(),
                       O_CREAT | O_EXCL | O_APPEND | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!log_) system_error("create session");
        lock(log_.get());
    }
    events_.clear();
    append({{"type", "session"},
            {"schema", 1},
            {"agent", config_.name},
            {"team", config_.team},
            {"parent", config_.parent},
            {"role", config_.worker()    ? "worker"
                     : config_.answering ? "reply"
                                         : "main"},
            {"id", id},
            {"root", config_.root.string()},
            {"instructions", redact(instructions, config_.api_key)},
            {"tools", tools}});
}

void Session::reset() {
    log_ = Fd();
    events_.clear();
}

void Session::refresh(const std::string& instructions, const Json& tools) {
    auto current = redact(instructions, config_.api_key);
    for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
        if (it->at("type") != "setup" && it->at("type") != "session") continue;
        if (it->at("tools") == tools && it->at("instructions") == current) return;
        break;
    }
    append({{"type", "setup"}, {"instructions", current}, {"tools", tools}});
}

void Session::resume(const std::string& id) {
    auto recording = find_session(config_, id);
    if (recording.role != "main") throw Error("worker and reply logs are view-only");
    Fd file(open(recording.file.c_str(), O_APPEND | O_WRONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!file) system_error("open session");
    lock(file.get());
    auto loaded = read_events(recording);
    if (loaded.front().at("root") != config_.root.string()) throw Error("workspace mismatch");
    log_ = std::move(file);
    events_ = std::move(loaded);
    std::set<std::string> completed;
    for (size_t i = events_.size(); i-- > 1;) {
        if (events_[i].at("type") == "tool") completed.insert(events_[i].at("call_id"));
        if (events_[i].at("type") != "assistant") continue;
        auto calls = events_[i].at("calls");
        for (const auto& call : calls) {
            if (!completed.contains(call.at("id").get<std::string>()))
                append({{"type", "tool"},
                        {"call_id", call.at("id")},
                        {"name", call.at("name")},
                        {"status", "unknown"},
                        {"content", "Interrupted. Check state before retrying."}});
        }
        break;
    }
}

void Session::append(Json event) {
    event["time"] = timestamp();
    if (log_) write_all(log_.get(), dump(event) + "\n");
    events_.push_back(std::move(event));
}
}
