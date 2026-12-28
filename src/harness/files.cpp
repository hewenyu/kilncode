#include "harness/files.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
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
} // namespace

bool is_private_name(std::string_view name) {
    auto lower = lower_ascii(name);
    return lower == ".git" || lower == ".kilncode" || lower == ".ssh" || lower == ".gnupg" ||
           lower == ".env" || (lower.starts_with(".env.") && lower != ".env.example") ||
           lower.starts_with(".kiln-write-");
}

namespace {
constexpr size_t file_limit = 1024 * 1024;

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

}

fs::path Files::checked(std::string_view name) const {
    if (name.empty() || name.find('\0') != name.npos) throw Error("invalid path");
    fs::path path(name);
    if (path.is_absolute()) throw Error("use a relative path inside the workspace");
    fs::path relative;
    for (const auto& part : path) {
        if (part == "." || part.empty()) continue;
        if (part == ".." || is_private_name(part.string()))
            throw Error("path is outside the allowed workspace");
        auto candidate = root_ / relative / part;
        auto st = fs::symlink_status(candidate);
        if (fs::is_symlink(st))
            throw Error("private directory or symbolic link is not allowed");
        if (fs::exists(st)) {
            auto real = fs::canonical(candidate);
            if (real == home_)
                throw Error("private directory or symbolic link is not allowed");
            relative /= real.filename();
        } else {
#ifdef __APPLE__
            if (lower_ascii(candidate.string()) == lower_ascii(home_.string()))
                throw Error("private directory or symbolic link is not allowed");
#endif
            if (candidate == home_)
                throw Error("private directory or symbolic link is not allowed");
            relative /= part;
        }
    }
    return relative.empty() ? fs::path(".") : relative;
}

std::string Files::load_raw(const fs::path& path, size_t cap) const {
    auto dir = directory(root_, path.parent_path());
    Fd file(
        openat(dir.get(), path.filename().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!file) system_error("open " + path.string());
    struct stat info{};
    if (fstat(file.get(), &info) < 0) system_error("stat");
    if (!S_ISREG(info.st_mode)) throw Error("expected a regular file");
    if (info.st_size > static_cast<off_t>(cap)) throw Error("file exceeds limit");
    std::array<char, 8192> buf;
    std::string text;
    for (;;) {
        auto n = ::read(file.get(), buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) system_error("read");
        if (!n) break;
        text.append(buf.data(), static_cast<size_t>(n));
        if (text.size() > cap) throw Error("file exceeds limit");
    }
    return text;
}

std::string Files::load(const fs::path& path) const {
    auto text = load_raw(path, file_limit);
    if (text.find('\0') != text.npos) throw Error("binary file");
    return text;
}

std::string Files::instructions() const {
    if (!fs::exists(root_ / "AGENTS.md")) return {};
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

void Files::remove_checked(const fs::path& path, const std::string& before) {
    auto relative = checked(path.string());
    auto dir = directory(root_, relative.parent_path());
    if (load(relative) != before) throw Error("file changed before deletion");
    if (unlinkat(dir.get(), relative.filename().c_str(), 0) < 0) system_error("delete file");
    fsync(dir.get());
}

std::error_code Files::write_checked(const fs::path& path, const std::string* expected,
                                     const std::string& after,
                                     std::optional<mode_t> explicit_mode) {
    auto name = path.filename();
    bool exists = expected != nullptr;
    if (after.size() > file_limit || after.find('\0') != after.npos)
        throw Error("expected text up to 1 MiB");
    if (exists && *expected == after && !explicit_mode) return {};
    auto dir = directory(root_, path.parent_path(), !exists);
    const auto tmp = ".kiln-write-" + std::to_string(std::random_device{}());
    Fd file(openat(dir.get(), tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC,
                   explicit_mode.value_or(0644)));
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
            fsync(dir.get());
        } else {
            if (explicit_mode && fchmod(file.get(), *explicit_mode) < 0)
                system_error("set file mode");
            if (fsync(file.get()) < 0) system_error("sync temporary file");
            if (linkat(dir.get(), tmp.c_str(), dir.get(), name.c_str(), 0) < 0)
                system_error("create file");
            fsync(dir.get());
            if (unlinkat(dir.get(), tmp.c_str(), 0) < 0) return {errno, std::generic_category()};
            fsync(dir.get());
        }
    } catch (...) {
        unlinkat(dir.get(), tmp.c_str(), 0);
        throw;
    }
    return {};
}
}
