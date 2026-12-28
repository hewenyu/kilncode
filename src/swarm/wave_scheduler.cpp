#include "corps/commander.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <system_error>

extern char** environ;

namespace kilncode {
namespace {
void signal_group(pid_t pid, int sig) {
    if (kill(-pid, sig) < 0 && errno == ESRCH) kill(pid, sig);
}

int relocate_high(int fd) {
    if (fd >= 3) {
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) system_error("fcntl CLOEXEC");
        return fd;
    }
    int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (moved < 0) system_error("relocate executor channel");
    close(fd);
    return moved;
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

struct Job {
    Unit unit;
    int steps = 0;
    pid_t pid = -1;
    Fd link;
    std::string pending, stop_reason;
    Json result;
    Clock::time_point deadline{};
    bool stopping = false;
    std::set<pid_t> groups;

    void kill_groups() {
        for (auto group : groups) kill(-group, SIGKILL);
        groups.clear();
    }

    void cancel(const std::string& reason) {
        if (pid <= 0 || stopping) return;
        stop_reason = reason;
        stopping = true;
        // Shell and plugins each have their own group. Give all of them a
        // single grace period while the executor runs its normal waitpid cleanup.
        for (auto group : groups) kill(-group, SIGTERM);
        signal_group(pid, SIGTERM);
        deadline = Clock::now() + std::chrono::milliseconds(1500);
    }

    void check_timeout() {
        auto now = Clock::now();
        if (now < deadline) return;
        if (!stopping) return cancel("executor timed out");
        kill_groups();
        if (now >= deadline + std::chrono::milliseconds(700)) signal_group(pid, SIGKILL);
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

bool send_decision(Fd& link, const Json& data) noexcept {
    if (!link) return false;
    try {
        write_all(link.get(), dump(data) + "\n");
        return true;
    } catch (...) {
        link = Fd();
        return false;
    }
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

int run_wave_worker(int fd) {
    Fd channel_guard(fd);
    nonblocking(fd);
    std::string pending, line;
    auto deadline = Clock::now() + std::chrono::seconds(10);
    while (line.empty()) {
        if (interrupted || terminating) return 130;
        if (Clock::now() >= deadline) return 1;
        line = read_frame(fd, pending);
        if (!line.empty()) break;
        pollfd pfd{fd, POLLIN, 0};
        auto rc = poll(&pfd, 1, 25);
        if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            line = read_frame(fd, pending);
            if (line.empty()) return 1;
        }
    }
    std::vector<std::string> fallback_secrets;
    auto redact_fallback = [&](std::string text) {
        for (const auto& s : fallback_secrets)
            text = redact(std::move(text), s);
        return text;
    };
    std::string actor_id;
    try {
        auto boot = Json::parse(line);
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
        child.turn_id = u.value("turn_id", uint64_t{});
        child.timeout = u.value("timeout", cfg.timeout);
        child.channel = fd;

        cfg.assign("commander", commander, commander_effort);
        cfg.assign("executor", child.profile, child.effort);

        Options child_opt;
        child_opt.id = boot.at("id").get<std::string>();
        child_opt.session_id = boot.at("session_id").get<std::string>();
        child_opt.permission = permission;
        child_opt.commander = commander;
        child_opt.commander_effort = commander_effort;
        child_opt.executor = child.profile;
        child_opt.executor_effort = child.effort;
        child_opt.resume = false;
        child_opt.headless = false;
        child_opt.swarm = false;
        child_opt.prompt = child.task;
        child_opt.steps = boot.at("steps").get<int>();

        Corps worker(std::move(cfg), std::move(child_opt), Fd(), child);
        return worker.run();
    } catch (const std::exception& e) {
        try {
            Json result = {{"type", "subagent_result"},
                           {"payload",
                            {{"ok", false},
                             {"actor", actor_id},
                             {"summary", redact_fallback(e.what())},
                             {"changes", Json::array()},
                             {"risks", {"worker exception"}}}}};
            write_all(fd, dump(result) + "\n");
        } catch (...) {
        }
        return 1;
    }
}

Result WaveScheduler::spawn(const Json& args, const std::string& call_id) {
    auto& cfg = corps_.cfg_;
    auto& opt = corps_.opt_;
    auto& unit_ctx = corps_.unit_;
    auto& meta = corps_.meta_;
    auto& log = corps_.log_;
    auto& files = corps_.files_;
    auto& plugins = corps_.plugins_;
    auto& approvals = corps_.approvals_;
    auto& actor = corps_.actor_;
    if (unit_ctx.active()) throw Error("maximum depth is 2");
    auto tasks = args.contains("units") ? args.at("units") : Json::array({args});
    if (tasks.empty()) throw Error("spawn_unit requires at least one task");
    if (tasks.size() > static_cast<size_t>(cfg.slots)) {
        return {dump({{"error", "max_concurrent_units exceeded"},
                      {"limit", cfg.slots},
                      {"active_slots", meta.at("active_units")}}),
                "error"};
    }
    const auto wave = wave_name(corps_.wave_ + 1);
    auto dir = cfg.paths.run / (actor + "." + wave);
    std::vector<Job> jobs;
    std::set<std::string> names{"leader"}, mailboxes{"leader"}, claims;
    for (const auto& task : tasks) {
        Job job;
        auto& unit = job.unit;
        auto number = std::to_string(jobs.size() + 1);
        unit.actor = actor + "/" + wave + "/unit-" + number;
        unit.name = task.value("name", "unit-" + number);
        if (!identifier(unit.name) || !names.insert(folded(unit.name)).second)
            throw Error("invalid or duplicate unit name");
        mailboxes.insert(unit.name);
        unit.task = trim(task.value("task", ""));
        if (unit.task.empty() || unit.task.size() > 32768) throw Error("invalid execution brief");
        if (task.contains("context")) {
            if (!task.at("context").is_string())
                throw Error("execution context must be a string");
            auto ctx = task.at("context").get<std::string>();
            if (ctx.size() > 65536) throw Error("execution context exceeds 64 KiB");
            unit.task += "\nRelevant context:\n" + ctx;
        }
        if (unit.task.size() > 128 * 1024) throw Error("execution brief exceeds 128 KiB");
        Json preset = Json::object();
        if (task.contains("preset")) {
            auto found = plugins.find(task.at("preset"), "preset");
            if (!found) throw Error("unknown executor preset");
            preset = *found;
            unit.system = preset.value("system_prompt", "");
            if (preset.contains("allowed_tools"))
                unit.allowed = preset.at("allowed_tools").get<std::set<std::string>>();
        }
        unit.profile = task.value("profile", preset.value("preferred_profile", cfg.executor));
        const auto& target = cfg.select("executor", unit.profile);
        auto chosen = task.value("reasoning_level", preset.value("preferred_reasoning", ""));
        if (chosen.empty()) {
            std::optional<std::string> inherit =
                unit.profile == cfg.executor ? std::optional<std::string>(cfg.executor_effort)
                                             : std::nullopt;
            chosen = target.reasoning.resolve_on_switch(inherit).value_or("");
        }
        unit.effort = with_effort(target, chosen).reasoning_level.value_or("");
        unit.dir = dir;
        unit.turn_id = corps_.turn_id_;
        unit.timeout = task.value("timeout_sec", cfg.timeout);
        job.steps = task.value("max_turns", cfg.unit_turns);
        unit.restricted = task.contains("files");
        for (auto& file : task.value("files", Json::array())) {
            auto path = files.checked(file.get<std::string>());
            if (path.find_first_of("*?[]") != path.npos || fs::is_directory(cfg.paths.root / path))
                throw Error("unit assignments must use exact file paths");
            auto key = folded(path);
            for (auto& other : claims)
                if (other == key || key.starts_with(other + "/") || other.starts_with(key + "/"))
                    throw Error("conflicting file ownership: " + path);
            claims.insert(key);
            unit.files.push_back(path);
        }
        jobs.push_back(std::move(job));
    }
    ++corps_.wave_;
    {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    private_dir(dir);
    private_dir(cfg.paths.sessions / (actor + ".sub"));
    meta["active_units"] = Json::array();
    for (auto& job : jobs) {
        auto& u = job.unit;
        u.peers = mailboxes;
        auto route = with_effort(cfg.profiles.at(u.profile), u.effort);
        Json row = {{"actor", u.actor},
                    {"call_id", call_id},
                    {"wave_index", corps_.wave_},
                    {"name", u.name},
                    {"task", clip(u.task, 500)},
                    {"files", u.files},
                    {"changes", Json::array()},
                    {"profile", route.name},
                    {"reasoning_level", route.level()},
                    {"protocol", route.origin()},
                    {"status", "assigned"},
                    {"max_turns", job.steps},
                    {"timeout_sec", u.timeout}};
        log->append("subagent_spawn", row, nullptr, &route);
        meta["active_units"].push_back(row);
    }
    corps_.refresh();
    if (corps_.interactive_) render_units(meta.at("active_units"));
    auto finalize = [&] {
        meta["last_units"] = meta.at("active_units");
        meta["active_units"] = Json::array();
        corps_.refresh();
        for (auto& name : mailboxes)
            unlink((dir / (name + ".inbox.jsonl")).c_str());
        rmdir(dir.c_str());
    };
    auto consume = [&](Job& job, Json& row, bool cleanup = false) {
        if (!job.link) return;
        // Once waitpid has reaped the unit this is the last chance to read its report.
        bool dirty = false;
        for (int j = 0; job.pid < 0 || j < 96; ++j) {
            std::string line;
            try {
                line = read_frame(job.link.get(), job.pending);
            } catch (const Error&) {
                job.link = Fd();
                break;
            }
            if (line.empty()) break;
            try {
                auto event = Json::parse(line);
                auto type = event.at("type").get<std::string>();
                if (type == "group_open" || type == "group_closed") {
                    auto group = event.at("pid").get<pid_t>();
                    if (group <= 0) {
                        job.link = Fd();
                        if (!cleanup && !job.stopping) job.cancel("invalid executor process group");
                        break;
                    }
                    if (type == "group_open") {
                        job.groups.insert(group);
                        if (job.stopping) kill(-group, SIGTERM);
                    } else
                        job.groups.erase(group);
                    continue;
                }
                if (cleanup) continue;
                if (type == "unit_state") {
                    row["status"] = event.at("status");
                    row["context_tokens"] = event.at("context_tokens");
                } else if (type == "approval_requested") {
                    approvals.enqueue_external(event.at("payload"));
                    row["status"] = "awaiting_approval";
                } else if (type == "file_mutation") {
                    auto file = event.at("payload").at("path").get<std::string>();
                    corps_.changes_.insert(file);
                    row["changes"].push_back(file);
                } else if (type == "subagent_result") {
                    job.result = event.at("payload");
                    continue;
                }
                if (type != "approval_resolved") corps_.emit(event);
                if (type == "approval_requested" || type == "unit_state" || type == "file_mutation")
                    dirty = true;
            } catch (const std::exception&) {
                job.link = Fd();
                if (!cleanup && !job.stopping) job.cancel("invalid executor frame");
                break;
            }
        }
        if (dirty && !cleanup) corps_.refresh();
    };
    const auto exe = program_path().string();
    auto state_env = "KILNCODE_HOME=" + cfg.paths.home.string();
    std::vector<char*> envp;
    for (char** entry = environ; *entry; ++entry)
        if (!std::string_view(*entry).starts_with("KILNCODE_HOME=")) envp.push_back(*entry);
    envp.push_back(state_env.data());
    envp.push_back(nullptr);
    Json secrets_json = Json::object();
    for (const auto& [var, val] : cfg.secrets)
        secrets_json[var] = val;
    Json cleared_json = Json::array();
    for (const auto& var : cfg.explicitly_cleared)
        cleared_json.push_back(var);

    std::cout.flush();
    std::cerr.flush();
    try {
        for (auto& job : jobs) {
            corps_.check();
            int pair[2]{-1, -1};
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
                system_error("open executor channel");
            job.link = Fd(relocate_high(pair[0]));
            Fd peer(relocate_high(pair[1]));
            nonblocking(job.link.get());
            int child_fd = (peer.get() == 3) ? 4 : 3;
            std::string fd_arg = std::to_string(child_fd);

            SpawnGuard spawn_guard;
            SpawnGuard::check(posix_spawn_file_actions_adddup2(&spawn_guard.actions, peer.get(),
                                                               child_fd));
            SpawnGuard::check(posix_spawn_file_actions_addopen(&spawn_guard.actions, 0, "/dev/null",
                                                               O_RDONLY, 0));
            SpawnGuard::check(posix_spawn_file_actions_addopen(&spawn_guard.actions, 1, "/dev/null",
                                                               O_WRONLY, 0));
            SpawnGuard::check(posix_spawn_file_actions_addopen(&spawn_guard.actions, 2, "/dev/null",
                                                               O_WRONLY, 0));
            sigset_t signals;
            sigemptyset(&signals);
            sigaddset(&signals, SIGPIPE);
            sigaddset(&signals, SIGINT);
            sigaddset(&signals, SIGTERM);
            sigaddset(&signals, SIGHUP);
            SpawnGuard::check(posix_spawnattr_setsigdefault(&spawn_guard.attrs, &signals));
            SpawnGuard::check(posix_spawnattr_setflags(&spawn_guard.attrs,
                                                       POSIX_SPAWN_SETPGROUP |
                                                           POSIX_SPAWN_SETSIGDEF));
            SpawnGuard::check(posix_spawnattr_setpgroup(&spawn_guard.attrs, 0));

            std::vector<char*> argv{const_cast<char*>(exe.c_str()),
                                    const_cast<char*>("--internal-worker-fd"),
                                    const_cast<char*>(fd_arg.c_str()), nullptr};
            pid_t pid = -1;
            SpawnGuard::check(posix_spawn(&pid, exe.c_str(), &spawn_guard.actions,
                                          &spawn_guard.attrs, argv.data(), envp.data()));
            peer = Fd();
            job.pid = pid;
            job.deadline = Clock::now() + std::chrono::seconds(job.unit.timeout);

            const auto& u = job.unit;
            Json unit_json = {{"name", u.name},
                              {"actor", u.actor},
                              {"profile", u.profile},
                              {"effort", u.effort},
                              {"task", u.task},
                              {"system", u.system},
                              {"files", u.files},
                              {"restricted", u.restricted},
                              {"peers", u.peers},
                              {"allowed", u.allowed ? Json(*u.allowed) : Json(nullptr)},
                              {"dir", u.dir.string()},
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
                         {"id", opt.id},
                         {"session_id", opt.session_id},
                         {"unit", unit_json}};
            auto frame = dump(boot) + "\n";
            if (!write_bootstrap(
                    job.link, frame, [&] { corps_.pulse(); },
                    [&] { return interrupted || terminating || corps_.paused_ || corps_.stop_; })) {
                if (interrupted || terminating || corps_.paused_ || corps_.stop_) {
                    job.cancel(corps_.paused_ ? "paused" : "interrupted");
                } else if (!job.stopping) {
                    job.cancel("failed to initialize executor");
                }
            }
        }
        size_t remaining = jobs.size();
        while (remaining) {
            corps_.pulse();
            for (size_t i = 0; i < jobs.size(); ++i) {
                auto& job = jobs[i];
                if (job.pid < 0) continue;
                auto& row = meta["active_units"][i];
                consume(job, row);
                if (interrupted || terminating || corps_.paused_ || corps_.stop_)
                    job.cancel(corps_.paused_ ? "paused" : "interrupted");
                job.check_timeout();
                int status = 0;
                auto done = waitpid(job.pid, &status, WNOHANG);
                if (done < 0 && errno != EINTR) system_error("wait for executor");
                if (done != job.pid) {
                    if (job.link && !job.stopping) {
                        for (const auto& decision : approvals.take_decisions_for(job.unit.actor)) {
                            if (!send_decision(job.link, decision)) break;
                        }
                    }
                    continue;
                }
                job.pid = -1;
                --remaining;
                consume(job, row);
                job.kill_groups(); // Abnormal executor exit, no group_closed frame.
                corps_.close_pending(job.unit.actor);
                const bool process_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
                const bool ok = process_ok && job.result.is_object() &&
                                job.result.value("ok", false) && !job.stopping;
                if (!job.result.is_object())
                    job.result = {{"actor", job.unit.actor},
                                  {"summary", "executor exited without a report"},
                                  {"risks", {"missing report"}}};
                auto& report = job.result;
                report["name"] = job.unit.name;
                report["ok"] = ok;
                report["process_ok"] = process_ok;
                if (job.stopping) report["summary"] = job.stop_reason;
                if (!report.contains("changes")) report["changes"] = row.at("changes");
                row["status"] = ok ? "done" : job.stopping ? "interrupted" : "error";
                row["changes"] = report.at("changes");
                row["summary"] = clip(report.value("summary", ""), 400);
                auto route = with_effort(cfg.profiles.at(job.unit.profile), job.unit.effort);
                log->append("subagent_result", report, nullptr, &route);
                if (!opt.headless)
                    std::cerr << "  " << (ok ? "✓ " : "× ") << job.unit.name << "  "
                              << one_line(report.value("summary", ""), 160) << "\n";
                corps_.refresh();
            }
            if (remaining) poll(nullptr, 0, 20);
        }
    } catch (...) {
        for (size_t i = 0; i < jobs.size(); ++i) {
            try {
                consume(jobs[i], meta["active_units"][i], true);
            } catch (...) {
            }
            jobs[i].cancel("cancelled");
        }
        for (size_t i = 0; i < jobs.size(); ++i) {
            auto& job = jobs[i];
            if (job.pid > 0) {
                for (;;) {
                    auto done = waitpid(job.pid, nullptr, WNOHANG);
                    if (done == job.pid || (done < 0 && errno != EINTR)) break;
                    try {
                        consume(job, meta["active_units"][i], true);
                    } catch (...) {
                    }
                    job.check_timeout();
                    poll(nullptr, 0, 20);
                }
                job.pid = -1;
                try {
                    consume(job, meta["active_units"][i], true);
                } catch (...) {
                }
            }
            job.kill_groups();
            try {
                corps_.close_pending(job.unit.actor);
            } catch (...) {
            }
        }
        try {
            finalize();
        } catch (...) {
        }
        throw;
    }
    Json report = {{"wave", wave}, {"reports", Json::array()}, {"messages", Json::array()}};
    bool ok = true;
    for (auto& job : jobs) {
        ok = ok && job.result.at("ok").get<bool>();
        if (jobs.size() > 4)
            job.result["summary"] = clip(job.result.value("summary", ""), 10240 / jobs.size());
        report["reports"].push_back(job.result);
    }
    for (auto& message : lines(dir / "leader.inbox.jsonl")) {
        if (dump(report).size() + dump(message).size() < output_limit - 200)
            report["messages"].push_back(message);
        else
            report["messages_omitted"] = report.value("messages_omitted", 0) + 1;
    }
    auto encoded = encode_wave_report(report);
    finalize();
    // Do not throw Cancelled after finalize() has already unlinked leader.inbox.jsonl;
    // Corps::turn checks cancellation right after committing this tool_result.
    try {
        corps_.pulse();
    } catch (...) {
    }
    return {encoded, ok ? "ok" : "error"};
}
} // namespace kilncode
