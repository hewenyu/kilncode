#include "tools.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <random>
#include <sstream>
#include <sys/stat.h>

namespace kiln {
namespace {
constexpr size_t file_limit = 1024 * 1024;

bool private_name(const std::string& name) {
    return name == ".git" || name == ".kilncode" || name == ".ssh" || name == ".gnupg" ||
           name == ".env" || (name.starts_with(".env.") && name != ".env.example");
}

Fd directory(const fs::path& root, const fs::path& parent, bool create = false) {
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    Fd dir(open(root.c_str(), flags));
    if (!dir) system_error("open workspace");
    for (const auto& part : parent) {
        if (part == ".") continue;
        if (create && mkdirat(dir.get(), part.c_str(), 0755) != 0 && errno != EEXIST)
            system_error("create directory");
        dir = Fd(openat(dir.get(), part.c_str(), flags));
        if (!dir) system_error("open directory " + part.string());
    }
    return dir;
}

std::string numbered(std::string_view path, size_t number, std::string_view line) {
    return std::string(path) + std::to_string(number) + ": " + std::string(line) + "\n";
}
}

fs::path Files::checked(std::string_view name) const {
    if (name.empty() || name.find('\0') != name.npos) throw Error("invalid path");
    fs::path path(name);
    if (path.is_absolute()) throw Error("use a relative path inside the workspace");
    fs::path relative;
    for (const auto& part : path) {
        if (part == "." || part.empty()) continue;
        if (part == ".." || private_name(part.string()))
            throw Error("path is outside the allowed workspace");
        relative /= part;
        auto full = config_.root / relative;
        if (full == config_.home || fs::is_symlink(fs::symlink_status(full)))
            throw Error("private directory or symbolic link is not allowed");
    }
    return relative.empty() ? fs::path(".") : relative;
}

std::string Files::load(const fs::path& path) const {
    auto dir = directory(config_.root, path.parent_path());
    Fd file(
        openat(dir.get(), path.filename().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!file) system_error("open " + path.string());
    struct stat info{};
    if (fstat(file.get(), &info) < 0) system_error("stat");
    if (!S_ISREG(info.st_mode)) throw Error("expected a regular file");
    if (info.st_size > static_cast<off_t>(file_limit)) throw Error("file exceeds 1 MiB");
    std::array<char, 8192> buf;
    std::string text;
    for (;;) {
        auto n = ::read(file.get(), buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) system_error("read");
        if (!n) break;
        text.append(buf.data(), static_cast<size_t>(n));
        if (text.size() > file_limit) throw Error("file exceeds 1 MiB");
    }
    if (text.find('\0') != text.npos) throw Error("binary file");
    return text;
}

std::string Files::instructions() const {
    if (!fs::exists(config_.root / "AGENTS.md")) return {};
    return clip(load(checked("AGENTS.md")), 16 * 1024);
}

std::string Files::list(const Json& args) const {
    auto path = checked(args.value("path", "."));
    std::vector<std::string> entries;
    bool more = false;
    for (const auto& item :
         fs::directory_iterator(path == "." ? config_.root : config_.root / path)) {
        auto name = item.path().filename().string();
        if (private_name(name) || item.is_symlink() || item.path() == config_.home) continue;
        if (entries.size() == 500) {
            more = true;
            break;
        }
        entries.push_back(name + (item.is_directory() ? "/" : ""));
    }
    std::sort(entries.begin(), entries.end());
    std::string out;
    for (const auto& name : entries)
        out += name + "\n";
    if (more) out += "[first 500 entries only]\n";
    return out.empty() ? "(empty directory)" : out;
}

std::string Files::read(const Json& args) {
    auto path = checked(args.at("path").get<std::string>());
    auto text = load(path);
    auto offset = args.value("offset", 1);
    auto count = args.value("limit", 200);
    std::istringstream stream(text);
    std::string line, out;
    int number = 0;
    while (std::getline(stream, line)) {
        ++number;
        if (number < offset) continue;
        if (number >= offset + count || out.size() >= output_limit) {
            out += "[more lines: offset=" + std::to_string(number) + "]\n";
            break;
        }
        out += numbered("", number, line);
    }
    if (out.empty() && !text.empty()) throw Error("offset is past the end of the file");
    if (snapshots_.size() >= 32) snapshots_.erase(snapshots_.begin());
    snapshots_[path.string()] = std::move(text);
    return out.empty() ? "(empty file)" : out;
}

std::string Files::search(const Json& args) const {
    auto start = checked(args.value("path", "."));
    auto query = args.at("query").get<std::string>();
    if (query.empty() || query.find('\n') != query.npos)
        throw Error("query must be a nonempty single line");
    std::string out;
    int matches = 0, files = 0, skipped = 0;
    size_t bytes = 0;
    auto scan = [&](const fs::path& path) {
        std::string text;
        try {
            text = load(path);
        } catch (const std::exception&) {
            ++skipped;
            return;
        }
        bytes += text.size();
        std::istringstream stream(std::move(text));
        std::string line;
        int number = 0;
        while (std::getline(stream, line)) {
            ++number;
            if (line.find(query) == line.npos) continue;
            out += numbered(path.string() + ":", number, clip(line, 1000));
            if (++matches >= 100 || out.size() >= output_limit) break;
        }
    };
    auto root = start == "." ? config_.root : config_.root / start;
    if (fs::is_regular_file(root)) {
        scan(start);
    } else {
        for (fs::recursive_directory_iterator
                 it(root, fs::directory_options::skip_permission_denied),
             end;
             it != end; ++it) {
            if (interrupted) throw Error("interrupted");
            const auto& item = *it;
            auto name = item.path().filename().string();
            if (private_name(name) || item.is_symlink() || item.path() == config_.home ||
                (item.is_directory() && (name == "node_modules" || name == "build" ||
                                         name == "dist" || name == ".venv" || name == "target"))) {
                it.disable_recursion_pending();
                continue;
            }
            if (!item.is_regular_file()) continue;
            scan(item.path().lexically_relative(config_.root));
            if (++files >= 5000 || bytes >= 64 * 1024 * 1024 || matches >= 100 ||
                out.size() >= output_limit) {
                out += "[search limit reached; narrow the path]\n";
                break;
            }
        }
    }
    if (out.empty()) out = "(no matches)\n";
    if (skipped)
        out += "[skipped " + std::to_string(skipped) + " unreadable, large or binary files]";
    return out;
}

Result Files::change(const Json& args, bool edit) {
    auto path = checked(args.at("path").get<std::string>());
    if (config_.worker() &&
        std::find(config_.owned.begin(), config_.owned.end(), path.string()) == config_.owned.end())
        throw Error("outside assigned files; ask the leader to reassign this path");
    auto name = path.filename();
    if (path == ".") throw Error("expected a file path");
    bool exists = fs::exists(config_.root / path);
    std::string before, after;
    if (exists) {
        auto seen = snapshots_.find(path.string());
        if (seen == snapshots_.end())
            throw Error("use read_file before modifying an existing file");
        before = load(path);
        if (before != seen->second) throw Error("file changed since read_file; read it again");
    } else if (edit || snapshots_.contains(path.string())) {
        throw Error("file is missing; check the path before writing");
    }
    if (edit) {
        auto old = args.at("old_text").get<std::string>();
        auto at = before.find(old);
        if (old.empty() || at == before.npos || before.find(old, at + 1) != before.npos)
            throw Error("old_text must match exactly once; include surrounding lines");
        after = before;
        after.replace(at, old.size(), args.at("new_text").get<std::string>());
    } else {
        after = args.at("content").get<std::string>();
    }
    if (after.size() > file_limit || after.find('\0') != after.npos)
        throw Error("expected text up to 1 MiB");
    if (exists && before == after) return {"No change to " + path.string()};
    auto dir = directory(config_.root, path.parent_path(), !exists);
    const auto tmp = ".kiln-write-" + std::to_string(std::random_device{}());
    Fd file(openat(dir.get(), tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644));
    if (!file) system_error("create temporary file");
    try {
        write_all(file.get(), after);
        if (exists) {
            struct stat info{};
            if (fstatat(dir.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) < 0)
                system_error("stat");
            if (!S_ISREG(info.st_mode) || load(path) != before)
                throw Error("file changed before write");
            if (fchmod(file.get(), info.st_mode & 0777) < 0) system_error("preserve file mode");
            if (renameat(dir.get(), tmp.c_str(), dir.get(), name.c_str()) < 0)
                system_error("replace file");
        } else {
            if (linkat(dir.get(), tmp.c_str(), dir.get(), name.c_str(), 0) < 0)
                system_error("create file");
            if (unlinkat(dir.get(), tmp.c_str(), 0) < 0) system_error("remove temporary link");
        }
    } catch (...) {
        unlinkat(dir.get(), tmp.c_str(), 0);
        throw;
    }
    if (snapshots_.size() >= 32) snapshots_.erase(snapshots_.begin());
    snapshots_[path.string()] = after;
    return {"Wrote " + std::to_string(after.size()) + " bytes to " + path.string(), "ok", true};
}
}
