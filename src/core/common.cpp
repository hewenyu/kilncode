#include "core/common.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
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
    if (!dir) {
        if (errno == EINVAL || errno == EROFS) return;
        system_error("open parent directory " + parent.string());
    }
    while (fsync(dir.get()) < 0) {
        if (errno == EINTR) continue;
        if (errno == EINVAL || errno == EROFS) return;
        system_error("sync parent directory " + parent.string());
    }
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
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char ch = static_cast<unsigned char>(s[i]);
        if (ch < 0x80) {
            if (ch == '\n' || ch == '\t' || (ch >= 32 && ch != 127))
                out.push_back(static_cast<char>(ch));
            else if (ch == '\r')
                out += "\\r";
            else
                out += '?';
            ++i;
            continue;
        }
        auto is_cont = [](unsigned char b) { return (b & 0xc0) == 0x80; };
        if (ch >= 0xc2 && ch <= 0xdf && i + 1 < s.size()) {
            unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            if (is_cont(b1)) {
                uint32_t cp = ((ch & 0x1fu) << 6) | (b1 & 0x3fu);
                if (cp >= 0x80 && cp <= 0x9f)
                    out += '?';
                else
                    out.append(s.data() + i, 2);
                i += 2;
                continue;
            }
        } else if (ch >= 0xe0 && ch <= 0xef && i + 2 < s.size()) {
            unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if (is_cont(b1) && is_cont(b2)) {
                uint32_t cp = ((ch & 0x0fu) << 12) | ((b1 & 0x3fu) << 6) | (b2 & 0x3fu);
                if (cp >= 0x800 && !(cp >= 0xd800 && cp <= 0xdfff)) {
                    out.append(s.data() + i, 3);
                    i += 3;
                    continue;
                }
            }
        } else if (ch >= 0xf0 && ch <= 0xf4 && i + 3 < s.size()) {
            unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
            if (is_cont(b1) && is_cont(b2) && is_cont(b3)) {
                uint32_t cp = ((ch & 0x07u) << 18) | ((b1 & 0x3fu) << 12) | ((b2 & 0x3fu) << 6) |
                              (b3 & 0x3fu);
                if (cp >= 0x10000 && cp <= 0x10ffff) {
                    out.append(s.data() + i, 4);
                    i += 4;
                    continue;
                }
            }
        }
        // Reject raw 8-bit C1 control bytes (0x80..0x9f, including 0x9b CSI) and invalid UTF-8.
        out += '?';
        ++i;
    }
    return out;
}

std::string clip(std::string_view s, size_t limit) {
    if (s.size() <= limit) return std::string(s);
    while (limit > 0 && (static_cast<unsigned char>(s[limit]) & 0xc0) == 0x80)
        --limit;
    return std::string(s.substr(0, limit)) + "\n[truncated]";
}

std::string clip_middle(std::string_view s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) return std::string(s);
    if (max_bytes < 160) return clip(s, max_bytes);

    auto make_marker = [](std::size_t omitted_bytes, std::size_t omitted_lines) {
        return "\n... [truncated " + std::to_string(omitted_bytes) + " bytes / " +
               std::to_string(omitted_lines) + " lines] ...\n";
    };
    const std::size_t max_marker_len = make_marker(s.size(), s.size()).size();
    const std::size_t budget = max_bytes - max_marker_len;
    const std::size_t head_cap = budget / 2;
    const std::size_t tail_cap = budget - head_cap;
    auto is_utf8_cont = [](char c) { return (static_cast<unsigned char>(c) & 0xc0) == 0x80; };

    std::size_t head_end = head_cap;
    while (head_end > 0 && is_utf8_cont(s[head_end]))
        --head_end;
    if (head_end > 0 && s[head_end - 1] == '\n') {
        --head_end;
    } else if (head_end > 0 && s[head_end] != '\n') {
        const std::size_t window = std::min<std::size_t>(256, head_end / 4);
        const std::size_t floor = head_end - window;
        for (std::size_t i = head_end; i > floor; --i) {
            if (s[i - 1] == '\n') {
                head_end = i - 1;
                break;
            }
        }
    }

    std::size_t tail_start = s.size() - tail_cap;
    while (tail_start < s.size() && is_utf8_cont(s[tail_start]))
        ++tail_start;
    if (tail_start < s.size() && s[tail_start] == '\n') {
        ++tail_start;
    } else if (tail_start < s.size() && tail_start > 0 && s[tail_start - 1] != '\n') {
        const std::size_t rem = s.size() - tail_start;
        const std::size_t window = std::min<std::size_t>(256, rem / 4);
        const std::size_t nl = s.find('\n', tail_start);
        if (nl != std::string_view::npos && nl < tail_start + window) tail_start = nl + 1;
    }

    const std::string_view omitted = s.substr(head_end, tail_start - head_end);
    const std::size_t omitted_bytes = omitted.size();
    std::string_view line_span = omitted;
    if (!line_span.empty() && line_span.front() == '\n') line_span.remove_prefix(1);
    std::size_t omitted_lines =
        static_cast<std::size_t>(std::count(line_span.begin(), line_span.end(), '\n'));
    if (!line_span.empty() && line_span.back() != '\n') ++omitted_lines;

    std::string marker = make_marker(omitted_bytes, omitted_lines);
    std::string out;
    out.reserve(head_end + marker.size() + (s.size() - tail_start));
    out.append(s.data(), head_end);
    out.append(marker);
    out.append(s.data() + tail_start, s.size() - tail_start);
    return out;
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
        if (n == 0) {
            errno = EIO;
            system_error("write");
        }
        if (n < 0) system_error("write");
        data.remove_prefix(static_cast<size_t>(n));
    }
}

void write_all_bounded(int fd, std::string_view data, int timeout_ms, bool cancellable) {
    if (fd < 0) return;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
    while (!data.empty()) {
        if (cancellable && (interrupted || terminating)) throw Cancelled("interrupted");
        auto n = ::write(fd, data.data(), data.size());
        if (n > 0) {
            data.remove_prefix(static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) {
            if (std::chrono::steady_clock::now() >= deadline) throw Error("channel write timed out");
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) throw Error("channel write timed out");
            const auto rem =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            pollfd pfd{fd, POLLOUT, 0};
            auto rc = ::poll(&pfd, 1, static_cast<int>(std::clamp<int64_t>(rem, 1, 25)));
            if (rc < 0 && errno != EINTR) system_error("poll write");
            if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
                throw Cancelled("peer disconnected");
            continue;
        }
        if (n == 0) {
            errno = EIO;
            system_error("write");
        }
        if (n < 0 && (errno == EPIPE || errno == ECONNRESET))
            throw Cancelled("peer disconnected");
        system_error("write");
    }
}

void system_error(const std::string& action) {
    throw std::system_error(errno, std::generic_category(), action);
}
}
