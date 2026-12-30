#pragma once

#include <csignal>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace kilncode {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Events = std::vector<Json>;
using TextSink = std::function<void(std::string_view)>;
using Error = std::runtime_error;
struct TransportError : Error {
    std::optional<int> retry_after_ms;
    explicit TransportError(const std::string& msg,
                            std::optional<int> retry_after = std::nullopt)
        : Error(msg), retry_after_ms(retry_after) {}
};
struct Cancelled : Error {
    using Error::Error;
};

enum class ProtocolKind { OpenAIResponses, AnthropicMessages };
struct TransportOptions {
    std::string base_url;
    ProtocolKind protocol = ProtocolKind::OpenAIResponses;
    std::string api_key;
    bool anonymous = false;
    std::string endpoint_path;
    bool append_v1 = true;
    bool allow_internal_http = false;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string query_suffix;
    std::string auth_label;
    std::vector<std::string> secret_values;
    std::function<void()> pump;
};

class Fd {
    int fd_;

  public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() {
        if (fd_ >= 0) ::close(fd_);
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) ::close(fd_);
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    }
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
};

extern volatile std::sig_atomic_t interrupted;
extern volatile std::sig_atomic_t terminating;
constexpr size_t output_limit = 24 * 1024;
std::string timestamp();
std::string new_id();
void private_dir(const fs::path& path);
void sync_parent(const fs::path& path);
std::string trim(std::string_view text);
std::string printable(std::string_view text);
std::string clip(std::string_view text, size_t limit = output_limit);
std::string clip_middle(std::string_view s, std::size_t max_bytes = output_limit);
std::string redact(std::string text, std::string_view key);
std::string dump(const Json& data, int indent = -1);
void write_all(int fd, std::string_view data);
void write_all_bounded(int fd, std::string_view data, int timeout_ms, bool cancellable = true);
[[noreturn]] void system_error(const std::string& action);
}
