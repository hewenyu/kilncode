#pragma once
#include "core/types.hpp"
#include "harness/sandbox.hpp"
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace kilncode {

// Exact Codex 1 MiB HeadTailBuffer (512 KiB head + 512 KiB tail + omitted_bytes).
class HeadTailBuffer {
    std::size_t max_bytes_;
    std::size_t head_budget_;
    std::size_t tail_budget_;
    std::string head_;
    std::deque<char> tail_;
    std::size_t omitted_bytes_ = 0;

  public:
    explicit HeadTailBuffer(std::size_t max_bytes = 1024 * 1024);
    void append(std::string_view chunk);
    std::string render() const;
    std::size_t total_bytes() const;
    std::size_t omitted_bytes() const;
    std::size_t retained_bytes() const;
    void clear();
};

struct ExecCommandRequest {
    std::string cmd;
    std::string workdir; // optional relative subdir inside workspace (validated via Files::checked)
    bool tty = true;     // true = PTY, false = pipes
    int yield_time_ms = 10000; // clamped 250..30000
    int max_output_tokens = 10000;
    bool allow_git_write = false;
    SandboxMode sandbox_mode = SandboxMode::WorkspaceWrite;
    bool isolate_network = false;
    int unit_channel = -1;
    std::function<std::string(std::string)> clean;
};

struct WriteStdinRequest {
    int session_id = 0;
    std::string chars;       // "" = poll; "\x03" = Ctrl-C (SIGINT to PGID)
    int yield_time_ms = 250; // non-empty: 250..30000; empty poll: 500..30000
    int max_output_tokens = 10000;
    std::function<std::string(std::string)> clean;
};

struct ExecResult {
    bool ok = true;       // false on non-zero exit (still returns formatted Codex output)
    bool running = false; // true if still running with session_id
    int session_id = 0;
    int exit_code = 0;
    std::string output; // Codex header: Chunk ID / Wall time / Process exited|running / Original token count / Output:
};

class PtyExecManager {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    explicit PtyExecManager(const Paths& paths, std::size_t max_sessions = 64);
    PtyExecManager(const PtyExecManager&) = delete;
    PtyExecManager& operator=(const PtyExecManager&) = delete;
    ~PtyExecManager();

    ExecResult exec_command(const ExecCommandRequest& req,
                            const std::function<void()>& pump = {},
                            const std::function<void(std::string_view)>& on_output = {});
    ExecResult write_stdin(const WriteStdinRequest& req,
                           const std::function<void()>& pump = {},
                           const std::function<void(std::string_view)>& on_output = {});
    void terminate_all(bool graceful = true);
    std::size_t active_sessions() const;
};

} // namespace kilncode
