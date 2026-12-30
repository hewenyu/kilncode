#include "harness/files.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <fnmatch.h>
#include <random>
#include <sstream>
#include <sys/stat.h>

namespace kilncode {
namespace {
std::string lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return out;
}

std::error_code sync_dir_fd(int fd) {
    if (fsync(fd) < 0 && errno != EINVAL && errno != ENOTSUP)
        return {errno, std::generic_category()};
    return {};
}

std::vector<std::string> split_segments(std::string_view path) {
    std::vector<std::string> segs;
    size_t pos = 0;
    while (pos < path.size()) {
        auto slash = path.find('/', pos);
        if (slash == path.npos) {
            if (pos < path.size()) segs.emplace_back(path.substr(pos));
            break;
        }
        if (slash > pos) segs.emplace_back(path.substr(pos, slash - pos));
        pos = slash + 1;
    }
    return segs;
}
} // namespace

bool is_private_name(std::string_view name) {
    auto lower = lower_ascii(name);
    return lower == ".git" || lower == ".kilncode" || lower == ".ssh" || lower == ".gnupg" ||
           lower == ".env" || lower == ".envrc" || lower == ".npmrc" || lower == ".netrc" ||
           lower == ".aws" || lower == ".pypirc" ||
           (lower.starts_with(".env.") && lower != ".env.example") ||
           lower.starts_with(".kiln-write-");
}

bool is_workspace_skill_relpath(std::string_view rel) {
    if (rel.empty() || rel.front() == '/' || rel.back() == '/' || rel.ends_with("/.") ||
        rel.find('\0') != rel.npos || rel.find('\\') != rel.npos)
        return false;
    std::vector<std::string_view> parts;
    size_t pos = 0;
    while (pos < rel.size()) {
        auto slash = rel.find('/', pos);
        auto seg = slash == rel.npos ? rel.substr(pos) : rel.substr(pos, slash - pos);
        if (seg == "..") return false;
        if (!seg.empty() && seg != ".") parts.push_back(seg);
        if (slash == rel.npos) break;
        pos = slash + 1;
    }
    if (parts.size() != 3 || parts[0] != ".kilncode" || parts[1] != "skills") return false;
    const auto file = parts[2];
    if (file.size() <= 3 || !file.ends_with(".md") || file.front() == '.' || is_private_name(file))
        return false;
    for (unsigned char c : file) {
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\') return false;
    }
    return true;
}

bool same_host_path(const fs::path& a, const fs::path& b) {
    auto na = a.lexically_normal();
    auto nb = b.lexically_normal();
#ifdef __APPLE__
    if (lower_ascii(na.string()) == lower_ascii(nb.string())) return true;
#endif
    return na == nb;
}

std::string normalize_glob(std::string glob) {
    while (glob.starts_with("./"))
        glob.erase(0, 2);
    while (glob.size() > 1 && glob.ends_with('/'))
        glob.pop_back();
    return glob;
}

bool match_path_glob(const std::string& glob, const std::string& path) {
    if (glob.empty()) return false;
    if (glob == ".") return true;
    if (path == glob) return true;
    if (glob.find_first_of("*?[") == std::string::npos && path.starts_with(glob + "/"))
        return true;
    auto pat_segs = split_segments(glob);
    auto path_segs = split_segments(path);
    const size_t m = pat_segs.size();
    const size_t n = path_segs.size();
    std::vector<std::vector<bool>> dp(m + 1, std::vector<bool>(n + 1, false));
    dp[0][0] = true;
    for (size_t i = 1; i <= m; ++i) {
        if (pat_segs[i - 1] == "**") {
            dp[i][0] = dp[i - 1][0];
            for (size_t j = 1; j <= n; ++j)
                dp[i][j] = dp[i - 1][j] || dp[i][j - 1];
        } else {
            for (size_t j = 1; j <= n; ++j) {
                if (dp[i - 1][j - 1] &&
                    fnmatch(pat_segs[i - 1].c_str(), path_segs[j - 1].c_str(), FNM_PATHNAME) == 0)
                    dp[i][j] = true;
            }
        }
    }
    return dp[m][n];
}

namespace {
constexpr size_t file_limit = 1024 * 1024;
}

Fd Files::open_dir(const fs::path& relative, bool create) const {
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    Fd dir(open(root_.c_str(), flags));
    if (!dir) system_error("open workspace");
    for (const auto& part : relative) {
        if (part == "." || part.empty()) continue;
        if (create && mkdirat(dir.get(), part.c_str(), 0755) != 0 && errno != EEXIST)
            system_error("create directory");
        dir = Fd(openat(dir.get(), part.c_str(), flags));
        if (!dir) system_error("open directory " + part.string());
    }
    return dir;
}

fs::path Files::checked(std::string_view name, bool allow_skill_read) const {
    if (name.empty() || name.find('\0') != name.npos) throw Error("invalid path");
    fs::path path(name);
    if (path.is_absolute()) throw Error("use a relative path inside the workspace");
    const bool skill_read = allow_skill_read && is_workspace_skill_relpath(name);
    fs::path root_real;
    if (skill_read) {
        std::error_code ec;
        root_real = fs::canonical(root_, ec);
        if (ec) root_real = root_.lexically_normal();
    }
    fs::path relative;
    size_t depth = 0;
    for (const auto& part : path) {
        if (part == "." || part.empty()) continue;
        const auto part_str = part.string();
        const bool allow_kilncode_dir = skill_read && depth == 0 && part_str == ".kilncode";
        if (part == ".." || (!allow_kilncode_dir && is_private_name(part_str)))
            throw Error("path is outside the allowed workspace");
        auto candidate = root_ / relative / part;
        auto st = fs::symlink_status(candidate);
        if (fs::is_symlink(st))
            throw Error("private directory or symbolic link is not allowed");
        if (fs::exists(st)) {
            auto real = fs::canonical(candidate);
            if (same_host_path(real, home_))
                throw Error("private directory or symbolic link is not allowed");
            if (skill_read) {
                auto under_root = real.lexically_relative(root_real);
                if (under_root.empty() || under_root == "." || under_root.is_absolute() ||
                    *under_root.begin() == "..")
                    throw Error("path is outside the allowed workspace");
            }
            relative /= real.filename();
        } else {
            if (same_host_path(candidate, home_))
                throw Error("private directory or symbolic link is not allowed");
            relative /= part;
        }
        ++depth;
    }
    if (skill_read && !is_workspace_skill_relpath(relative.generic_string()))
        throw Error("path is outside the allowed workspace");
    return relative.empty() ? fs::path(".") : relative;
}

void Files::read_chunks(const fs::path& path, size_t cap, const TextSink& consume,
                        struct stat* out_stat) const {
    auto dir = open_dir(path.parent_path());
    Fd file(
        openat(dir.get(), path.filename().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!file) system_error("open " + path.string());
    struct stat info{};
    if (fstat(file.get(), &info) < 0) system_error("stat");
    if (!S_ISREG(info.st_mode)) throw Error("expected a regular file");
    if (info.st_size > static_cast<off_t>(cap)) throw Error("file exceeds limit");
    if (out_stat) *out_stat = info;
    std::array<char, 65536> buf;
    size_t total = 0;
    for (;;) {
        auto n = ::read(file.get(), buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) system_error("read");
        if (!n) break;
        total += static_cast<size_t>(n);
        if (total > cap) throw Error("file exceeds limit");
        consume(std::string_view(buf.data(), static_cast<size_t>(n)));
    }
}

std::string Files::load(const fs::path& path, struct stat* out_stat) const {
    std::string text;
    read_chunks(path, file_limit, [&](std::string_view chunk) { text += chunk; }, out_stat);
    if (text.find('\0') != text.npos) throw Error("binary file");
    return text;
}

std::string Files::instructions() const {
    std::error_code ec;
    auto st = fs::symlink_status(root_ / "AGENTS.md", ec);
    if (ec || !fs::is_regular_file(st)) return {};
    return clip(load(checked("AGENTS.md")), 16 * 1024);
}

std::string Files::numbered(const std::string& text, const Json& args) {
    auto offset = args.value("offset", 1);
    auto count = args.value("limit", 200);
    if (offset < 1 || count < 1) throw Error("offset and limit must be positive");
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
        out += std::to_string(number) + ": " + line + "\n";
    }
    if (out.empty() && !text.empty()) throw Error("offset is past the end of the file");
    return out.empty() ? "(empty file)" : out;
}

std::error_code Files::remove_checked(const fs::path& path, const std::string& before) {
    auto relative = checked(path.string());
    auto dir = open_dir(relative.parent_path());
    if (load(relative) != before) throw Error("file changed before deletion");
    if (unlinkat(dir.get(), relative.filename().c_str(), 0) < 0) system_error("delete file");
    return sync_dir_fd(dir.get());
}

std::error_code Files::write_checked(const fs::path& path, const std::string* expected,
                                     const std::string& after,
                                     std::optional<mode_t> explicit_mode) {
    auto name = path.filename();
    bool exists = expected != nullptr;
    if (after.size() > file_limit || after.find('\0') != after.npos)
        throw Error("expected text up to 1 MiB");
    if (exists && *expected == after && !explicit_mode) return {};
    auto dir = open_dir(path.parent_path(), !exists);
    static std::atomic<uint64_t> write_seq{0};
    std::string tmp;
    Fd file;
    for (int attempt = 0; attempt < 32; ++attempt) {
        tmp = ".kiln-write-" + std::to_string(getpid()) + "-" + std::to_string(++write_seq) + "-" +
              std::to_string(std::random_device{}());
        file = Fd(openat(dir.get(), tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC,
                         explicit_mode.value_or(0644)));
        if (file) break;
        if (errno != EEXIST) system_error("create temporary file");
    }
    if (!file) system_error("create temporary file");
    try {
        write_all(file.get(), after);
        if (exists) {
            struct stat info{};
            if (fstatat(dir.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) < 0)
                system_error("stat");
            if (!S_ISREG(info.st_mode) || load(path) != *expected)
                throw Error("file changed before write");
            mode_t target_mode = explicit_mode.value_or(info.st_mode & 0777);
            if (fchmod(file.get(), target_mode) < 0) system_error("preserve file mode");
            if (fsync(file.get()) < 0) system_error("sync temporary file");
            if (renameat(dir.get(), tmp.c_str(), dir.get(), name.c_str()) < 0)
                system_error("replace file");
            return sync_dir_fd(dir.get());
        } else {
            if (explicit_mode && fchmod(file.get(), *explicit_mode) < 0)
                system_error("set file mode");
            if (fsync(file.get()) < 0) system_error("sync temporary file");
            if (linkat(dir.get(), tmp.c_str(), dir.get(), name.c_str(), 0) < 0)
                system_error("create file");
            auto err = sync_dir_fd(dir.get());
            if (unlinkat(dir.get(), tmp.c_str(), 0) < 0) return {errno, std::generic_category()};
            auto err2 = sync_dir_fd(dir.get());
            return err ? err : err2;
        }
    } catch (...) {
        unlinkat(dir.get(), tmp.c_str(), 0);
        throw;
    }
}
}
