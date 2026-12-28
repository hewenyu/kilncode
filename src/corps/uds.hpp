#pragma once
#include "core/types.hpp"
#include <memory>

namespace kilncode {
Json discover(const Paths& paths, bool all = true);
Json find_corps(const Paths& paths, const std::string& id, bool for_resume = false);
std::string enqueue(const fs::path& run, const std::string& to, const Json& message);
Json notify_peer(const Paths& paths, const std::string& to, const Json& message, const Pump& pump);
Json rpc(const fs::path& path, const Json& request, int timeout = 2500, const Pump& pump = {});
Fd connect_socket(const fs::path& path);
void nonblocking(int fd);
std::string read_frame(int fd, std::string& bytes, bool* eof = nullptr);

class Server {
    struct Connection {
        Fd fd;
        std::string input, output;
        bool subscribed = false;
        bool dead = false;
        bool eof_in = false;
        Clock::time_point active_at = Clock::now();
    };
    Fd listener_;
    fs::path path_;
    pid_t owner_;
    std::vector<Connection> peers_;
    void flush(Connection& c);

  public:
    explicit Server(const fs::path& path);
    ~Server();
    void tick(const std::function<Json(const Json&)>& handle);
    void publish(const Json& e);
    void detach();
};
}
