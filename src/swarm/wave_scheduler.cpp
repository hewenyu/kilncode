#include "corps/commander.hpp"
#include <algorithm>
#include <cctype>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>

namespace kilncode {
namespace {
void signal_group(pid_t pid, int sig) {
    if (kill(-pid, sig) < 0 && errno == ESRCH) kill(pid, sig);
}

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
void send_decision(int fd, const Json& data) {
    try {
        write_all(fd, dump(data) + "\n");
    } catch (const std::exception&) {
        throw Error("executor approval channel closed");
    }
}
} // namespace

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
        if (task.contains("context"))
            unit.task += "\nRelevant context:\n" + task.value("context", "");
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
            auto event = Json::parse(line);
            auto type = event.at("type").get<std::string>();
            if (type == "group_open" || type == "group_closed") {
                auto group = event.at("pid").get<pid_t>();
                if (group <= 0) throw Error("invalid executor process group");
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
        }
        if (dirty) corps_.refresh();
    };
    std::cout.flush();
    std::cerr.flush();
    try {
        for (auto& job : jobs) {
            corps_.check();
            int pair[2];
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
                system_error("open executor channel");
            job.link = Fd(pair[0]);
            Fd peer(pair[1]);
            nonblocking(job.link.get());
            nonblocking(peer.get());
            pid_t pid = fork();
            if (pid < 0) system_error("fork executor");
            if (pid == 0) {
                setpgid(0, 0);
                corps_.server_->detach();
                corps_.plugins_.detach_in_child();
                log.reset();
                corps_.ownership_ = Fd();
                for (auto& other : jobs)
                    other.link = Fd();
                auto child = job.unit;
                child.channel = peer.get();
                auto config = cfg;
                config.executor = child.profile;
                config.executor_effort = child.effort;
                auto child_opt = opt;
                child_opt.resume = false;
                child_opt.headless = false;
                child_opt.swarm = false;
                child_opt.prompt = child.task;
                child_opt.steps = job.steps;
                int rc = 1;
                try {
                    Corps worker(std::move(config), std::move(child_opt), Fd(), child);
                    rc = worker.run();
                } catch (const std::exception& e) {
                    try {
                        Json result = {{"type", "subagent_result"},
                                       {"payload",
                                        {{"ok", false},
                                         {"actor", child.actor},
                                         {"summary", cfg.clean(e.what())},
                                         {"changes", Json::array()},
                                         {"risks", {"worker exception"}}}}};
                        write_all(peer.get(), dump(result) + "\n");
                    } catch (...) {
                    }
                }
                _exit(rc);
            }
            job.pid = pid;
            setpgid(pid, pid);
            job.deadline = Clock::now() + std::chrono::seconds(job.unit.timeout);
        }
        size_t remaining = jobs.size();
        while (remaining) {
            corps_.pulse();
            for (size_t i = 0; i < jobs.size(); ++i) {
                auto& job = jobs[i];
                if (job.pid < 0) continue;
                auto& row = meta["active_units"][i];
                consume(job, row);
                if (interrupted || terminating || corps_.paused_)
                    job.cancel(corps_.paused_ ? "paused" : "interrupted");
                job.check_timeout();
                if (job.link && !job.stopping) {
                    for (const auto& decision : approvals.take_decisions_for(job.unit.actor))
                        send_decision(job.link.get(), decision);
                }
                int status = 0;
                auto done = waitpid(job.pid, &status, WNOHANG);
                if (done < 0 && errno != EINTR) system_error("wait for executor");
                if (done != job.pid) continue;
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
        for (auto& job : jobs)
            job.cancel("cancelled");
        for (size_t i = 0; i < jobs.size(); ++i) {
            auto& job = jobs[i];
            if (job.pid > 0) {
                for (;;) {
                    auto done = waitpid(job.pid, nullptr, WNOHANG);
                    if (done == job.pid || (done < 0 && errno != EINTR)) break;
                    consume(job, meta["active_units"][i], true);
                    job.check_timeout();
                    poll(nullptr, 0, 20);
                }
                job.pid = -1;
                consume(job, meta["active_units"][i], true);
            }
            job.kill_groups();
            corps_.close_pending(job.unit.actor);
        }
        finalize();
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
    finalize();
    corps_.check();
    return {encode_wave_report(report), ok ? "ok" : "error"};
}
} // namespace kilncode
