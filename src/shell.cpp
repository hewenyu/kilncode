#include "tools.hpp"
#include <array>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>

namespace kiln {
Result shell(const Json& args) {
    using namespace std::chrono;
    const auto command = args.at("command").get<std::string>();
    const auto deadline = steady_clock::now() + seconds(args.value("timeout_seconds", 30));
    int pipes[2];
    if (pipe(pipes) != 0) system_error("pipe");
    Fd reader(pipes[0]), writer(pipes[1]);
    Fd input(open("/dev/null", O_RDONLY | O_CLOEXEC));
    if (!input || fcntl(reader.get(), F_SETFL, O_NONBLOCK) < 0) system_error("prepare shell");
    auto pid = fork();
    if (pid < 0) system_error("fork");
    if (pid == 0) {
        if (setpgid(0, 0) < 0 || dup2(input.get(), STDIN_FILENO) < 0 ||
            dup2(writer.get(), STDOUT_FILENO) < 0 || dup2(writer.get(), STDERR_FILENO) < 0)
            _exit(126);
        close(reader.get());
        close(writer.get());
        execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    setpgid(pid, pid);
    writer = Fd();
    std::string output;
    bool truncated = false;
    auto drain = [&] {
        std::array<char, 8192> buf;
        for (int i = 0; i < 32; ++i) {
            auto n = ::read(reader.get(), buf.data(), buf.size());
            if (n <= 0) return n == 0;
            auto size = static_cast<size_t>(n);
            auto kept = std::min(output_limit - output.size(), size);
            output.append(buf.data(), kept);
            if (kept < size) truncated = true;
        }
        return false;
    };
    int status{};
    std::string stop;
    for (;;) {
        bool eof = drain();
        auto done = waitpid(pid, &status, WNOHANG);
        if (done == pid) break;
        if (done < 0 && errno != EINTR) system_error("waitpid");
        if (interrupted || steady_clock::now() >= deadline) {
            stop = interrupted ? "interrupted" : "timed out";
            kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            break;
        }
        pollfd pfd{reader.get(), POLLIN, 0};
        poll(&pfd, eof ? 0 : 1, 25);
    }
    kill(-pid, SIGKILL);
    drain();
    if (WIFEXITED(status)) {
        stop +=
            (stop.empty() ? "" : ", ") + std::string("exit ") + std::to_string(WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        stop +=
            (stop.empty() ? "" : ", ") + std::string("signal ") + std::to_string(WTERMSIG(status));
    }
    if (truncated) output += "\n[truncated]";
    return {stop + "\n" + output, stop == "exit 0" ? "ok" : "error"};
}
}
