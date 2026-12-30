#include "corps/commander.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <map>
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
constexpr size_t kMaxWorkerGroups = 64;
constexpr size_t kMaxWorkerOutBuf = 1024 * 1024;
constexpr size_t kMaxRowChanges = 200;
constexpr auto kWorkerOutStallTimeout = std::chrono::seconds(10);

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

void signal_group(pid_t pid, int sig) {
    if (kill(-pid, sig) < 0 && errno == ESRCH) kill(pid, sig);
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

std::string folded(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string wave_name(uint64_t n) {
    return std::string("wave-") + (n < 10 ? "0" : "") + std::to_string(n);
}

bool is_string_array(const Json& arr) {
    if (!arr.is_array()) return false;
    for (const auto& item : arr)
        if (!item.is_string()) return false;
    return true;
}

bool allowed_worker_status(std::string_view status) {
    return status == "idle" || status == "thinking" || status == "tool_running" ||
           status == "auditing" || status == "awaiting_approval" || status == "running" ||
           status == "paused" || status == "halted";
}

// Repeated state updates (approval, mutations) belong to the same invocation.
// Only a result or worker exit closes it. Never copy arguments or output here.
void start_tool(Json& row, const Json& state) {
    if (!state.contains("tool") || !row.value("tool", "").empty()) return;
    if (!state.at("tool").is_string()) return;
    auto name = one_line(state.at("tool").get<std::string>(), 64);
    if (name.empty()) return;
    std::string path;
    if (state.contains("path") && state.at("path").is_string())
        path = one_line(state.at("path").get<std::string>(), 256);
    row["tool"] = name;
    if (!path.empty()) row["path"] = path;
    auto& recent = row["recent_tools"];
    if (recent.size() >= 8) recent.erase(recent.begin());
    recent.push_back({{"name", name}, {"path", path}, {"status", "running"},
                      {"started_ms", now_ms()}});
}

void finish_tool(Json& row, const std::string& status, int64_t duration = -1) {
    if (row.value("tool", "").empty()) return;
    auto& last = row.at("recent_tools").back();
    if (duration < 0)
        duration = std::max<int64_t>(0, now_ms() - last.at("started_ms").get<int64_t>());
    last["status"] = status;
    last["duration_ms"] = duration;
    row["tool"] = "";
}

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

struct WaveScheduler::Job {
    Unit unit;
    std::string brief;
    int steps = 0;
    pid_t pid = -1;
    Fd link;
    std::string pending, out_buf, stop_reason;
    Clock::time_point out_stall_since{};
    Json result;
    bool has_result = false;
    Clock::time_point deadline{};
    bool stopping = false;
    std::map<pid_t, uint64_t> groups;

    void kill_groups() {
        for (const auto& [group, start_us] : groups) {
            if (verified_group_target(pid, group, start_us)) kill(-group, SIGKILL);
        }
        groups.clear();
    }

    void cancel(const std::string& reason) {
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

    void check_timeout() {
        auto now = Clock::now();
        if (now < deadline) return;
        if (!stopping) return cancel("executor timed out");
        kill_groups();
        if (pid > 0 && now >= deadline + std::chrono::milliseconds(700)) signal_group(pid, SIGKILL);
    }

    bool flush_outbound() noexcept {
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

    bool enqueue_decision(const Json& data) noexcept {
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
};

struct WaveScheduler::WaveContext {
    std::string wave;
    fs::path dir;
    std::set<std::string> mailboxes{"leader"};
    std::set<std::string> seen_approvals;
    std::vector<Job> jobs;
};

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

bool WaveScheduler::validate_wave_units(const Json& args, WaveContext& ctx, Result& early_result) {
    auto& cfg = host_.settings();
    auto& files = files_;
    auto& plugins = plugins_;
    auto& actor = host_.actor();
    if (host_.is_unit()) throw Error("maximum depth is 2");
    auto tasks = args.contains("units") ? args.at("units") : Json::array({args});
    if (tasks.empty()) throw Error("spawn_unit requires at least one task");
    if (tasks.size() > static_cast<size_t>(cfg.slots)) {
        early_result = {dump({{"error", "max_concurrent_units exceeded"},
                              {"limit", cfg.slots},
                              {"active_slots", host_.active_units()}}),
                        "error"};
        return false;
    }
    ctx.wave = wave_name(host_.wave() + 1);
    ctx.dir = host_.wave_parent_dir() / (actor + "." + ctx.wave);
    std::set<std::string> names{"leader"};
    std::vector<std::pair<std::string, std::string>> claims;
    for (const auto& task : tasks) {
        Job job;
        auto& unit = job.unit;
        auto number = std::to_string(ctx.jobs.size() + 1);
        unit.actor = actor + "/" + ctx.wave + "/unit-" + number;
        unit.name = task.value("name", "unit-" + number);
        if (!identifier(unit.name) || !names.insert(folded(unit.name)).second)
            throw Error("invalid or duplicate unit name");
        ctx.mailboxes.insert(unit.name);
        unit.task = trim(task.value("task", ""));
        if (unit.task.empty() || unit.task.size() > 32768) throw Error("invalid execution brief");
        job.brief = clip(cfg.clean(unit.task), 500); // Keep context out of the display row.
        if (task.contains("context")) {
            if (!task.at("context").is_string())
                throw Error("execution context must be a string");
            auto ctx_text = task.at("context").get<std::string>();
            if (ctx_text.size() > 65536) throw Error("execution context exceeds 64 KiB");
            unit.task += "\nRelevant context:\n" + ctx_text;
        }
        if (task.contains("preset")) {
            auto preset = plugins.find(task.at("preset"), "preset");
            if (!preset) throw Error("unknown executor preset");
            unit.system = preset->value("system_prompt", "");
            if (preset->contains("allowed_tools"))
                unit.allowed = preset->at("allowed_tools").get<std::set<std::string>>();
        }
        // Freeze the user's active executor selection for this wave.
        unit.profile = cfg.executor;
        unit.effort = cfg.executor_effort;
        unit.dir = ctx.dir;
        unit.policy_dir = host_.policy_dir();
        unit.turn_id = host_.turn_id();
        unit.timeout = task.value("timeout_sec", cfg.timeout);
        job.steps = task.value("max_turns", cfg.unit_turns);
        unit.restricted = task.contains("files");
        for (auto& file : task.value("files", Json::array())) {
            auto path = files.checked(file.get<std::string>());
            if (path.find_first_of("*?[]") != path.npos || fs::is_directory(cfg.paths.root / path))
                throw Error("unit assignments must use exact file paths");
            auto key = folded(path);
            for (const auto& [other, claimed] : claims) {
                if (other == key && path != claimed) {
                    // Keep the conservative policy for ambiguous new names. Existing
                    // case variants may refer to distinct files on this volume.
                    std::error_code ec;
                    if (!fs::equivalent(cfg.paths.root / path, cfg.paths.root / claimed, ec) && !ec)
                        continue;
                }
                if (other == key || key.starts_with(other + "/") || other.starts_with(key + "/"))
                    throw Error("conflicting file ownership: " + path);
            }
            claims.emplace_back(key, path);
            unit.files.push_back(path);
        }
        for (const auto& tool : task.value("required_tools", Json::array())) {
            const auto name = tool.get<std::string>();
            if (!unit.permits(name))
                throw Error(unit.name + " requires unavailable tool " + name +
                            ". No units started. Keep the restrictions and run this step as commander.");
        }
        ctx.jobs.push_back(std::move(job));
    }
    return true;
}

void WaveScheduler::consume_job_frames(Job& job, Json& row, std::set<std::string>& seen_approvals,
                                       bool cleanup) {
    if (!job.link) return;
    auto& approvals = approvals_;
    bool dirty = false;
    // Once waitpid has reaped the unit this is the last chance to read its report.
    for (int j = 0; job.pid < 0 || j < 96; ++j) {
        std::string line;
        FrameStatus status = FrameStatus::WouldBlock;
        try {
            status = read_frame_ex(job.link.get(), job.pending, line);
        } catch (const Error&) {
            job.link = Fd();
            break;
        }
        if (status == FrameStatus::WouldBlock) break;
        if (status == FrameStatus::Eof) {
            job.link = Fd();
            break;
        }
        if (status == FrameStatus::TooLarge) {
            job.link = Fd();
            if (!cleanup) job.cancel("executor frame too large");
            break;
        }
        try {
            auto event = Json::parse(line);
            if (!event.is_object() || !event.contains("type") || !event.at("type").is_string())
                throw Error("invalid frame envelope");
            auto type = event.at("type").get<std::string>();
            if (type == "group_open" || type == "group_closed") {
                if (!event.contains("pid") || !event.at("pid").is_number_integer())
                    throw Error("invalid executor process group");
                auto raw_pid = event.at("pid").get<int64_t>();
                if (raw_pid <= 1 ||
                    raw_pid > static_cast<int64_t>(std::numeric_limits<pid_t>::max())) {
                    job.link = Fd();
                    if (!cleanup) job.cancel("invalid executor process group");
                    break;
                }
                auto group = static_cast<pid_t>(raw_pid);
                if (group == getpgrp() || group == getpid()) {
                    job.link = Fd();
                    if (!cleanup) job.cancel("invalid executor process group");
                    break;
                }
                if (type == "group_open") {
                    if (!job.groups.contains(group) && job.groups.size() >= kMaxWorkerGroups) {
                        job.link = Fd();
                        if (!cleanup) job.cancel("too many executor process groups");
                        break;
                    }
                    if (job.pid <= 0) continue;
                    ProcInfo info{};
                    if (read_proc_info(group, info)) {
                        if (info.pgid != group || !is_descendant(job.pid, group, info)) {
                            job.link = Fd();
                            if (!cleanup) job.cancel("invalid executor process group");
                            break;
                        }
                        if (!info.zombie) {
                            job.groups[group] = info.start_us;
                            if (job.stopping &&
                                verified_group_target(job.pid, group, info.start_us))
                                kill(-group, SIGTERM);
                        }
                    } else {
                        if (kill(group, 0) == 0 || errno == EPERM) {
                            job.link = Fd();
                            if (!cleanup) job.cancel("invalid executor process group");
                            break;
                        }
                    }
                } else {
                    job.groups.erase(group);
                }
                continue;
            }
            if (cleanup && type != "unit_state") continue;
            if (type == "unit_state") {
                if (!event.contains("status") || !event.at("status").is_string() ||
                    !event.contains("context_tokens") ||
                    !event.at("context_tokens").is_number_integer())
                    throw Error("invalid unit_state frame");
                const auto st = event.at("status").get<std::string>();
                if (!allowed_worker_status(st)) throw Error("invalid unit_state status");
                if (event.contains("actor") &&
                    (!event.at("actor").is_string() ||
                     event.at("actor").get<std::string>() != job.unit.actor))
                    throw Error("spoofed unit_state actor");
                // The worker has loaded its route and entered its turn. A
                // successful posix_spawn or bootstrap write cannot prove this.
                if (!row.at("started").get<bool>()) {
                    const auto& model = host_.settings().profiles.at(job.unit.profile);
                    row["started_ms"] = now_ms();
                    host_.start_unit(row, with_effort(model, job.unit.effort));
                }
                if (cleanup) continue;
                row["status"] = st;
                row["context_tokens"] = event.at("context_tokens");
                start_tool(row, event);
            } else if (type == "tool_result") {
                if (event.at("actor") != job.unit.actor) throw Error("spoofed tool_result actor");
                const auto& result = event.at("payload");
                finish_tool(row, result.at("status").get<std::string>(),
                            result.at("duration_ms").get<int64_t>());
                dirty = true;
            } else if (type == "approval_requested") {
                if (!event.contains("payload") || !event.at("payload").is_object())
                    throw Error("invalid approval_requested payload");
                const auto& p = event.at("payload");
                if (!p.contains("approval_id") || !p.at("approval_id").is_string() ||
                    !identifier(p.at("approval_id").get<std::string>()) ||
                    !p.contains("actor") || !p.at("actor").is_string() ||
                    p.at("actor").get<std::string>() != job.unit.actor ||
                    !p.contains("corps_id") || !p.at("corps_id").is_string() ||
                    p.at("corps_id").get<std::string>() != host_.host_id() ||
                    !p.contains("tool_name") || !p.at("tool_name").is_string() ||
                    p.at("tool_name").get<std::string>().empty() ||
                    !p.contains("arguments") || !p.at("arguments").is_object() ||
                    !p.contains("audit_reason") || !p.at("audit_reason").is_string() ||
                    (p.contains("fingerprint") && !p.at("fingerprint").is_string()))
                    throw Error("invalid approval_requested schema");
                const auto aid = p.at("approval_id").get<std::string>();
                if (!seen_approvals.insert(aid).second) throw Error("duplicate approval_id");
                approvals.enqueue_external(p);
                row["status"] = "awaiting_approval";
            } else if (type == "file_mutation") {
                if (!event.contains("payload") || !event.at("payload").is_object() ||
                    !event.at("payload").contains("path") ||
                    !event.at("payload").at("path").is_string())
                    throw Error("invalid file_mutation payload");
                auto file = one_line(event.at("payload").at("path").get<std::string>(), 1024);
                auto& row_changes = row["changes"];
                if (!row_changes.is_array()) row_changes = Json::array();
                if (std::find(row_changes.begin(), row_changes.end(), file) == row_changes.end()) {
                    if (row_changes.size() < kMaxRowChanges)
                        row_changes.push_back(std::move(file));
                    else
                        row["changes_omitted"] = row.value("changes_omitted", size_t{}) + 1;
                }
            } else if (type == "subagent_result") {
                if (job.has_result) throw Error("duplicate subagent_result");
                if (!event.contains("payload") || !event.at("payload").is_object())
                    throw Error("invalid subagent_result payload");
                const auto& p = event.at("payload");
                if (!p.contains("actor") || !p.at("actor").is_string() ||
                    p.at("actor").get<std::string>() != job.unit.actor ||
                    !p.contains("ok") || !p.at("ok").is_boolean() ||
                    !p.contains("summary") || !p.at("summary").is_string() ||
                    (p.contains("changes") && !is_string_array(p.at("changes"))) ||
                    (p.contains("risks") && !is_string_array(p.at("risks"))) ||
                    (p.contains("upstream_failed") && !p.at("upstream_failed").is_boolean()) ||
                    (p.contains("name") && !p.at("name").is_string()))
                    throw Error("invalid subagent_result schema");
                job.has_result = true;
                job.result = p;
                continue;
            }
            if (type != "approval_resolved") host_.worker_event(event);
            if (type == "approval_requested" || type == "unit_state" || type == "file_mutation")
                dirty = true;
        } catch (const std::exception&) {
            job.link = Fd();
            if (!cleanup) job.cancel("invalid executor frame");
            break;
        }
    }
    if (dirty && !cleanup) host_.refresh();
}

void WaveScheduler::spawn_wave_jobs(WaveContext& ctx) {
    auto& cfg = host_.settings();
    const auto exe = program_path().string();
    auto state_env = "KILNCODE_HOME=" + cfg.paths.home.string();
    std::vector<char*> envp;
    for (char** entry = environ; *entry; ++entry)
        if (!std::string_view(*entry).starts_with("KILNCODE_HOME=")) envp.push_back(*entry);
    envp.push_back(state_env.data());
    envp.push_back(nullptr);
    Json secrets_json = Json::object();
    for (const auto& [var, val] : cfg.secrets) secrets_json[var] = val;
    struct SecretWiper {
        Json& data;
        ~SecretWiper() { wipe_json_secrets(data); }
    } secret_wiper{secrets_json};
    Json cleared_json = Json::array();
    for (const auto& var : cfg.explicitly_cleared) cleared_json.push_back(var);

    std::cout.flush();
    std::cerr.flush();
    for (auto& job : ctx.jobs) {
        host_.check();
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

        std::vector<char*> argv{const_cast<char*>(exe.c_str()),
                                const_cast<char*>("--internal-worker-fd"),
                                const_cast<char*>(fd_arg.c_str()), nullptr};
        pid_t pid = -1;
        SpawnGuard::check(posix_spawn(&pid, exe.c_str(), &spawn_guard.actions, &spawn_guard.attrs,
                                      argv.data(), envp.data()));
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
                     {"secrets", secrets_json},
                     {"explicitly_cleared", cleared_json},
                     {"permission", cfg.mode()},
                     {"commander", cfg.commander},
                     {"commander_effort", cfg.commander_effort},
                     {"slots", cfg.slots},
                     {"steps", job.steps},
                     {"id", host_.host_id()},
                     {"session_id", host_.session_id()},
                     {"unit", unit_json}};
        auto frame = dump(boot) + "\n";
        wipe_json_secrets(boot["secrets"]);
        bool ok_boot = write_bootstrap(
            job.link, frame, [&] { host_.pulse(); },
            [&] { return host_.cancelled(); });
        wipe_string(frame);
        if (!ok_boot) {
            if (host_.cancelled()) {
                job.cancel(host_.paused() ? "paused" : "interrupted");
            } else if (!job.stopping) {
                job.cancel("failed to initialize executor");
            }
        }
    }
}

void WaveScheduler::drive_wave_loop(WaveContext& ctx) {
    auto& cfg = host_.settings();
    auto& approvals = approvals_;
    size_t remaining = ctx.jobs.size();
    auto drain_progress = [&] {
        for (size_t i = 0; i < ctx.jobs.size(); ++i) {
            auto& job = ctx.jobs[i];
            if (job.pid >= 0)
                consume_job_frames(job, host_.active_units()[i], ctx.seen_approvals);
        }
    };
    while (remaining) {
        // A commander's time slice can end between a drain and accepting an RPC.
        // Recheck bounded batches after parsing a snapshot, before copying its rows.
        drain_progress();
        host_.pulse(drain_progress);
        std::vector<pollfd> fds;
        fds.reserve(remaining);
        for (size_t i = 0; i < ctx.jobs.size(); ++i) {
            auto& job = ctx.jobs[i];
            if (job.pid < 0) continue;
            auto& row = host_.active_units()[i];
            job.flush_outbound();
            if (host_.cancelled())
                job.cancel(host_.paused() ? "paused" : "interrupted");
            job.check_timeout();
            int status = 0;
            auto done = waitpid(job.pid, &status, WNOHANG);
            if (done < 0 && errno != EINTR) system_error("wait for executor");
            if (done != job.pid) {
                if (job.link && !job.stopping) {
                    for (const auto& decision : approvals.take_decisions_for(job.unit.actor)) {
                        if (!job.enqueue_decision(decision)) break;
                    }
                }
                if (job.link) {
                    short ev = POLLIN;
                    if (!job.out_buf.empty()) ev |= POLLOUT;
                    fds.push_back({job.link.get(), ev, 0});
                }
                continue;
            }
            job.pid = -1;
            --remaining;
            consume_job_frames(job, row, ctx.seen_approvals);
            job.out_buf.clear();
            job.kill_groups(); // Abnormal executor exit, no group_closed frame.
            host_.close_pending(job.unit.actor);
            const bool process_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            const bool ok = process_ok && job.has_result && job.result.is_object() &&
                            job.result.value("ok", false) && !job.stopping;
            if (!job.has_result || !job.result.is_object())
                job.result = {{"actor", job.unit.actor},
                              {"summary", "executor exited without a report"},
                              {"risks", {"missing report"}}};
            auto& report = job.result;
            report["actor"] = job.unit.actor;
            report["name"] = job.unit.name;
            report["ok"] = ok;
            report["process_ok"] = process_ok;
            if (!report.contains("summary") || !report.at("summary").is_string())
                report["summary"] = "";
            if (job.stopping) report["summary"] = job.stop_reason;
            if (!report.contains("changes") || !report.at("changes").is_array())
                report["changes"] = row.at("changes");
            if (!report.contains("risks") || !report.at("risks").is_array())
                report["risks"] = Json::array();
            report["interrupted"] = job.stop_reason == "interrupted" || job.stop_reason == "paused";
            finish_tool(row, report.at("interrupted").get<bool>() ? "interrupted" : "error");
            auto route = with_effort(cfg.profiles.at(job.unit.profile), job.unit.effort);
            host_.complete_unit(row, report, route);
        }
        if (remaining) {
            if (fds.empty())
                poll(nullptr, 0, 20);
            else
                poll(fds.data(), fds.size(), 20);
        }
    }
}

void WaveScheduler::cleanup_wave_dir(const WaveContext& ctx) {
    host_.finish_wave();
    std::error_code ec;
    fs::remove_all(ctx.dir, ec);
}

void WaveScheduler::cleanup_aborted_wave(WaveContext& ctx) {
    for (size_t i = 0; i < ctx.jobs.size(); ++i) {
        if (i < host_.active_units().size()) {
            try {
                consume_job_frames(ctx.jobs[i], host_.active_units()[i], ctx.seen_approvals, true);
            } catch (...) {
            }
        }
        ctx.jobs[i].cancel("cancelled");
    }
    for (size_t i = 0; i < ctx.jobs.size(); ++i) {
        auto& job = ctx.jobs[i];
        if (job.pid > 0) {
            for (;;) {
                auto done = waitpid(job.pid, nullptr, WNOHANG);
                if (done == job.pid || (done < 0 && errno != EINTR)) break;
                if (i < host_.active_units().size()) {
                    try {
                        consume_job_frames(job, host_.active_units()[i], ctx.seen_approvals, true);
                    } catch (...) {
                    }
                }
                job.check_timeout();
                poll(nullptr, 0, 20);
            }
            job.pid = -1;
            if (i < host_.active_units().size()) {
                try {
                    consume_job_frames(job, host_.active_units()[i], ctx.seen_approvals, true);
                } catch (...) {
                }
            }
        }
        job.out_buf.clear();
        job.kill_groups();
        try {
            host_.close_pending(job.unit.actor);
        } catch (...) {
        }
        if (i < host_.active_units().size()) {
            try {
                // An exception between launches leaves some assignments without
                // a process. Settle those too, without duplicating closed members.
                auto& row = host_.active_units().at(i);
                if (row.contains("summary")) continue;
                finish_tool(row, host_.cancelled() ? "interrupted" : "error");
                Json report = {{"ok", false}, {"process_ok", false}, {"interrupted", host_.cancelled()},
                               {"summary", job.stop_reason}, {"changes", row.at("changes")},
                               {"risks", {"incomplete dispatch"}}};
                const auto& model = host_.settings().profiles.at(job.unit.profile);
                host_.complete_unit(row, report, with_effort(model, job.unit.effort));
            } catch (...) {
            }
        }
    }
    try {
        cleanup_wave_dir(ctx);
    } catch (...) {
    }
}

Result WaveScheduler::finalize_wave_report(WaveContext& ctx) {
    struct WaveDirCleanup {
        WaveScheduler& self;
        const WaveContext& ctx;
        bool done = false;
        void run() {
            if (done) return;
            done = true;
            self.cleanup_wave_dir(ctx);
        }
        ~WaveDirCleanup() {
            try {
                run();
            } catch (...) {
            }
        }
    } cleanup{*this, ctx};

    Json report = {{"wave", ctx.wave}, {"reports", Json::array()}, {"messages", Json::array()}};
    bool ok = true;
    for (auto& job : ctx.jobs) {
        ok = ok && job.result.at("ok").get<bool>();
        if (ctx.jobs.size() > 4)
            job.result["summary"] = clip(job.result.value("summary", ""), 10240 / ctx.jobs.size());
        report["reports"].push_back(job.result);
    }
    try {
        for (auto& message : lines(ctx.dir / "leader.inbox.jsonl")) {
            if (dump(report).size() + dump(message).size() < output_limit - 200)
                report["messages"].push_back(message);
            else
                report["messages_omitted"] = report.value("messages_omitted", 0) + 1;
        }
    } catch (const std::exception& e) {
        report["messages_omitted"] = report.value("messages_omitted", 0) + 1;
        std::cerr << "  波次信箱读取失败  "
                  << printable(host_.settings().clean(e.what())) << "\n";
    }
    auto encoded = encode_wave_report(report);
    cleanup.run();
    // Do not throw Cancelled after cleanup_wave_dir() has already removed leader.inbox.jsonl;
    // Corps::turn checks cancellation right after committing this tool_result.
    try {
        host_.pulse();
    } catch (...) {
    }
    return {encoded, ok ? "ok" : "error"};
}

Result WaveScheduler::spawn(const Json& args, const std::vector<std::string>& call_ids) {
    WaveContext ctx;
    Result early;
    if (!validate_wave_units(args, ctx, early)) return early;

    auto& cfg = host_.settings();
    auto& actor = host_.actor();
    {
        std::error_code ec;
        fs::remove_all(ctx.dir, ec);
    }
    bool wave_begun = false;
    struct PreBeginDirGuard {
        const fs::path& dir;
        bool& wave_begun;
        ~PreBeginDirGuard() {
            if (!wave_begun) {
                std::error_code ec;
                fs::remove_all(dir, ec);
            }
        }
    } dir_guard{ctx.dir, wave_begun};

    private_dir(ctx.dir);
    private_dir(cfg.paths.sessions / (actor + ".sub"));
    host_.begin_wave();
    wave_begun = true;
    try {
        for (size_t i = 0; i < ctx.jobs.size(); ++i) {
            auto& job = ctx.jobs[i];
            const auto& call_id = call_ids.at(call_ids.size() == 1 ? 0 : i);
            auto& u = job.unit;
            u.peers = ctx.mailboxes;
            auto route = with_effort(cfg.profiles.at(u.profile), u.effort);
            Json row = {{"actor", u.actor},
                        {"call_id", call_id},
                        {"wave_index", host_.wave()},
                        {"wave_size", ctx.jobs.size()},
                        {"turn_id", u.turn_id},
                        {"route_source", "user_executor"},
                        {"started", false},
                        {"name", cfg.clean(u.name)},
                        {"task", job.brief},
                        {"files", u.files},
                        {"changes", Json::array()},
                        {"profile", route.name},
                        {"model", route.model},
                        {"provider", route.provider},
                        {"reasoning_level", route.level()},
                        {"protocol", route.origin()},
                        {"status", "assigned"},
                        {"max_turns", job.steps},
                        {"timeout_sec", u.timeout}};
            cfg.scrub(row.at("files"));
            host_.assign_unit(row, route);
        }
        host_.refresh();
        if (!host_.is_headless()) render_units(host_.active_units());
        spawn_wave_jobs(ctx);
        drive_wave_loop(ctx);
    } catch (...) {
        cleanup_aborted_wave(ctx);
        throw;
    }
    return finalize_wave_report(ctx);
}
} // namespace kilncode
