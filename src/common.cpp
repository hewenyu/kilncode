#include "common.hpp"
#include <cerrno>
#include <ctime>
#include <system_error>

namespace kiln {
volatile std::sig_atomic_t interrupted = 0;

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
    if (key.empty()) return text;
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
        if (n <= 0) system_error("write");
        data.remove_prefix(static_cast<size_t>(n));
    }
}

void system_error(const std::string& action) {
    throw std::system_error(errno, std::generic_category(), action);
}
}
