#pragma once
#include "corps/commander.hpp"
#include <csignal>
#include <semaphore>
#include <string>
#include <thread>

namespace kilncode {

// Fork once, before taking any session locks or starting libcurl. The child owns
// the entire session (including a live HTTP transfer). Only the small waiter
// has to exit to give the shell its prompt back.
class Foreground {
    Fd link_;
    std::thread watch_;
    std::binary_semaphore synced_{0};
    struct sigaction interrupt_{}, user_{};

    static char receive(int fd);
    static void send(int fd, char c);
    [[noreturn]] static void wait_for(pid_t child, int fd, const sigset_t& mask);
    void release(char request);

  public:
    explicit Foreground(const Options& opt);
    ~Foreground();
    pid_t pid() const;
    // A signal already sent to the public PID may still be pending there
    // when the HTTP response arrives. Drain it before committing the result.
    void sync_signals();
    void detach(const std::string& id);
};

void apply_unit_report(Json& row, const Json& result);

} // namespace kilncode
