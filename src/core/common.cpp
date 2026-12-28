#include "core/common.hpp"
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <iomanip>
#include <poll.h>
#include <random>
#include <sstream>
#include <sys/stat.h>
#include <system_error>

namespace kilncode {
volatile std::sig_atomic_t interrupted = 0;
volatile std::sig_atomic_t terminating = 0;

std::string new_id() {
    std::string date = timestamp();
    std::erase_if(date, [](char c) { return c == '-' || c == ':' || c == 'Z'; });
    std::ostringstream id;
    id << date << "-" << std::hex << std::setw(8) << std::setfill('0') << std::random_device{}();
    return id.str();
}

void private_dir(const fs::path& dir) {
    fs::path target = dir.lexically_normal();
    if (target.filename().empty() && target != target.root_path()) target = target.parent_path();
    if (!target.parent_path().empty() && target.parent_path() != target)
        fs::create_directories(target.parent_path());
    if (mkdir(target.c_str(), 0700) != 0 && errno != EEXIST) system_error("create private directory");
    struct stat st{};
    if (lstat(target.c_str(), &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
        (st.st_mode & 0077) != 0)
        throw Error("directory must be private (0700): " + target.string());
}

void sync_parent(const fs::path& path) {
    auto parent = path.parent_path();
    if (parent.empty()) parent = ".";
    Fd dir(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!dir) return;
    fsync(dir.get());
}

std::string timestamp() {
    auto now = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&now, &utc);
    char buffer[32];
    std::strftime(buffer, sizeof buffer, "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buffer;
}

std::string trim(std::string_view s) {
    auto pos = s.find_first_not_of(" \r\n\t");
    if (pos == s.npos) return {};
    return std::string(s.substr(pos, s.find_last_not_of(" \r\n\t") - pos + 1));
}

std::string printable(std::string_view s) {
    std::string out;
    for (unsigned char ch : s) {
        if (ch == '\n' || ch == '\t' || (ch >= 32 && ch != 127))
            out.push_back(static_cast<char>(ch));
        else if (ch == '\r')
            out += "\\r";
        else
            out += '?';
    }
    return out;
}

std::string clip(std::string_view s, size_t limit) {
    if (s.size() <= limit) return std::string(s);
    while (limit > 0 && (static_cast<unsigned char>(s[limit]) & 0xc0) == 0x80)
        --limit;
    return std::string(s.substr(0, limit)) + "\n[truncated]";
}

std::string redact(std::string text, std::string_view key) {
    if (key.size() < 4) return text;
    size_t pos = 0;
    while ((pos = text.find(key, pos)) != text.npos) {
        text.replace(pos, key.size(), "[REDACTED]");
        pos += 10;
    }
    return text;
}

std::string dump(const Json& data, int indent) {
    return data.dump(indent, ' ', false, Json::error_handler_t::replace);
}

void write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        auto n = ::write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pfd{fd, POLLOUT, 0};
            auto rc = ::poll(&pfd, 1, 50);
            if (rc < 0 && errno != EINTR) system_error("poll write");
            if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                errno = EPIPE;
                system_error("write");
            }
            continue;
        }
        if (n <= 0) system_error("write");
        data.remove_prefix(static_cast<size_t>(n));
    }
}

void system_error(const std::string& action) {
    throw std::system_error(errno, std::generic_category(), action);
}
}
