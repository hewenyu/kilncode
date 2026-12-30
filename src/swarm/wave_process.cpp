#include "swarm/wave_scheduler_internal.hpp"
#include "corps/commander.hpp"
#include "corps/uds.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <system_error>
#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#endif

extern char** environ;

namespace kilncode {
namespace {

void signal_group(pid_t pid, int sig) {
    if (kill(-pid, sig) < 0 && errno == ESRCH) kill(pid, sig);
}

Fd relocate_high(Fd fd) {
    if (fd.get() >= 3) {
        if (fcntl(fd.get(), F_SETFD, FD_CLOEXEC) < 0) system_error("fcntl CLOEXEC");
        return fd;
    }
    int moved = fcntl(fd.get(), F_DUPFD_CLOEXEC, 3);
    if (moved < 0) system_error("relocate executor channel");
    return Fd(moved);
}

struct SpawnGuard {
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attrs{};
    static void check(int e) {
        if (e) throw std::system_error(e, std::generic_category(), "posix_spawn worker");
    }
    SpawnGuard() {
        check(posix_spawn_file_actions_init(&actions));
        check(posix_spawnattr_init(&attrs));
    }
    ~SpawnGuard() {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attrs);
    }
};

bool write_bootstrap(Fd& link, const std::string& payload, const Pump& pump,
                     const std::function<bool()>& should_stop) {
    size_t sent = 0;
    auto deadline = Clock::now() + std::chrono::seconds(10);
    while (link && sent < payload.size()) {
        if (pump) pump();
        if (should_stop && should_stop()) {
            link = Fd();
            return false;
        }
        if (Clock::now() >= deadline) {
            link = Fd();
            return false;
        }
        auto n = ::write(link.get(), payload.data() + sent, payload.size() - sent);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pfd{link.get(), POLLOUT, 0};
            auto rc = poll(&pfd, 1, 25);
            if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                link = Fd();
                return false;
            }
            continue;
        }
        link = Fd();
        return false;
    }
    return sent == payload.size();
}

} // namespace

void wipe_string(std::string& s) {
    if (!s.empty()) {
        volatile char* p = s.data();
        for (size_t i = 0; i < s.size(); ++i) p[i] = '\0';
    }
    s.clear();
    s.shrink_to_fit();
}

void wipe_json_secrets(Json& value) {
    if (value.is_string()) {
        wipe_string(value.get_ref<std::string&>());
    } else if (value.is_object()) {
        for (auto& [k, v] : value.items()) {
            (void)k;
            wipe_json_secrets(v);
        }
        value.clear();
    } else if (value.is_array()) {
        for (auto& v : value) wipe_json_secrets(v);
        value.clear();
    }
}

bool read_proc_info(pid_t pid, ProcInfo& out) {
    if (pid <= 0) return false;
#ifdef __APPLE__
    proc_bsdinfo info{};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == sizeof(info)) {
        out.ppid = static_cast<pid_t>(info.pbi_ppid);
        out.pgid = static_cast<pid_t>(info.pbi_pgid);
        out.start_us = static_cast<uint64_t>(info.pbi_start_tvsec) * 1000000ULL +
                       static_cast<uint64_t>(info.pbi_start_tvusec);
#ifdef SZOMB
        out.zombie = (info.pbi_status == SZOMB);
#else
        out.zombie = false;
#endif
        return true;
    }
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    kinfo_proc kp{};
    size_t len = sizeof(kp);
    if (sysctl(mib, 4, &kp, &len, nullptr, 0) == 0 && len == sizeof(kp)) {
        out.ppid = kp.kp_eproc.e_ppid;
        out.pgid = kp.kp_eproc.e_pgid;
        out.start_us = static_cast<uint64_t>(kp.kp_proc.p_starttime.tv_sec) * 1000000ULL +
                       static_cast<uint64_t>(kp.kp_proc.p_starttime.tv_usec);
#ifdef SZOMB
        out.zombie = (kp.kp_proc.p_stat == SZOMB);
#else
        out.zombie = false;
#endif
        return true;
    }
    return false;
#elif defined(__linux__)
    std::string path = "/proc/" + std::to_string(pid) + "/stat";
    Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd) return false;
    char buf[4096];
    ssize_t n = read(fd.get(), buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = '\0';
    std::string_view sv(buf, static_cast<size_t>(n));
    auto rparen = sv.rfind(')');
    if (rparen == std::string_view::npos || rparen + 2 >= sv.size()) return false;
    std::string_view rest = sv.substr(rparen + 2);
    std::vector<std::string_view> fields;
    size_t pos = 0;
    while (pos < rest.size() && fields.size() < 20) {
        while (pos < rest.size() && rest[pos] == ' ') ++pos;
        if (pos >= rest.size()) break;
        size_t end = rest.find(' ', pos);
        if (end == std::string_view::npos) end = rest.size();
        fields.push_back(rest.substr(pos, end - pos));
        pos = end;
    }
    if (fields.size() < 20) return false;
    try {
        out.zombie = (fields[0] == "Z" || fields[0] == "X");
        out.ppid = static_cast<pid_t>(std::stoll(std::string(fields[1])));
        out.pgid = static_cast<pid_t>(std::stoll(std::string(fields[2])));
        out.start_us = std::stoull(std::string(fields[19]));
        return true;
    } catch (...) {
        return false;
    }
#else
    (void)out;
    return false;
#endif
}

// Use the same snapshot for PGID and parentage. A short-lived shell may be
// reaped between two lookups, even while its group_closed frame is in flight.
bool is_descendant(pid_t ancestor, pid_t target, const ProcInfo& first) {
    if (ancestor <= 1 || target <= 1 || target == ancestor) return false;
    pid_t cur = first.ppid;
    for (int depth = 0; depth < 64 && cur > 1; ++depth) {
        if (cur == ancestor) return true;
        ProcInfo info{};
        if (!read_proc_info(cur, info)) return false;
        if (info.ppid == cur) return false;
        cur = info.ppid;
    }
    return false;
}

bool verified_group_target(pid_t worker_pid, pid_t group, uint64_t expected_start) {
    if (group <= 1 || group == getpgrp() || group == getpid()) return false;
    ProcInfo info{};
    if (!read_proc_info(group, info) || info.zombie) return false;
    if (info.pgid != group || info.start_us != expected_start) return false;
    if (worker_pid > 0) return is_descendant(worker_pid, group, info);
    // Worker already exited and was reaped; matching the exact start timestamp and PGID
    // verifies this is the same process instance already validated as worker's descendant.
    return true;
}

void WaveJob::kill_groups() {
    for (const auto& [group, start_us] : groups) {
        if (verified_group_target(pid, group, start_us)) kill(-group, SIGKILL);
    }
    groups.clear();
}

void WaveJob::cancel(const std::string& reason) {
    if (stopping) return;
    stop_reason = reason;
    stopping = true;
    if (pid <= 0) return;
    // Shell and plugins each have their own group. Give all of them a
    // single grace period while the executor runs its normal waitpid cleanup.
    for (const auto& [group, start_us] : groups) {
        if (verified_group_target(pid, group, start_us)) kill(-group, SIGTERM);
    }
    signal_group(pid, SIGTERM);
    deadline = Clock::now() + std::chrono::milliseconds(1500);
}

void WaveJob::check_timeout() {
    auto now = Clock::now();
    if (now < deadline) return;
    if (!stopping) return cancel("executor timed out");
    kill_groups();
    if (pid > 0 && now >= deadline + std::chrono::milliseconds(700)) signal_group(pid, SIGKILL);
}

bool WaveJob::flush_outbound() noexcept {
    while (link && !out_buf.empty()) {
        auto n = ::write(link.get(), out_buf.data(), out_buf.size());
        if (n > 0) {
            out_buf.erase(0, static_cast<size_t>(n));
            out_stall_since = Clock::now();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (Clock::now() - out_stall_since >= kWorkerOutStallTimeout) {
                link = Fd();
                out_buf.clear();
                cancel("executor outbound IPC stalled");
                return false;
            }
            return true;
        }
        link = Fd();
        out_buf.clear();
        cancel("executor outbound IPC write failed");
        return false;
    }
    return true;
}

bool WaveJob::enqueue_decision(const Json& data) noexcept {
    if (!link || stopping) return false;
    std::string frame;
    try {
        frame = dump(data) + "\n";
    } catch (...) {
        return false;
    }
    if (out_buf.size() + frame.size() > kMaxWorkerOutBuf) {
        link = Fd();
        out_buf.clear();
        cancel("executor outbound IPC buffer overflow");
        return false;
    }
    if (out_buf.empty()) out_stall_since = Clock::now();
    out_buf += frame;
    return flush_outbound();
}

WaveSpawnEnv::WaveSpawnEnv(const Settings& cfg)
    : exe(program_path().string()), state_env("KILNCODE_HOME=" + cfg.paths.home.string()),
      secrets_json(Json::object()), cleared_json(Json::array()) {
    for (char** entry = environ; *entry; ++entry)
        if (!std::string_view(*entry).starts_with("KILNCODE_HOME=")) envp.push_back(*entry);
    envp.push_back(state_env.data());
    envp.push_back(nullptr);
    for (const auto& [var, val] : cfg.secrets) secrets_json[var] = val;
    for (const auto& var : cfg.explicitly_cleared) cleared_json.push_back(var);
}

WaveSpawnEnv::~WaveSpawnEnv() { wipe_json_secrets(secrets_json); }

void spawn_wave_job(WaveHost& host, WaveJob& job, const WaveSpawnEnv& env) {
    auto& cfg = host.settings();
    host.check();
    int pair[2]{-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) system_error("open executor channel");
    Fd raw0(pair[0]), raw1(pair[1]);
    job.link = relocate_high(std::move(raw0));
    Fd peer = relocate_high(std::move(raw1));
    nonblocking(job.link.get());
    int child_fd = (peer.get() == 3) ? 4 : 3;
    std::string fd_arg = std::to_string(child_fd);

    SpawnGuard spawn_guard;
    SpawnGuard::check(
        posix_spawn_file_actions_adddup2(&spawn_guard.actions, peer.get(), child_fd));
    SpawnGuard::check(
        posix_spawn_file_actions_addopen(&spawn_guard.actions, 0, "/dev/null", O_RDONLY, 0));
    SpawnGuard::check(
        posix_spawn_file_actions_addopen(&spawn_guard.actions, 1, "/dev/null", O_WRONLY, 0));
    SpawnGuard::check(
        posix_spawn_file_actions_addopen(&spawn_guard.actions, 2, "/dev/null", O_WRONLY, 0));
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGPIPE);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGHUP);
    SpawnGuard::check(posix_spawnattr_setsigdefault(&spawn_guard.attrs, &signals));
    SpawnGuard::check(posix_spawnattr_setflags(&spawn_guard.attrs,
                                               POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF));
    SpawnGuard::check(posix_spawnattr_setpgroup(&spawn_guard.attrs, 0));

    std::vector<char*> argv{const_cast<char*>(env.exe.c_str()),
                            const_cast<char*>("--internal-worker-fd"),
                            const_cast<char*>(fd_arg.c_str()), nullptr};
    pid_t pid = -1;
    SpawnGuard::check(posix_spawn(&pid, env.exe.c_str(), &spawn_guard.actions, &spawn_guard.attrs,
                                  argv.data(), const_cast<char* const*>(env.envp.data())));
    peer = Fd();
    job.pid = pid;
    job.deadline = Clock::now() + std::chrono::seconds(job.unit.timeout);

    const auto& u = job.unit;
    Json unit_json = {{"name", u.name},
                      {"actor", u.actor},
                      {"profile", u.profile},
                      {"route", cfg.worker_route(u.profile)},
                      {"effort", u.effort},
                      {"task", u.task},
                      {"system", u.system},
                      {"files", u.files},
                      {"restricted", u.restricted},
                      {"peers", u.peers},
                      {"allowed", u.allowed ? Json(*u.allowed) : Json(nullptr)},
                      {"dir", u.dir.string()},
                      {"policy_dir", u.policy_dir.string()},
                      {"turn_id", u.turn_id},
                      {"timeout", u.timeout}};
    Json boot = {{"root", cfg.paths.root.string()},
                 {"home", cfg.paths.home.string()},
                 {"secrets", env.secrets_json},
                 {"explicitly_cleared", env.cleared_json},
                 {"permission", cfg.mode()},
                 {"commander", cfg.commander},
                 {"commander_effort", cfg.commander_effort},
                 {"slots", cfg.slots},
                 {"steps", job.steps},
                 {"id", host.host_id()},
                 {"session_id", host.session_id()},
                 {"unit", unit_json}};
    auto frame = dump(boot) + "\n";
    wipe_json_secrets(boot["secrets"]);
    bool ok_boot = write_bootstrap(
        job.link, frame, [&] { host.pulse(); },
        [&] { return host.cancelled(); });
    wipe_string(frame);
    if (!ok_boot) {
        if (host.cancelled()) {
            job.cancel(host.paused() ? "paused" : "interrupted");
        } else if (!job.stopping) {
            job.cancel("failed to initialize executor");
        }
    }
}

int run_wave_worker(int fd) {
    Fd channel_guard(fd);
    nonblocking(fd);
    std::string pending, line;
    auto deadline = Clock::now() + std::chrono::seconds(10);
    while (line.empty()) {
        if (interrupted || terminating) return 130;
        if (Clock::now() >= deadline) return 1;
        auto status = read_frame_ex(fd, pending, line);
        if (status == FrameStatus::Frame) break;
        if (status == FrameStatus::Eof || status == FrameStatus::TooLarge) return 1;
        pollfd pfd{fd, POLLIN, 0};
        auto rc = poll(&pfd, 1, 25);
        if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            auto final_status = read_frame_ex(fd, pending, line);
            if (final_status != FrameStatus::Frame) return 1;
        }
    }
    std::vector<std::string> fallback_secrets;
    auto redact_fallback = [&](std::string text) {
        for (const auto& s : fallback_secrets) text = redact(std::move(text), s);
        return text;
    };
    std::string actor_id;
    try {
        auto boot = Json::parse(line);
        wipe_string(line);
        wipe_string(pending);
        const auto home = boot.at("home").get<std::string>();
        const auto root = boot.at("root").get<std::string>();
        const auto permission = boot.at("permission").get<std::string>();
        if (setenv("KILNCODE_HOME", home.c_str(), 1) != 0) system_error("set KILNCODE_HOME");
        if (boot.contains("secrets") && boot.at("secrets").is_object()) {
            for (const auto& [var, val] : boot.at("secrets").items()) {
                if (val.is_string() && val.get<std::string>().size() >= 4)
                    fallback_secrets.push_back(val.get<std::string>());
            }
            std::sort(fallback_secrets.begin(), fallback_secrets.end(),
                      [](const std::string& a, const std::string& b) {
                          return a.size() > b.size();
                      });
        }
        Paths paths(root);
        fs::current_path(paths.root);
        Settings cfg(paths, permission);
        if (boot.contains("secrets") && boot.at("secrets").is_object()) {
            for (const auto& [var, val] : boot.at("secrets").items()) {
                if (val.is_string()) cfg.secrets[var] = val.get<std::string>();
            }
            wipe_json_secrets(boot["secrets"]);
            boot.erase("secrets");
        }
        cfg.explicitly_cleared.clear();
        if (boot.contains("explicitly_cleared") && boot.at("explicitly_cleared").is_array()) {
            for (const auto& var : boot.at("explicitly_cleared")) {
                if (var.is_string()) cfg.explicitly_cleared.insert(var.get<std::string>());
            }
        }
        cfg.rebuild_secret_values();
        fallback_secrets = cfg.secret_values;
        for (const auto& [var, val] : cfg.secrets) {
            (void)val;
            unsetenv(var.c_str());
        }
        cfg.slots = boot.at("slots").get<int>();
        cfg.set_permission(permission);
        const auto commander = boot.at("commander").get<std::string>();
        const auto commander_effort = boot.value("commander_effort", std::string{});
        const auto& u = boot.at("unit");
        Unit child;
        child.name = u.at("name").get<std::string>();
        child.actor = u.at("actor").get<std::string>();
        actor_id = child.actor;
        child.profile = u.at("profile").get<std::string>();
        child.effort = u.value("effort", std::string{});
        child.task = u.at("task").get<std::string>();
        child.system = u.value("system", std::string{});
        child.files = u.value("files", std::vector<std::string>{});
        child.restricted = u.value("restricted", false);
        if (u.contains("peers") && u.at("peers").is_array())
            child.peers = u.at("peers").get<std::set<std::string>>();
        if (u.contains("allowed") && u.at("allowed").is_array())
            child.allowed = u.at("allowed").get<std::set<std::string>>();
        child.dir = u.at("dir").get<std::string>();
        child.policy_dir = u.value("policy_dir", std::string{});
        child.turn_id = u.value("turn_id", uint64_t{});
        child.timeout = u.value("timeout", cfg.timeout);
        child.channel = fd;

        cfg.restore_worker_route(child.profile, u.at("route"));
        if (!commander.empty()) cfg.assign("commander", commander, commander_effort);
        cfg.assign("executor", child.profile, child.effort);

        Options child_opt;
        child_opt.id = boot.at("id").get<std::string>();
        child_opt.session_id = boot.at("session_id").get<std::string>();
        child_opt.steps = boot.at("steps").get<int>();
        boot.clear();

        Corps worker(std::move(cfg), std::move(child_opt), Fd(), child);
        return worker.run();
    } catch (const std::exception& e) {
        wipe_string(line);
        wipe_string(pending);
        try {
            Json result = {{"type", "subagent_result"},
                           {"payload",
                            {{"ok", false},
                             {"actor", actor_id},
                             {"summary", redact_fallback(e.what())},
                             {"changes", Json::array()},
                             {"risks", {"worker exception"}}}}};
            write_all_bounded(fd, dump(result) + "\n", 2000, true);
        } catch (...) {
        }
        return 1;
    }
}

} // namespace kilncode
