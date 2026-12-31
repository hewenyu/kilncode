#include "harness/pty_exec.hpp"
#include "harness/files.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iomanip>
#include <map>
#include <mutex>
#include <poll.h>
#include <random>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <termios.h>
#include <thread>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

extern char** environ;

namespace kilncode {
namespace {

constexpr int kMinExecYieldMs = 250;
constexpr int kMaxExecYieldMs = 30000;
constexpr int kMinWriteYieldMs = 250;
constexpr int kMinPollYieldMs = 500;
constexpr int kMaxStdinYieldMs = 30000;
constexpr int kPostExitCloseWaitMs = 50;
constexpr int kPollSliceMs = 25;
constexpr size_t kStreamDeltaCap = 8192;

void set_cloexec_and_nonblock(int fd, bool nonblock) {
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) system_error("fcntl FD_CLOEXEC");
    if (nonblock) {
        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
            system_error("fcntl O_NONBLOCK");
    }
}

Fd lift_fd_cloexec(int fd) {
    if (fd >= 3) {
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) system_error("fcntl FD_CLOEXEC");
        return Fd(fd);
    }
    int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (moved < 0) system_error("fcntl F_DUPFD_CLOEXEC");
    ::close(fd);
    return Fd(moved);
}

struct PipePair {
    Fd r, w;
    PipePair() {
        int fds[2];
        if (::pipe(fds) != 0) system_error("open pipe");
        r = lift_fd_cloexec(fds[0]);
        w = lift_fd_cloexec(fds[1]);
    }
};

struct PtyPair {
    Fd master, slave;
};

PtyPair open_pty_pair() {
    int raw_master = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (raw_master < 0) system_error("posix_openpt");
    Fd master = lift_fd_cloexec(raw_master);
    if (::grantpt(master.get()) != 0) system_error("grantpt");
    if (::unlockpt(master.get()) != 0) system_error("unlockpt");

    std::string slave_path;
#ifdef __linux__
    char name_buf[256]{};
    if (::ptsname_r(master.get(), name_buf, sizeof(name_buf)) != 0) system_error("ptsname_r");
    slave_path = name_buf;
#else
    static std::mutex pts_mu;
    std::lock_guard<std::mutex> lock(pts_mu);
    const char* name = ::ptsname(master.get());
    if (!name || !*name) system_error("ptsname");
    slave_path = name;
#endif

    struct winsize ws{};
    ws.ws_row = 24;
    ws.ws_col = 80;
    (void)::ioctl(master.get(), TIOCSWINSZ, &ws);

    int raw_slave = ::open(slave_path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (raw_slave < 0) system_error("open pty slave");
    Fd slave = lift_fd_cloexec(raw_slave);
    set_cloexec_and_nonblock(master.get(), true);
    return {std::move(master), std::move(slave)};
}

std::string random_chunk_id() {
    static std::mutex rng_mu;
    static std::mt19937 rng{std::random_device{}()};
    uint32_t val = 0;
    {
        std::lock_guard<std::mutex> lock(rng_mu);
        val = rng() & 0xffffffu;
    }
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%06x", val);
    return buf;
}

size_t utf8_safe_prefix_len(std::string_view s, size_t max_len) {
    if (s.size() <= max_len) return s.size();
    size_t cut = max_len;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xc0) == 0x80)
        --cut;
    return cut == 0 ? max_len : cut;
}

std::vector<std::string> build_exec_env(const std::vector<std::string>& extra_overrides) {
    static constexpr const char* kCodexOverlay[] = {
        "NO_COLOR=1",   "TERM=dumb",     "COLORTERM=",    "LANG=C.UTF-8",  "LC_CTYPE=C.UTF-8",
        "LC_ALL=C.UTF-8", "PAGER=cat",   "GIT_PAGER=cat", "GH_PAGER=cat",
    };
    std::map<std::string, std::string> merged;
    auto apply = [&](std::string_view entry) {
        auto eq = entry.find('=');
        if (eq != entry.npos)
            merged[std::string(entry.substr(0, eq))] = std::string(entry.substr(eq + 1));
    };
    for (char** p = environ; p && *p; ++p)
        apply(*p);
    for (const char* entry : kCodexOverlay)
        apply(entry);
    for (const auto& entry : extra_overrides)
        apply(entry);

    std::vector<std::string> out;
    out.reserve(merged.size());
    for (const auto& [k, v] : merged)
        out.push_back(k + "=" + v);
    return out;
}

int exit_code_from_siginfo(const siginfo_t& info) {
    if (info.si_code == CLD_EXITED) return info.si_status;
    if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) return 128 + info.si_status;
    return 1;
}

int exit_code_from_status(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

[[noreturn]] void child_fail(int err_w_fd, int err, int exit_status) noexcept {
    if (::write(err_w_fd, &err, sizeof(err)) < 0) {
    }
    ::_exit(exit_status);
}

std::string format_codex_exec_output(const std::string& chunk_id, double wall_secs, bool exited,
                                     int exit_code, int session_id, size_t total_raw_bytes,
                                     std::string body, int max_output_tokens,
                                     const std::function<std::string(std::string)>& clean) {
    if (clean) body = clean(std::move(body));
    const int clamped_tokens = std::clamp(max_output_tokens, 64, 100000);
    const size_t byte_budget =
        std::min<size_t>(static_cast<size_t>(clamped_tokens) * 4, 1024 * 1024);
    const size_t original_tokens = (total_raw_bytes + 3) / 4;

    std::ostringstream hdr;
    hdr << "Chunk ID: " << chunk_id << "\n"
        << "Wall time: " << std::fixed << std::setprecision(4) << wall_secs << " seconds\n";
    if (exited)
        hdr << "Process exited with code " << exit_code << "\n";
    else
        hdr << "Process running with session ID " << session_id << "\n";
    hdr << "Original token count: " << original_tokens << "\nOutput:\n";

    if (body.size() > byte_budget) body = clip_middle(body, byte_budget);
    return hdr.str() + body;
}

struct Session {
    int id = 0;
    pid_t pid = -1;
    bool tty = true;
    int unit_channel = -1;
    Fd io_fd;
    std::shared_ptr<SandboxHold> sandbox_hold;
    HeadTailBuffer pending{1024 * 1024};
    bool stream_enabled = false;
    std::string stream_queue;
    bool closing = false;
    bool io_eof = false;
    bool exited = false;
    bool reaped = false;
    int exit_code = 0;
    Clock::time_point exit_time{};
    Clock::time_point last_used = Clock::now();
    bool busy = false;
};

// Non-blocking WNOWAIT probe: pins zombie leader until finalize_reap emits group_closed + waitpid.
bool probe_exited(Session& sess) {
    if (sess.exited || sess.pid <= 0) return sess.exited;
    siginfo_t info{};
    int wrc = ::waitid(P_PID, static_cast<id_t>(sess.pid), &info, WEXITED | WNOHANG | WNOWAIT);
    if (wrc == 0 && info.si_pid == sess.pid) {
        sess.exited = true;
        sess.exit_code = exit_code_from_siginfo(info);
        sess.exit_time = Clock::now();
        return true;
    }
    if (wrc < 0 && errno == ECHILD) {
        sess.exited = true;
        sess.exit_code = 0;
        sess.exit_time = Clock::now();
        return true;
    }
    return false;
}

} // namespace

// --- HeadTailBuffer ---

HeadTailBuffer::HeadTailBuffer(std::size_t max_bytes)
    : max_bytes_(max_bytes), head_budget_(max_bytes / 2), tail_budget_(max_bytes - head_budget_) {}

void HeadTailBuffer::append(std::string_view chunk) {
    if (chunk.empty()) return;
    if (max_bytes_ == 0) {
        omitted_bytes_ += chunk.size();
        return;
    }
    if (head_.size() < head_budget_) {
        const size_t take = std::min(head_budget_ - head_.size(), chunk.size());
        head_.append(chunk.data(), take);
        chunk.remove_prefix(take);
    }
    if (chunk.empty()) return;
    if (tail_budget_ == 0) {
        omitted_bytes_ += chunk.size();
        return;
    }
    const size_t remaining_tail = tail_budget_ - tail_.size();
    if (chunk.size() > remaining_tail) {
        const size_t excess = chunk.size() - remaining_tail;
        omitted_bytes_ += excess;
        if (excess >= tail_.size()) {
            const size_t skip = excess - tail_.size();
            tail_.clear();
            chunk.remove_prefix(skip);
        } else {
            tail_.erase(tail_.begin(), tail_.begin() + static_cast<std::ptrdiff_t>(excess));
        }
    }
    tail_.insert(tail_.end(), chunk.begin(), chunk.end());
}

std::string HeadTailBuffer::render() const {
    std::string out;
    if (omitted_bytes_ == 0) {
        out.reserve(head_.size() + tail_.size());
        out.append(head_);
        out.append(tail_.begin(), tail_.end());
        return out;
    }
    std::string marker = "\n... " + std::to_string(omitted_bytes_) + " bytes omitted ...\n";
    out.reserve(head_.size() + marker.size() + tail_.size());
    out.append(head_);
    out.append(marker);
    out.append(tail_.begin(), tail_.end());
    return out;
}

std::size_t HeadTailBuffer::total_bytes() const { return retained_bytes() + omitted_bytes_; }
std::size_t HeadTailBuffer::omitted_bytes() const { return omitted_bytes_; }
std::size_t HeadTailBuffer::retained_bytes() const { return head_.size() + tail_.size(); }
void HeadTailBuffer::clear() {
    head_.clear();
    tail_.clear();
    omitted_bytes_ = 0;
}

// --- PtyExecManager::Impl ---

struct PtyExecManager::Impl {
    Paths paths;
    std::size_t max_sessions = 64;
    mutable std::mutex mu;
    std::condition_variable cv;
    std::map<int, std::shared_ptr<Session>> sessions;
    PipePair wake_pipe;
    std::thread drainer;
    bool drainer_running = false;
    bool stopping = false;
    uint64_t drain_cycle = 0;
    std::mt19937 id_rng{std::random_device{}()};

    Impl(const Paths& p, std::size_t max_s) : paths(p), max_sessions(std::max<size_t>(1, max_s)) {
        set_cloexec_and_nonblock(wake_pipe.r.get(), true);
        set_cloexec_and_nonblock(wake_pipe.w.get(), true);
    }

    ~Impl() {
        terminate_all(true);
        {
            std::lock_guard<std::mutex> lock(mu);
            stopping = true;
            wake_drainer_locked();
        }
        if (drainer.joinable()) drainer.join();
    }

    void wake_drainer_locked() {
        if (!wake_pipe.w) return;
        const char b = 1;
        if (::write(wake_pipe.w.get(), &b, 1) < 0) {
        }
    }

    void ensure_drainer_started_locked() {
        if (drainer_running || stopping) return;
        drainer_running = true;
        drainer = std::thread([this] { drain_loop(); });
    }

    void wait_drainer_quiesce(std::unique_lock<std::mutex>& lock) {
        if (!drainer_running) return;
        const uint64_t target = drain_cycle + 1;
        wake_drainer_locked();
        cv.wait(lock, [&] { return !drainer_running || drain_cycle >= target; });
    }

    int alloc_session_id_locked() {
        std::uniform_int_distribution<int> dist(1000, 99999);
        for (int attempt = 0; attempt < 256; ++attempt) {
            int cand = dist(id_rng);
            if (!sessions.contains(cand)) return cand;
        }
        int cand = 1000;
        while (sessions.contains(cand))
            ++cand;
        return cand;
    }

    void drain_loop() {
        std::array<char, 8192> buf{};
        std::vector<std::shared_ptr<Session>> watched;
        std::vector<pollfd> pfds;

        for (;;) {
            watched.clear();
            pfds.clear();
            {
                std::lock_guard<std::mutex> lock(mu);
                if (stopping) break;
                pfds.push_back({wake_pipe.r.get(), POLLIN, 0});
                for (const auto& [id, sess] : sessions) {
                    if (!sess->closing && !sess->io_eof && sess->io_fd) {
                        watched.push_back(sess);
                        pfds.push_back({sess->io_fd.get(), POLLIN, 0});
                    }
                }
            }

            int rc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), kPollSliceMs);
            if (rc < 0 && errno != EINTR)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));

            std::lock_guard<std::mutex> lock(mu);
            if (pfds[0].revents & POLLIN) {
                char drain_buf[64];
                while (::read(wake_pipe.r.get(), drain_buf, sizeof(drain_buf)) > 0) {
                }
            }
            for (size_t i = 0; i < watched.size(); ++i) {
                auto& sess = watched[i];
                if (sess->closing || sess->io_eof || !sess->io_fd) continue;
                if (!(pfds[i + 1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) continue;
                for (int iter = 0; iter < 32; ++iter) {
                    ssize_t n = ::read(sess->io_fd.get(), buf.data(), buf.size());
                    if (n > 0) {
                        std::string_view sv(buf.data(), static_cast<size_t>(n));
                        sess->pending.append(sv);
                        if (sess->stream_enabled && sess->stream_queue.size() < 64 * 1024)
                            sess->stream_queue.append(sv.data(), sv.size());
                        continue;
                    }
                    if (n < 0 && errno == EINTR) continue;
                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                    // EOF (or Linux PTY EIO after slave closes).
                    sess->io_eof = true;
                    break;
                }
            }
            for (const auto& [id, sess] : sessions) {
                if (!sess->closing) probe_exited(*sess);
            }
            ++drain_cycle;
            cv.notify_all();
            if (stopping) break;
        }

        std::lock_guard<std::mutex> lock(mu);
        drainer_running = false;
        cv.notify_all();
    }

    void finalize_reap(const std::shared_ptr<Session>& sess, bool kill_group, bool graceful) {
        if (!sess || sess->reaped) return;
        const pid_t pid = sess->pid;
        if (pid > 0) {
            if (kill_group) {
                if (graceful && !sess->exited) {
                    (void)::kill(-pid, SIGTERM);
                    const auto end = Clock::now() + std::chrono::milliseconds(80);
                    while (Clock::now() < end && !probe_exited(*sess))
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                if (!sess->exited || ::kill(-pid, 0) == 0) (void)::kill(-pid, SIGKILL);
            }
            sess->io_fd = Fd();
            if (sess->unit_channel >= 0) {
                try {
                    write_all_bounded(sess->unit_channel,
                                      dump({{"type", "group_closed"}, {"pid", pid}}) + "\n", 1500,
                                      false);
                } catch (...) {
                }
            }
            int st = 0;
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
            }
            if (!sess->exited) {
                sess->exited = true;
                sess->exit_code = exit_code_from_status(st);
            }
        } else {
            sess->io_fd = Fd();
        }
        sess->sandbox_hold.reset();
        sess->pid = -1;
        sess->reaped = true;
    }

    void evict_if_full() {
        std::vector<std::shared_ptr<Session>> victims;
        {
            std::unique_lock<std::mutex> lock(mu);
            while (sessions.size() >= max_sessions) {
                std::vector<std::shared_ptr<Session>> candidates;
                for (const auto& [id, s] : sessions)
                    if (!s->busy && !s->closing) candidates.push_back(s);
                if (candidates.empty()) break;

                std::sort(candidates.begin(), candidates.end(),
                          [](const auto& a, const auto& b) { return a->last_used < b->last_used; });
                const size_t protect_n =
                    std::min<size_t>(8, max_sessions > 1 ? max_sessions - 1 : 0);
                const size_t evictable_end =
                    candidates.size() > protect_n ? candidates.size() - protect_n : 1;

                std::shared_ptr<Session> chosen;
                for (size_t i = 0; i < evictable_end; ++i) {
                    if (candidates[i]->exited) {
                        chosen = candidates[i];
                        break;
                    }
                }
                if (!chosen) chosen = candidates[0];
                chosen->closing = true;
                sessions.erase(chosen->id);
                victims.push_back(std::move(chosen));
            }
            if (!victims.empty()) wait_drainer_quiesce(lock);
        }
        for (auto& v : victims)
            finalize_reap(v, /*kill_group=*/true, /*graceful=*/false);
    }

    void terminate_all(bool graceful) {
        std::vector<std::shared_ptr<Session>> active;
        {
            std::unique_lock<std::mutex> lock(mu);
            for (auto& [id, s] : sessions) {
                s->closing = true;
                active.push_back(s);
            }
            sessions.clear();
            if (!active.empty()) wait_drainer_quiesce(lock);
        }
        if (active.empty()) return;

        if (graceful) {
            bool any_live = false;
            for (const auto& s : active) {
                if (s->pid > 0 && !s->exited) {
                    (void)::kill(-s->pid, SIGTERM);
                    any_live = true;
                }
            }
            if (any_live) {
                const auto end = Clock::now() + std::chrono::milliseconds(100);
                while (Clock::now() < end) {
                    bool still_live = false;
                    for (const auto& s : active)
                        if (!probe_exited(*s)) still_live = true;
                    if (!still_live) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
        }
        for (auto& s : active)
            finalize_reap(s, /*kill_group=*/true, /*graceful=*/false);
    }

    ExecResult wait_and_collect(const std::shared_ptr<Session>& sess, int yield_ms,
                                int max_output_tokens, bool kill_on_cancel,
                                const std::function<std::string(std::string)>& clean,
                                const std::function<void()>& pump,
                                const std::function<void(std::string_view)>& on_output) {
        const auto start = Clock::now();
        const auto deadline = start + std::chrono::milliseconds(yield_ms);
        const std::string chunk_id = random_chunk_id();

        std::string holdback;
        auto flush_stream = [&](std::string incoming, bool final_flush) {
            if (!on_output) return;
            if (!incoming.empty()) holdback.append(incoming);
            if (holdback.empty()) return;
            std::string to_send;
            if (clean && !final_flush) {
                auto nl = holdback.rfind('\n');
                if (nl == std::string::npos) return;
                to_send = holdback.substr(0, nl + 1);
                holdback.erase(0, nl + 1);
            } else {
                to_send = std::move(holdback);
                holdback.clear();
            }
            std::string_view view(to_send);
            while (!view.empty()) {
                size_t n = utf8_safe_prefix_len(view, kStreamDeltaCap);
                std::string piece(view.substr(0, n));
                if (clean) piece = clean(std::move(piece));
                if (!piece.empty()) on_output(piece);
                view.remove_prefix(n);
            }
        };

        struct CollectGuard {
            Impl* self;
            std::shared_ptr<Session> sess;
            bool kill_on_cancel;
            bool committed = false;
            ~CollectGuard() {
                if (committed) return;
                if (kill_on_cancel) {
                    {
                        std::unique_lock<std::mutex> lock(self->mu);
                        sess->stream_enabled = false;
                        sess->stream_queue.clear();
                        sess->closing = true;
                        sess->busy = false;
                        self->sessions.erase(sess->id);
                        self->wait_drainer_quiesce(lock);
                    }
                    self->finalize_reap(sess, /*kill_group=*/true, /*graceful=*/true);
                } else {
                    std::lock_guard<std::mutex> lock(self->mu);
                    sess->stream_enabled = false;
                    sess->stream_queue.clear();
                    sess->busy = false;
                }
            }
        } collect_guard{this, sess, kill_on_cancel, false};

        {
            std::lock_guard<std::mutex> lock(mu);
            sess->stream_enabled = static_cast<bool>(on_output);
            sess->stream_queue.clear();
        }

        for (;;) {
            if (pump) pump();
            if (interrupted || terminating) throw Cancelled("interrupted");

            std::string delta;
            bool done = false;
            {
                std::unique_lock<std::mutex> lock(mu);
                const auto now = Clock::now();
                if (!sess->stream_queue.empty()) {
                    delta = std::move(sess->stream_queue);
                    sess->stream_queue.clear();
                }
                if (sess->exited) {
                    const auto grace_end =
                        sess->exit_time + std::chrono::milliseconds(kPostExitCloseWaitMs);
                    if (sess->io_eof || now >= grace_end) done = true;
                } else if (now >= deadline) {
                    done = true;
                }
                if (!done && delta.empty()) {
                    auto next_wake = now + std::chrono::milliseconds(kPollSliceMs);
                    if (sess->exited) {
                        auto grace_end =
                            sess->exit_time + std::chrono::milliseconds(kPostExitCloseWaitMs);
                        if (grace_end < next_wake) next_wake = grace_end;
                    } else if (deadline < next_wake) {
                        next_wake = deadline;
                    }
                    cv.wait_until(lock, next_wake);
                }
            }
            if (!delta.empty()) flush_stream(std::move(delta), false);
            if (done) break;
        }

        std::string tail_delta, raw_output;
        size_t total_raw_bytes = 0;
        bool exited = false;
        int exit_code = 0, session_id = 0;
        {
            std::unique_lock<std::mutex> lock(mu);
            sess->stream_enabled = false;
            tail_delta = std::move(sess->stream_queue);
            sess->stream_queue.clear();
            total_raw_bytes = sess->pending.total_bytes();
            raw_output = sess->pending.render();
            sess->pending.clear();
            exited = sess->exited;
            exit_code = sess->exit_code;
            session_id = sess->id;
            sess->last_used = Clock::now();
            sess->busy = false;
            if (exited) {
                sess->closing = true;
                sessions.erase(sess->id);
                wait_drainer_quiesce(lock);
            }
            collect_guard.committed = true;
        }
        if (exited) finalize_reap(sess, /*kill_group=*/true, /*graceful=*/false);
        flush_stream(std::move(tail_delta), true);

        const double wall_secs = std::chrono::duration<double>(Clock::now() - start).count();
        ExecResult res;
        res.ok = exited ? (exit_code == 0) : true;
        res.running = !exited;
        res.session_id = exited ? 0 : session_id;
        res.exit_code = exited ? exit_code : 0;
        res.output = format_codex_exec_output(chunk_id, wall_secs, exited, exit_code, session_id,
                                              total_raw_bytes, std::move(raw_output),
                                              max_output_tokens, clean);
        return res;
    }
};

// --- PtyExecManager public API ---

PtyExecManager::PtyExecManager(const Paths& paths, std::size_t max_sessions)
    : impl_(std::make_unique<Impl>(paths, max_sessions)) {}

PtyExecManager::~PtyExecManager() = default;

ExecResult PtyExecManager::exec_command(const ExecCommandRequest& req,
                                        const std::function<void()>& pump,
                                        const std::function<void(std::string_view)>& on_output) {
    if (trim(req.cmd).empty()) throw Error("empty exec_command");
    if (req.cmd.find('\0') != req.cmd.npos) throw Error("NUL byte in exec_command");

    fs::path cwd = impl_->paths.root;
    if (!req.workdir.empty() && req.workdir != ".") {
        Files files(impl_->paths.root, impl_->paths.home);
        auto rel = files.checked(req.workdir);
        cwd = (rel == ".") ? impl_->paths.root : (impl_->paths.root / rel);
        std::error_code ec;
        if (!fs::is_directory(cwd, ec) || ec)
            throw Error("workdir is not an existing directory: " + req.workdir);
    }

    impl_->evict_if_full();

    SandboxSpec sb_spec{req.sandbox_mode, impl_->paths.root, req.allow_git_write,
                        req.isolate_network, cwd};
    SandboxPlan plan = prepare_sandbox_plan(sb_spec);

    std::vector<std::string> argv_storage = wrap_sandbox_argv(plan, {"/bin/sh", "-c", req.cmd});
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1);
    for (auto& a : argv_storage) {
        if (a.find('\0') != a.npos) throw Error("NUL byte in process argument");
        argv_ptrs.push_back(a.data());
    }
    argv_ptrs.push_back(nullptr);

    std::vector<std::string> env_storage = build_exec_env(plan.env_overrides);
    std::vector<char*> envp_ptrs;
    envp_ptrs.reserve(env_storage.size() + 1);
    for (auto& e : env_storage)
        envp_ptrs.push_back(e.data());
    envp_ptrs.push_back(nullptr);

    const std::string exec_path = argv_storage[0];
    const std::string cwd_str = cwd.string();

    PipePair err_pipe;
    std::optional<PtyPair> pty;
    std::optional<PipePair> out_pipe;
    Fd devnull;
    if (req.tty) {
        pty.emplace(open_pty_pair());
    } else {
        out_pipe.emplace();
        set_cloexec_and_nonblock(out_pipe->r.get(), true);
        int dn = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (dn < 0) system_error("open /dev/null");
        devnull = lift_fd_cloexec(dn);
    }

    const pid_t parent_pid = ::getpid();
    const int err_w_fd = err_pipe.w.get(), err_r_fd = err_pipe.r.get();
    const int pty_master_fd = pty ? pty->master.get() : -1;
    const int pty_slave_fd = pty ? pty->slave.get() : -1;
    const int out_r_fd = out_pipe ? out_pipe->r.get() : -1;
    const int out_w_fd = out_pipe ? out_pipe->w.get() : -1;
    const int devnull_fd = devnull.get();

    const pid_t pid = ::fork();
    if (pid < 0) system_error("fork exec_command");

    if (pid == 0) {
        // Child process: async-signal-safe syscalls ONLY!
        if (req.tty) {
            (void)::setsid();
            (void)::ioctl(pty_slave_fd, TIOCSCTTY, 0);
            if (::dup2(pty_slave_fd, 0) < 0 || ::dup2(pty_slave_fd, 1) < 0 ||
                ::dup2(pty_slave_fd, 2) < 0)
                child_fail(err_w_fd, errno, 126);
        } else {
            (void)::setpgid(0, 0);
            if (::dup2(devnull_fd, 0) < 0 || ::dup2(out_w_fd, 1) < 0 || ::dup2(out_w_fd, 2) < 0)
                child_fail(err_w_fd, errno, 126);
        }

        for (int sig : {SIGPIPE, SIGINT, SIGTERM, SIGQUIT, SIGTSTP})
            (void)::signal(sig, SIG_DFL);
#ifdef __linux__
        (void)::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parent_pid) ::_exit(127);
#else
        (void)parent_pid;
#endif
        for (int fd : {err_r_fd, pty_master_fd, pty_slave_fd, out_r_fd, out_w_fd, devnull_fd})
            if (fd >= 3) ::close(fd);

        if (plan.enabled) {
            int sb_rc = apply_sandbox_in_child(plan);
            if (sb_rc == -2 && !plan.strict) {
                if (::chdir(cwd_str.c_str()) != 0) child_fail(err_w_fd, errno, 126);
            } else if (sb_rc != 0) {
                child_fail(err_w_fd, errno ? errno : EPERM, 126);
            }
        } else if (::chdir(cwd_str.c_str()) != 0) {
            child_fail(err_w_fd, errno, 126);
        }

        ::execve(exec_path.c_str(), argv_ptrs.data(), envp_ptrs.data());
        child_fail(err_w_fd, errno, 127);
    }

    err_pipe.w = Fd();
    if (pty) pty->slave = Fd();
    if (out_pipe) out_pipe->w = Fd();
    devnull = Fd();

    int child_errno = 0;
    ssize_t en = 0;
    do {
        en = ::read(err_pipe.r.get(), &child_errno, sizeof(child_errno));
    } while (en < 0 && errno == EINTR);
    err_pipe.r = Fd();

    if (en == static_cast<ssize_t>(sizeof(child_errno))) {
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        throw std::system_error(child_errno, std::generic_category(), "exec_command");
    }

    if (req.unit_channel >= 0) {
        try {
            write_all_bounded(req.unit_channel,
                              dump({{"type", "group_open"}, {"pid", pid}}) + "\n", 5000, true);
        } catch (...) {
            (void)::kill(-pid, SIGKILL);
            int st = 0;
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
            }
            throw;
        }
    }

    auto sess = std::make_shared<Session>();
    sess->pid = pid;
    sess->tty = req.tty;
    sess->unit_channel = req.unit_channel;
    sess->io_fd = req.tty ? std::move(pty->master) : std::move(out_pipe->r);
    sess->sandbox_hold = std::move(plan.hold);
    sess->last_used = Clock::now();
    sess->busy = true;

    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        sess->id = impl_->alloc_session_id_locked();
        impl_->sessions[sess->id] = sess;
        impl_->ensure_drainer_started_locked();
        impl_->wake_drainer_locked();
    }

    const int yield_ms = std::clamp(req.yield_time_ms, kMinExecYieldMs, kMaxExecYieldMs);
    return impl_->wait_and_collect(sess, yield_ms, req.max_output_tokens, /*kill_on_cancel=*/true,
                                   req.clean, pump, on_output);
}

ExecResult PtyExecManager::write_stdin(const WriteStdinRequest& req,
                                       const std::function<void()>& pump,
                                       const std::function<void(std::string_view)>& on_output) {
    if (req.chars.find('\0') != req.chars.npos) throw Error("NUL byte in write_stdin chars");

    std::shared_ptr<Session> sess;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto it = impl_->sessions.find(req.session_id);
        if (it == impl_->sessions.end() || it->second->closing) {
            return {false, false, req.session_id, 1,
                    "Unknown session ID: " + std::to_string(req.session_id) + "\n"};
        }
        sess = it->second;
        if (sess->busy) {
            return {false, !sess->exited, sess->id, 1,
                    "Session ID " + std::to_string(sess->id) + " is busy\n"};
        }
        sess->busy = true;
        sess->last_used = Clock::now();
    }

    struct BusyReset {
        PtyExecManager::Impl* impl;
        std::shared_ptr<Session> sess;
        bool active = true;
        ~BusyReset() {
            if (!active) return;
            std::lock_guard<std::mutex> lock(impl->mu);
            sess->busy = false;
        }
    } guard{impl_.get(), sess, true};

    if (!req.chars.empty()) {
        if (req.chars == "\x03") {
            pid_t target_pid = -1;
            {
                std::lock_guard<std::mutex> lock(impl_->mu);
                if (sess->pid > 0 && !sess->exited) target_pid = sess->pid;
            }
            if (target_pid > 0) (void)::kill(-target_pid, SIGINT);
        } else if (!sess->tty) {
            bool alive = false;
            {
                std::lock_guard<std::mutex> lock(impl_->mu);
                alive = !sess->exited;
            }
            return {false, alive, alive ? sess->id : 0, 1,
                    "stdin is closed for non-tty session " + std::to_string(sess->id) +
                        "; start with tty=true or send \"\\x03\" for SIGINT\n"};
        } else {
            int write_fd = -1;
            {
                std::lock_guard<std::mutex> lock(impl_->mu);
                if (!sess->exited && !sess->closing && sess->io_fd) write_fd = sess->io_fd.get();
            }
            if (write_fd >= 0) {
                std::string_view rem(req.chars);
                const auto write_deadline = Clock::now() + std::chrono::seconds(5);
                while (!rem.empty() && Clock::now() < write_deadline) {
                    if (pump) pump();
                    if (interrupted || terminating) throw Cancelled("interrupted");
                    ssize_t n = ::write(write_fd, rem.data(), rem.size());
                    if (n > 0) {
                        rem.remove_prefix(static_cast<size_t>(n));
                        continue;
                    }
                    if (n < 0 && errno == EINTR) continue;
                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        pollfd pfd{write_fd, POLLOUT, 0};
                        (void)::poll(&pfd, 1, 25);
                        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
                        continue;
                    }
                    break;
                }
            }
        }
    }

    const int min_yield = req.chars.empty() ? kMinPollYieldMs : kMinWriteYieldMs;
    const int yield_ms = std::clamp(req.yield_time_ms, min_yield, kMaxStdinYieldMs);

    guard.active = false;
    return impl_->wait_and_collect(sess, yield_ms, req.max_output_tokens, /*kill_on_cancel=*/false,
                                   req.clean, pump, on_output);
}

void PtyExecManager::terminate_all(bool graceful) { impl_->terminate_all(graceful); }

std::size_t PtyExecManager::active_sessions() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->sessions.size();
}

} // namespace kilncode
