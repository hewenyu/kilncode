#include "peers.hpp"
#include <algorithm>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <sys/file.h>
#include <thread>

namespace kiln {
namespace {
Fd locked(const fs::path& file, int mode) {
    Fd fd(open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!fd) system_error("open " + file.string());
    if (flock(fd.get(), mode) != 0) {
        if (errno == EWOULDBLOCK && (mode & LOCK_NB)) return Fd();
        system_error("lock " + file.string());
    }
    return fd;
}

fs::path inbox(const fs::path& board, const std::string& name) {
    return board / (name + ".jsonl");
}

Json messages(const fs::path& path, uintmax_t& cursor, const std::string& reply_to, bool all) {
    auto result = Json::array();
    if (!fs::exists(path)) return result;
    auto guard = locked(path, LOCK_SH);
    std::ifstream input(path);
    input.seekg(static_cast<std::streamoff>(cursor));
    std::string line;
    while (std::getline(input, line)) {
        if (input.eof()) break;
        auto msg = Json::parse(line);
        cursor += line.size() + 1;
        if (!reply_to.empty() && msg.value("reply_to", "") != reply_to) continue;
        result.push_back(std::move(msg));
        if (!all && result.size() == 8) break;
    }
    return result;
}

std::string default_name(const fs::path& root) {
    auto name = root.filename().string();
    return valid_name(name) ? name : "team";
}
}

bool valid_name(const std::string& name) {
    return !name.empty() && name.size() <= 40 &&
           name.find_first_not_of(
               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == name.npos;
}

void save_json(const fs::path& path, const Json& data) {
    auto tmp = path.string() + ".tmp";
    Fd output(open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!output) system_error("write state");
    write_all(output.get(), dump(data) + "\n");
    fs::rename(tmp, path);
}

Json read_json(const fs::path& path) {
    if (fs::is_symlink(path)) throw Error("refusing a symlinked state file");
    std::ifstream input(path);
    if (!input) throw Error("cannot read " + path.string());
    return Json::parse(input);
}

namespace {
Json registered(const fs::path& board, const std::string& name) {
    if (!name.empty() && !valid_name(name)) throw Error("invalid agent name");
    auto rows = Json::array();
    if (fs::exists(board)) {
        for (const auto& entry : fs::directory_iterator(board)) {
            auto id = entry.path().stem().string();
            if (entry.path().extension() != ".json" || !valid_name(id) ||
                (!name.empty() && name != id))
                continue;
            auto row = read_json(entry.path());
            if (row.value("name", "") != id) continue;
            row.erase("cursor");
            row["online"] = !locked(board / (id + ".lock"), LOCK_EX | LOCK_NB);
            rows.push_back(std::move(row));
        }
    }
    if (!name.empty() && rows.empty()) throw Error("unknown agent: " + name);
    std::sort(rows.begin(), rows.end(),
              [](const Json& a, const Json& b) { return a.at("name") < b.at("name"); });
    return rows;
}
}

Json peers(const Config& config, const std::string& name) {
    auto rows = registered(config.board(), name);
    if (config.worker() || name.empty()) return rows;
    auto& leader = rows.at(0);
    auto team = leader.value("team", "");
    if (!valid_name(team) || !leader.contains("workers")) return rows;
    // A named status lookup exposes only the last batch's work, never its mailboxes.
    auto& members = leader["members"] = Json::array();
    for (const auto& id : leader.at("workers").get<std::vector<std::string>>()) {
        if (!valid_name(id)) continue;
        auto file = config.home / "swarms" / team / (id + ".json");
        if (!fs::exists(file)) continue;
        auto member = read_json(file);
        if (member.at("root") != leader.at("root") || member.at("name") != id) continue;
        members.push_back({{"name", id},
                           {"status", member.at("status")},
                           {"task", clip(member.value("task", ""), 600)},
                           {"files", member.value("files", Json::array())},
                           {"changes", member.value("changes", Json::array())},
                           {"session", member.value("session", "")}});
    }
    return rows;
}

void show_peers(const Config& config, const std::string& name, bool json) {
    auto rows = peers(config, name);
    if (json) {
        std::cout << dump(rows, 2) << "\n";
        return;
    }
    if (rows.empty()) std::cout << "还没有登记的终端。\n";
    for (const auto& row : rows) {
        bool online = row.at("online");
        std::cout << (online ? "● " : "○ ") << row.at("name").get<std::string>() << "  "
                  << (online ? printable(row.value("status", "")) : "离线") << "  "
                  << printable(row.value("root", "")) << "\n";
        if (!row.value("task", "").empty())
            std::cout << "  任务  "
                      << printable(clip(row.value("task", ""), name.empty() ? 120 : 600)) << "\n";
        if (name.empty()) continue;
        if (!row.value("last", "").empty())
            std::cout << "  进度  " << printable(row.value("last", "")) << "\n";
        if (row.contains("members")) {
            for (const auto& member : row.at("members")) {
                std::cout << "  成员  " << member.at("name").get<std::string>() << "  "
                          << printable(member.value("status", "")) << "  "
                          << printable(member.value("task", "")) << "\n";
                if (!member.at("files").empty())
                    std::cout << "        可写  " << dump(member.at("files")) << "\n";
                if (!member.at("changes").empty())
                    std::cout << "        已改  " << dump(member.at("changes")) << "\n";
            }
        }
        std::cout << "  更新  " << row.value("time", "") << "  " << row.value("session", "")
                  << "\n";
    }
}

void show_mail(const Config& config, const std::string& name, bool json) {
    if (!valid_name(name)) throw Error("specify an agent name");
    uintmax_t offset = 0;
    auto rows = messages(inbox(config.board(), name), offset, "", true);
    if (json) {
        std::cout << dump(rows, 2) << "\n";
        return;
    }
    if (rows.empty()) std::cout << "收件箱为空。\n";
    for (const auto& row : rows) {
        std::cout << row.at("time").get<std::string>() << "  @"
                  << printable(row.at("from").get<std::string>()) << "  "
                  << printable(row.at("text").get<std::string>()) << "\n";
    }
}

Mailbox::Mailbox(Config& config) : board_(config.board()) {
    private_dir(board_);
    const bool automatic = config.name.empty();
    auto base = automatic ? default_name(config.root) : config.name;
    for (int i = 1; i <= 100; ++i) {
        auto id = i == 1 ? base : base.substr(0, 36) + "-" + std::to_string(i);
        if (!valid_name(id)) throw Error("agent name must be 1..40 letters, digits, _ or -");
        auto guard = locked(board_ / (id + ".lock"), LOCK_EX | LOCK_NB);
        if (!guard) {
            if (automatic) continue;
            throw Error("agent already online: " + id);
        }
        auto path = board_ / (id + ".json");
        if (fs::exists(path)) {
            state_ = read_json(path);
            if (state_.at("root") != config.root.string()) {
                if (automatic) continue;
                throw Error("agent name belongs to a different workspace: " + id);
            }
        } else {
            state_ = {{"name", id}, {"root", config.root.string()}, {"cursor", 0}};
        }
        lock_ = std::move(guard);
        config.name = id;
        update({{"status", "idle"}});
        return;
    }
    throw Error("choose a unique --name");
}

void Mailbox::update(const Json& fields) {
    state_.update(fields);
    state_["time"] = timestamp();
    save_json(board_ / (name() + ".json"), state_);
}

Json Mailbox::send(const std::string& to, const std::string& text, const std::string& kind,
                   const std::string& reply_to) {
    if (!valid_name(to)) throw Error("invalid recipient");
    if (to == name()) throw Error("cannot address yourself");
    if (trim(text).empty() || text.size() > 8192) throw Error("message must be 1..8192 bytes");
    auto peer = registered(board_, to).at(0);
    Json msg{{"id", new_id()},      {"from", name()}, {"to", to},
             {"time", timestamp()}, {"kind", kind},   {"text", text},
             {"reply_to", reply_to}};
    auto fd = locked(inbox(board_, to), LOCK_EX);
    if (lseek(fd.get(), 0, SEEK_END) < 0) system_error("seek inbox");
    write_all(fd.get(), dump(msg) + "\n");
    return {{"id", msg.at("id")}, {"to", to}, {"online", peer.at("online")}, {"queued", true}};
}

Json Mailbox::recent() const {
    uintmax_t cursor = 0;
    auto rows = messages(inbox(board_, name()), cursor, "", true);
    if (rows.size() > 8) rows.erase(rows.begin(), rows.end() - 8);
    return rows;
}

bool Mailbox::pending() const {
    std::error_code ec;
    auto size = fs::file_size(inbox(board_, name()), ec);
    return !ec && size > state_.at("cursor").get<uintmax_t>();
}

Json Mailbox::receive(int wait_seconds, bool consume, const std::string& reply_to) {
    using namespace std::chrono;
    auto until = steady_clock::now() + seconds(wait_seconds);
    auto cursor = state_.at("cursor").get<uintmax_t>();
    for (;;) {
        auto rows = messages(inbox(board_, name()), cursor, reply_to, false);
        if (!rows.empty()) {
            if (consume && reply_to.empty()) update({{"cursor", cursor}});
            return rows;
        }
        if (interrupted || steady_clock::now() >= until) return rows;
        std::this_thread::sleep_for(milliseconds(100));
    }
}
}
