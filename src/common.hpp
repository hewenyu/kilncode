#pragma once

#include <csignal>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace kiln {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Events = std::vector<Json>;
using TextSink = std::function<void(std::string_view)>;
using Error = std::runtime_error;

enum class Permission { Ask, ReadOnly, Yes };

struct Config {
    fs::path root, home;
    std::string base_url = "https://2api.i6dc.com";
    std::string model = "deepseek-v4.1-flash";
    std::string protocol = "responses";
    std::string api_key;
    Permission permission = Permission::Ask;
    int max_steps = 24;
    bool save = true;
    std::string name, team, parent;
    std::vector<std::string> owned;
    bool swarm = false;
    bool answering = false;
    bool worker() const { return !team.empty(); }
    fs::path board() const { return worker() ? home / "swarms" / team : home / "agents"; }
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
        std::swap(fd_, other.fd_);
        return *this;
    }
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
};

extern volatile std::sig_atomic_t interrupted;
constexpr size_t output_limit = 24 * 1024;
std::string timestamp();
std::string new_id();
void private_dir(const fs::path& path);
std::string trim(std::string_view text);
std::string printable(std::string_view text);
std::string clip(std::string_view text, size_t limit = output_limit);
std::string redact(std::string text, std::string_view key);
std::string dump(const Json& data, int indent = -1);
void write_all(int fd, std::string_view data);
[[noreturn]] void system_error(const std::string& action);
}
