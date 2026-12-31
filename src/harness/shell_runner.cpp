#include "harness/harness.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <system_error>
#ifdef __linux__
#include <sys/prctl.h>
#endif

extern char** environ;
namespace kilncode {
namespace {
struct Pipe {
    Fd r, w;
    static Fd lift(int fd) {
        if (fd >= 3) {
            if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) system_error("fcntl CLOEXEC");
            return Fd(fd);
        }
        int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (moved < 0) system_error("fcntl F_DUPFD_CLOEXEC");
        close(fd);
        return Fd(moved);
    }
    Pipe() {
        int fds[2];
        if (pipe(fds) != 0) system_error("open process pipe");
        r = lift(fds[0]);
        w = lift(fds[1]);
    }
};
void nonblock(int fd) {
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) system_error("fcntl NONBLOCK");
}
struct Spawn {
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attrs{};
    static void check(int e) {
        if (e) throw std::system_error(e, std::generic_category(), "posix_spawn");
    }
    Spawn() {
        check(posix_spawn_file_actions_init(&actions));
        check(posix_spawnattr_init(&attrs));
    }
    ~Spawn() {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attrs);
    }
};
std::string tail_slice(std::string_view s, size_t limit) {
    if (s.size() <= limit) return std::string(s);
    size_t start = s.size() - limit;
    while (start < s.size() && (static_cast<unsigned char>(s[start]) & 0xc0) == 0x80)
        ++start;
    return "[truncated]\n" + std::string(s.substr(start));
}
std::vector<std::string> split_shell_argv(std::string_view command) {
    std::vector<std::string> argv;
    size_t i = 0;
    while (i < command.size()) {
        while (i < command.size() &&
               (command[i] == ' ' || command[i] == '\t' || command[i] == '\r' ||
                command[i] == '\n' || command[i] == '\v' || command[i] == '\f'))
            ++i;
        if (i >= command.size()) break;
        size_t start = i;
        while (i < command.size() && command[i] != ' ' && command[i] != '\t' &&
               command[i] != '\r' && command[i] != '\n' && command[i] != '\v' &&
               command[i] != '\f')
            ++i;
        argv.emplace_back(command.substr(start, i - start));
    }
    return argv;
}

#ifdef __linux__
std::string resolve_executable_path(const std::string& prog) {
    if (prog.find('/') != std::string::npos) return prog;
    const char* raw_path = std::getenv("PATH");
    std::string_view path_env =
        (raw_path && *raw_path) ? std::string_view(raw_path)
                                : std::string_view("/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");
    size_t pos = 0;
    while (pos <= path_env.size()) {
        auto colon = path_env.find(':', pos);
        auto dir = colon == path_env.npos ? path_env.substr(pos) : path_env.substr(pos, colon - pos);
        std::string cand = dir.empty() ? prog : (std::string(dir) + "/" + prog);
        struct stat st{};
        if (::stat(cand.c_str(), &st) == 0 && !S_ISDIR(st.st_mode) && ::access(cand.c_str(), X_OK) == 0)
            return cand;
        if (colon == path_env.npos) break;
        pos = colon + 1;
    }
    return prog;
}
#endif
} // namespace

Child::Child(const std::vector<std::string>& args, bool shell, int unit_channel,
             const std::vector<std::string>& extra_env, const std::optional<SandboxSpec>& sandbox)
    : unit_channel_(unit_channel) {
    if (args.empty() || args[0].empty()) throw Error("empty program name");
    SandboxPlan plan;
    if (sandbox.has_value()) plan = prepare_sandbox_plan(*sandbox);
    const std::vector<std::string> effective_args =
        plan.enabled ? wrap_sandbox_argv(plan, args) : args;

    Pipe in, out;
    std::optional<Pipe> err;
    if (!shell) err.emplace();

    std::vector<char*> argv;
    argv.reserve(effective_args.size() + 1);
    for (const auto& arg : effective_args) {
        if (arg.find('\0') != arg.npos) throw Error("NUL byte in process argument");
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    std::vector<std::string> env_storage;
    std::vector<char*> envp;
    char** spawn_env = environ;
    const bool has_env_overrides = !extra_env.empty() || !plan.env_overrides.empty();
    if (has_env_overrides) {
        std::map<std::string, std::string> override_map;
        auto add_override = [&](const std::string& entry) {
            if (entry.find('\0') != entry.npos) throw Error("NUL byte in environment");
            auto eq = entry.find('=');
            if (eq != entry.npos)
                override_map[entry.substr(0, eq)] = entry;
            else
                env_storage.push_back(entry);
        };
        for (const auto& entry : plan.env_overrides)
            add_override(entry);
        for (const auto& entry : extra_env)
            add_override(entry);
        for (char** entry = environ; entry && *entry; ++entry) {
            std::string_view sv(*entry);
            auto eq = sv.find('=');
            if (eq != sv.npos && override_map.contains(std::string(sv.substr(0, eq)))) continue;
            envp.push_back(*entry);
        }
        for (auto& [k, v] : override_map)
            env_storage.push_back(std::move(v));
        for (auto& s : env_storage)
            envp.push_back(s.data());
        envp.push_back(nullptr);
        spawn_env = envp.data();
    }

#ifdef __linux__
    if (plan.enabled) {
        sandbox_hold_ = plan.hold;
        Pipe err_pipe;
        const std::string exec_path = resolve_executable_path(effective_args[0]);
        const pid_t parent_pid = ::getpid();
        const int in_r = in.r.get();
        const int in_w = in.w.get();
        const int out_r = out.r.get();
        const int out_w = out.w.get();
        const int err_r = err ? err->r.get() : -1;
        const int err_w = err ? err->w.get() : -1;
        const int pipe_err_r = err_pipe.r.get();
        const int pipe_err_w = err_pipe.w.get();

        pid_ = ::fork();
        if (pid_ < 0) {
            sandbox_hold_.reset();
            system_error("fork sandboxed child");
        }
        if (pid_ == 0) {
            // Child: async-signal-safe syscalls ONLY!
            (void)::setpgid(0, 0);
            (void)::signal(SIGPIPE, SIG_DFL);
            (void)::signal(SIGINT, SIG_DFL);
            if (::dup2(in_r, 0) < 0 || ::dup2(out_w, 1) < 0 ||
                ::dup2(shell ? out_w : err_w, 2) < 0) {
                int e = errno;
                if (::write(pipe_err_w, &e, sizeof(e)) < 0) {
                }
                ::_exit(126);
            }
            (void)::prctl(PR_SET_PDEATHSIG, SIGTERM);
            if (::getppid() != parent_pid) ::_exit(127);

            if (in_r >= 3) ::close(in_r);
            if (in_w >= 3) ::close(in_w);
            if (out_r >= 3) ::close(out_r);
            if (out_w >= 3) ::close(out_w);
            if (err_r >= 3) ::close(err_r);
            if (err_w >= 3) ::close(err_w);
            if (pipe_err_r >= 3) ::close(pipe_err_r);

            int sb_rc = apply_sandbox_in_child(plan);
            if (sb_rc != 0 && !(sb_rc == -2 && !plan.strict)) {
                int e = errno ? errno : EPERM;
                if (::write(pipe_err_w, &e, sizeof(e)) < 0) {
                }
                ::_exit(126);
            }
            ::execve(exec_path.c_str(), argv.data(), spawn_env);
            int e = errno;
            if (::write(pipe_err_w, &e, sizeof(e)) < 0) {
            }
            ::_exit(127);
        }

        // Parent: close child-side pipe ends and wait for execve CLOEXEC EOF or errno.
        err_pipe.w = Fd();
        in.r = Fd();
        out.w = Fd();
        if (err) err->w = Fd();

        int child_errno = 0;
        ssize_t en = 0;
        do {
            en = ::read(err_pipe.r.get(), &child_errno, sizeof(child_errno));
        } while (en < 0 && errno == EINTR);
        err_pipe.r = Fd();

        if (en == static_cast<ssize_t>(sizeof(child_errno))) {
            while (::waitpid(pid_, &status_, 0) < 0 && errno == EINTR) {
            }
            pid_ = -1;
            sandbox_hold_.reset();
            throw std::system_error(child_errno, std::generic_category(), "sandboxed exec");
        }

        writer_ = std::move(in.w);
        reader_ = std::move(out.r);
        nonblock(writer_.get());
        nonblock(reader_.get());
        if (err) {
            errors_ = std::move(err->r);
            nonblock(errors_.get());
        }
    } else
#endif
    {
        Spawn spawn;
        for (auto pair : {std::pair{in.r.get(), 0}, std::pair{out.w.get(), 1},
                          std::pair{shell ? out.w.get() : err->w.get(), 2}})
            Spawn::check(posix_spawn_file_actions_adddup2(&spawn.actions, pair.first, pair.second));
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGPIPE);
        sigaddset(&signals, SIGINT);
        Spawn::check(posix_spawnattr_setsigdefault(&spawn.attrs, &signals));
        Spawn::check(
            posix_spawnattr_setflags(&spawn.attrs, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF));
        Spawn::check(posix_spawnattr_setpgroup(&spawn.attrs, 0));

        writer_ = std::move(in.w);
        reader_ = std::move(out.r);
        nonblock(writer_.get());
        nonblock(reader_.get());
        if (err) {
            errors_ = std::move(err->r);
            nonblock(errors_.get());
        }
        Spawn::check(
            posix_spawnp(&pid_, argv[0], &spawn.actions, &spawn.attrs, argv.data(), spawn_env));
    }

    if (unit_channel_ >= 0) {
        try {
            write_all_bounded(unit_channel_, dump({{"type", "group_open"}, {"pid", pid_}}) + "\n",
                              5000, true);
        } catch (...) {
            unit_channel_ = -1;
            stop();
            throw;
        }
    }
}

bool Child::reap() {
    if (finished_ || pid_ <= 0) return true;
    // Pin the zombie leader with WNOWAIT so signaling -pid_ cannot hit a reused PGID.
    siginfo_t info{};
    auto rc = waitid(P_PID, static_cast<id_t>(pid_), &info, WEXITED | WNOHANG | WNOWAIT);
    if ((rc == 0 && info.si_pid == pid_) || (rc < 0 && errno == ECHILD)) finished_ = true;
    return finished_;
}
bool Child::alive() {
    return pid_ > 0 && !reap();
}
void Child::stop() {
    if (pid_ <= 0) {
        sandbox_hold_.reset();
        return;
    }
    writer_ = Fd();
    auto discard = [](Fd& fd) {
        std::array<char, 4096> buf;
        for (int i = 0; fd && i < 16; ++i) {
            auto n = ::read(fd.get(), buf.data(), buf.size());
            if (n == 0) {
                fd = Fd();
                break;
            }
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                fd = Fd();
                break;
            }
        }
    };
    kill(-pid_, SIGTERM);
    auto end = Clock::now() + std::chrono::milliseconds(1500);
    while (Clock::now() < end) {
        discard(reader_);
        discard(errors_);
        if (reap() && !reader_ && !errors_) break;
        pollfd fds[] = {{reader_.get(), POLLIN, 0}, {errors_.get(), POLLIN, 0}};
        poll(fds, 2, 15);
    }
    if (!finished_ || reader_ || errors_ || kill(-pid_, 0) == 0) kill(-pid_, SIGKILL);
    reader_ = Fd();
    errors_ = Fd();
    // Emit group_closed after SIGKILL and BEFORE waitpid() releases pid_ back to the OS
    // so the commander can never signal a reused PGID.
    if (unit_channel_ >= 0) {
        try {
            write_all_bounded(unit_channel_, dump({{"type", "group_closed"}, {"pid", pid_}}) + "\n",
                              1500, false);
        } catch (...) {
            // The commander may have disconnected while this executor was exiting.
        }
    }
    while (waitpid(pid_, &status_, 0) < 0 && errno == EINTR) {
    }
    pid_ = -1;
    finished_ = true;
    sandbox_hold_.reset();
}
Child::~Child() {
    stop();
}

Result Child::communicate(const std::string& input, bool daemon, int timeout, const Pump& pump,
                           const std::function<std::string(std::string)>& clean,
                           size_t redact_margin,
                           const std::function<void(std::string_view)>& on_output) {
    if (timeout < 1 || timeout > 86400) throw Error("timeout must be 1..86400 seconds");
    const auto deadline = Clock::now() + std::chrono::seconds(timeout);
    constexpr size_t kOutCap = 1024 * 1024;
    constexpr size_t kErrCap = 16384;
    constexpr size_t kPreviewCap = 512;
    const size_t margin =
        clean ? std::clamp<size_t>(std::max<size_t>(redact_margin, 256), 256, 256 * 1024) : 0;
    const bool stream_preview = !daemon && static_cast<bool>(on_output);
    size_t last_emitted_end = 0;
    Clock::time_point last_full_clean{};
    std::string err;
    size_t sent = 0;
    bool stdout_clipped = false, stderr_clipped = false;
    auto sanitize = [&](std::string text, size_t limit, bool& clipped) {
        if (clean) text = clean(std::move(text));
        if (text.size() > limit) {
            clipped = true;
            text = clip(text, limit);
        }
        return text;
    };
    auto emit_preview = [&](bool eof) {
        if (!stream_preview) return;
        size_t safe_end = pending_.size();
        if (clean && !eof) {
            // Hold back the incomplete trailing line while streaming so secrets split across
            // read() boundaries cannot leak before redaction sees the full token.
            auto nl = pending_.rfind('\n');
            if (nl == std::string::npos) return;
            safe_end = nl + 1;
        }
        if (safe_end == 0 || (!eof && safe_end == last_emitted_end)) return;
        std::string preview;
        if (clean && !eof) {
            const size_t raw_start =
                safe_end > margin + kPreviewCap ? safe_end - (margin + kPreviewCap) : 0;
            const size_t raw_len = safe_end - raw_start;
            preview = clean(pending_.substr(raw_start, raw_len));
            if (raw_start > 0 && preview.size() != raw_len) {
                // Redaction changed window length; fall back to a throttled full-prefix clean so
                // tail-slicing cannot pull in an unredacted suffix from before raw_start.
                const auto now = Clock::now();
                if (last_full_clean != Clock::time_point{} &&
                    now - last_full_clean < std::chrono::milliseconds(50))
                    return;
                last_full_clean = now;
                preview = clean(pending_.substr(0, safe_end));
            }
        } else if (clean && eof) {
            preview = pending_;
        } else {
            size_t start = safe_end > kPreviewCap ? safe_end - kPreviewCap : 0;
            if (start > 0) {
                while (start < safe_end &&
                       (static_cast<unsigned char>(pending_[start]) & 0xc0) == 0x80)
                    ++start;
            }
            preview = pending_.substr(start, safe_end - start);
        }
        if (preview.size() > kPreviewCap) {
            size_t start = preview.size() - kPreviewCap;
            while (start < preview.size() &&
                   (static_cast<unsigned char>(preview[start]) & 0xc0) == 0x80)
                ++start;
            preview.erase(0, start);
        }
        if (!eof && !clean && !preview.empty()) {
            size_t back = 0;
            while (back < preview.size() && back < 3 &&
                   (static_cast<unsigned char>(preview[preview.size() - back - 1]) & 0xc0) == 0x80)
                ++back;
            if (back < preview.size()) {
                unsigned char lead = static_cast<unsigned char>(preview[preview.size() - back - 1]);
                size_t need = (lead & 0xe0) == 0xc0   ? 2
                              : (lead & 0xf0) == 0xe0 ? 3
                              : (lead & 0xf8) == 0xf0 ? 4
                                                      : 1;
                if (need > 1 && back + 1 < need) preview.resize(preview.size() - back - 1);
            }
        }
        last_emitted_end = safe_end;
        if (!preview.empty()) on_output(preview);
    };
    auto complete = [&](std::string text, std::string status = "ok") {
        Result result{std::move(text), std::move(status)};
        if (stderr_clipped) result.details["stderr_truncated"] = true;
        if (stdout_clipped) result.details["stdout_truncated"] = true;
        return result;
    };
    auto drain = [&](Fd& fd, std::string& output, size_t cap, bool& clipped,
                     const Clock::time_point* drain_deadline = nullptr, bool emit = false) {
        const bool to_eof = drain_deadline != nullptr;
        bool got_bytes = false;
        std::array<char, 8192> buf;
        for (int i = 0; fd && (to_eof || i < 32); ++i) {
            if (interrupted) break;
            if (to_eof && Clock::now() >= *drain_deadline) break;
            if (to_eof && pump && (i & 31) == 0) pump();
            auto n = ::read(fd.get(), buf.data(), buf.size());
            if (n == 0) {
                fd = Fd();
                break;
            }
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    if (!to_eof) break;
                    auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      *drain_deadline - Clock::now())
                                      .count();
                    if (rem_ms <= 0) break;
                    pollfd pfd{fd.get(), POLLIN, 0};
                    if (poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem_ms, 10))) <= 0) break;
                    continue;
                }
                system_error("read child output");
            }
            size_t size = static_cast<size_t>(n);
            size_t keep = std::min(size, cap - output.size());
            output.append(buf.data(), keep);
            if (keep > 0) got_bytes = true;
            if (keep < size) clipped = true;
            if (interrupted || (to_eof && Clock::now() >= *drain_deadline)) break;
        }
        if (emit && got_bytes && !interrupted) emit_preview(false);
    };
    for (;;) {
        if (pump) pump();
        if (interrupted) throw Cancelled("interrupted");
        if (Clock::now() >= deadline) {
            stop();
            std::string tail = clean ? clean(pending_) : pending_;
            return {"process timed out after " + std::to_string(timeout) + " seconds\n" +
                        tail_slice(tail, 1000),
                    "error"};
        }
        if (writer_ && sent < input.size()) {
            auto n = ::write(writer_.get(), input.data() + sent, input.size() - sent);
            if (n > 0)
                sent += static_cast<size_t>(n);
            else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                writer_ = Fd();
        }
        if (sent == input.size() && !daemon) writer_ = Fd();
        drain(reader_, pending_, kOutCap + margin, stdout_clipped, nullptr, stream_preview);
        drain(errors_, err, kErrCap + margin, stderr_clipped);
        if (daemon) {
            if (stdout_clipped || pending_.size() > kOutCap) throw Error("daemon response too large");
            if (!writer_ && sent < input.size())
                throw Error("daemon closed input before request completed");
            if (sent == input.size()) {
                auto end = pending_.find('\n');
                if (end != pending_.npos) {
                    auto response = pending_.substr(0, end);
                    pending_.erase(0, end + 1);
                    return complete(clean ? clean(std::move(response)) : std::move(response));
                }
            }
        }
        if (reap()) {
            const auto grace = std::min(deadline, Clock::now() + std::chrono::milliseconds(150));
            drain(reader_, pending_, kOutCap + margin, stdout_clipped, &grace, stream_preview);
            drain(errors_, err, kErrCap + margin, stderr_clipped, &grace);
            stop();
            if (interrupted) throw Cancelled("interrupted");
            if (daemon) {
                std::string cleaned_err = clean ? clean(std::move(err)) : std::move(err);
                return complete("daemon exited before replying: " + clip(cleaned_err, 600),
                                "error");
            }
            const size_t raw_pending_size = pending_.size();
            if (clean && !daemon) {
                pending_ = sanitize(std::move(pending_), kOutCap, stdout_clipped);
                err = sanitize(std::move(err), kErrCap, stderr_clipped);
            }
            if (stream_preview && raw_pending_size > last_emitted_end) emit_preview(true);
            if (stdout_clipped && pending_.find("[truncated]") == std::string::npos)
                pending_ += "\n[truncated]";
            if (WIFEXITED(status_) && WEXITSTATUS(status_) == 0) return complete(std::move(pending_));
            auto exit = WIFEXITED(status_) ? "exit " + std::to_string(WEXITSTATUS(status_))
                                           : "signal " + std::to_string(WTERMSIG(status_));
            return complete(exit + "\n" + pending_ + err, "error");
        }
        pollfd fds[] = {{reader_.get(), POLLIN, 0},
                        {errors_.get(), POLLIN, 0},
                        {sent < input.size() ? writer_.get() : -1, POLLOUT, 0}};
        poll(fds, 3, 25);
    }
}

Result execute_shell(const Json& args, const Pump& pump, int unit_channel,
                     const std::function<std::string(std::string)>& clean,
                     size_t redact_margin, bool direct_exec,
                     const std::function<void(std::string_view)>& on_output,
                     const std::optional<SandboxSpec>& sandbox) {
    auto command = args.at("command").get<std::string>();
    auto trimmed = trim(command);
    if (trimmed.empty()) throw Error("empty shell command");
    std::vector<std::string> argv;
    if (direct_exec) {
        argv = split_shell_argv(trimmed);
        if (argv.empty()) throw Error("empty shell command");
    } else {
        argv = {"/bin/sh", "-c", command};
    }
    SandboxSpec effective_sandbox;
    if (sandbox.has_value()) {
        effective_sandbox = *sandbox;
    } else {
        effective_sandbox.mode = SandboxMode::WorkspaceWrite;
        std::error_code ec;
        effective_sandbox.workspace_root = fs::current_path(ec);
        effective_sandbox.allow_git_write = (lease_for(command) == "git-write");
    }
    Child proc(argv, true, unit_channel, {}, effective_sandbox);
    auto result = proc.communicate("", false, args.value("timeout_sec", 90), pump, clean,
                                   redact_margin, on_output);
    if (result.status == "ok") {
        if (args.contains("verify_wave") && !trim(result.content).empty())
            result.details["check_output"] = true;
        result.content = "exit 0\n" + result.content;
    }
    return result;
}

std::string lease_for(const std::string& command) {
    constexpr std::string_view kDelims = " \t\n\r;|&()";
    bool has_pkg = false;
    size_t pos = 0;
    while (pos < command.size()) {
        pos = command.find_first_not_of(kDelims, pos);
        if (pos == std::string::npos) break;
        const auto end = command.find_first_of(kDelims, pos);
        auto tok = std::string_view(command).substr(
            pos, end == std::string::npos ? command.size() - pos : end - pos);
        pos = end;
        while (!tok.empty() && (tok.front() == '\'' || tok.front() == '"'))
            tok.remove_prefix(1);
        while (!tok.empty() && (tok.back() == '\'' || tok.back() == '"'))
            tok.remove_suffix(1);
        if (tok.empty()) continue;
        const auto slash = tok.rfind('/');
        const auto base = slash == std::string_view::npos ? tok : tok.substr(slash + 1);
        if (base == "git") return "git-write";
        if (base == "apt" || base.starts_with("apt-") || base == "npm" || base == "pnpm" ||
            base == "yarn" || base == "pip" || base == "pipx" || base.starts_with("pip-") ||
            (base.starts_with("pip") && base.size() > 3 &&
             std::isdigit(static_cast<unsigned char>(base[3]))) ||
            base == "brew" || base == "cargo" || base == "vcpkg") {
            has_pkg = true;
        }
    }
    return has_pkg ? "pkg-install" : "build-test";
}

Fd acquire_lease(const Paths& paths, const std::string& name, const Pump& pump) {
    if (name.empty()) return Fd();
    if (name != "build-test" && name != "git-write" && name != "pkg-install")
        throw Error("invalid lease: " + name);
    return lock_file(paths.run / "leases" / (name + ".lock"), LOCK_EX, pump);
}
}
