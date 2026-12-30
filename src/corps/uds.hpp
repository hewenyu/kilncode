#pragma once
#include "core/types.hpp"
#include <memory>

namespace kilncode {
struct UnknownCorps : Error {
    using Error::Error;
};
struct RpcRejected : Error {
    Json available_levels;
    explicit RpcRejected(const std::string& message, Json levels = nullptr)
        : Error(message), available_levels(std::move(levels)) {}
};
enum class FrameStatus { Frame, WouldBlock, Eof, TooLarge };

Json discover(const Paths& paths, bool all = true, bool reap = true, size_t* omitted = nullptr);
Json find_corps(const Paths& paths, const std::string& id, bool for_resume = false, bool reap = true);
bool operator_message(const Json& message);
std::string enqueue(const fs::path& run, const std::string& to, const Json& message);
Json notify_peer(const Paths& paths, const std::string& to, const Json& message, const Pump& pump);
Json rpc(const fs::path& path, const Json& request, int timeout = 2500, const Pump& pump = {});
Fd connect_socket(const fs::path& path, bool* in_progress = nullptr, int timeout_ms = 2500);
void nonblocking(int fd);
FrameStatus read_frame_ex(int fd, std::string& bytes, std::string& out);
std::string read_frame(int fd, std::string& bytes, bool* eof = nullptr);

class Server {
    struct Connection {
        Fd fd;
        std::string input, output;
        bool subscribed = false;
        bool dead = false;
        bool eof_in = false;
        Clock::time_point active_at = Clock::now();
        Clock::time_point write_progress_at = Clock::now();
    };
    Fd listener_;
    fs::path path_;
    std::vector<Connection> peers_;
    void flush(Connection& c);

  public:
    explicit Server(const fs::path& path);
    ~Server();
    void tick(const std::function<Json(const Json&)>& handle);
    void publish(const Json& e);
};
}
