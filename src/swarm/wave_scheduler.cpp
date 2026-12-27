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
struct Job {
    Unit unit;
    int steps = 0;
    pid_t pid = -1;
    Fd link;
    std::string pending, stop_reason;
    Json result;
    Clock::time_point deadline{};
    bool stopping = false;

    void cancel(const std::string& reason) {
        if (pid <= 0 || stopping) return;
        stop_reason = reason;
        stopping = true;
        kill(pid, SIGTERM);
        deadline = Clock::now() + std::chrono::milliseconds(2200);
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
    auto bytes = dump(data) + "\n";
    if (write(fd, bytes.data(), bytes.size()) != ssize_t(bytes.size()))
        throw Error("executor approval channel closed");
}
}

Result Corps::spawn(const Json& args) {
    if (unit_.active()) throw Error("maximum depth is 2");
    auto tasks = args.contains("units") ? args.at("units") : Json::array({args});
    if (tasks.empty()) throw Error("spawn_unit requires at least one task");
    if (tasks.size() > static_cast<size_t>(cfg_.slots)) {
        return {dump({{"error", "max_concurrent_units exceeded"},
                      {"limit", cfg_.slots},
                      {"active_slots", meta_.at("active_units")}}),
                "error"};
    }
    const auto wave = wave_name(wave_ + 1);
    auto dir = cfg_.paths.run / (actor_ + "." + wave);
    std::vector<Job> jobs;
    std::set<std::string> names{"leader"}, mailboxes{"leader"}, claims;
    for (const auto& task : tasks) {
        Job job;
        auto& unit = job.unit;
        auto number = std::to_string(jobs.size() + 1);
        unit.actor = actor_ + "/" + wave + "/unit-" + number;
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
            auto found = plugins_.find(task.at("preset"), "preset");
            if (!found) throw Error("unknown executor preset");
            preset = *found;
            unit.system = preset.value("system_prompt", "");
            if (preset.contains("allowed_tools"))
                unit.allowed = preset.at("allowed_tools").get<std::set<std::string>>();
        }
        unit.profile = task.value("profile", preset.value("preferred_profile", cfg_.executor));
        const auto& target = cfg_.select("executor", unit.profile);
        auto chosen = task.value("reasoning_level", preset.value("preferred_reasoning", ""));
        if (chosen.empty())
            chosen = target.reasoning.resolve_on_switch(cfg_.executor_effort).value_or("");
        unit.effort = with_effort(target, chosen).reasoning_level.value_or("");
        unit.dir = dir;
        unit.turn_id = turn_id_;
        unit.timeout = task.value("timeout_sec", cfg_.timeout);
        job.steps = task.value("max_turns", cfg_.unit_turns);
        unit.restricted = task.contains("files");
        for (auto& file : task.value("files", Json::array())) {
            auto path = files_.checked(file.get<std::string>());
            if (path.find_first_of("*?[]") != path.npos || fs::is_directory(cfg_.paths.root / path))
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
    ++wave_;
    private_dir(dir);
    private_dir(cfg_.paths.sessions / (actor_ + ".sub"));
    meta_["active_units"] = Json::array();
    for (auto& job : jobs) {
        auto& u = job.unit;
        u.peers = mailboxes;
        auto route = with_effort(cfg_.profiles.at(u.profile), u.effort);
        Json row = {{"actor", u.actor},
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
        log_->append("subagent_spawn", row, nullptr, &route);
        meta_["active_units"].push_back(row);
    }
    refresh();
    if (interactive_) render_units(meta_.at("active_units"));
    auto finalize = [&] {
        meta_["last_units"] = meta_.at("active_units");
        meta_["active_units"] = Json::array();
        refresh();
        for (auto& name : mailboxes)
            unlink((dir / (name + ".inbox.jsonl")).c_str());
        rmdir(dir.c_str());
    };
    auto consume = [&](Job& job, Json& row) {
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
            if (type == "unit_state") {
                row["status"] = event.at("status");
                row["context_tokens"] = event.at("context_tokens");
            } else if (type == "approval_requested") {
                const auto& req = event.at("payload");
                pending_[req.at("approval_id").get<std::string>()] = req;
                row["status"] = "awaiting_approval";
            } else if (type == "file_mutation") {
                auto file = event.at("payload").at("path").get<std::string>();
                changes_.insert(file);
                row["changes"].push_back(file);
            } else if (type == "subagent_result") {
                job.result = event.at("payload");
                continue;
            }
            if (type != "approval_resolved") emit(event);
            if (type == "approval_requested" || type == "unit_state" || type == "file_mutation")
                dirty = true;
        }
        if (dirty) refresh();
    };
    std::cout.flush();
    std::cerr.flush();
    try {
        for (auto& job : jobs) {
            check();
            int pair[2];
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
                system_error("open executor channel");
            job.link = Fd(pair[0]);
            Fd peer(pair[1]);
            nonblocking(job.link.get());
            if (fcntl(peer.get(), F_SETFD, FD_CLOEXEC) < 0)
                system_error("prepare executor channel");
            pid_t pid = fork();
            if (pid < 0) system_error("fork executor");
            if (pid == 0) {
                setpgid(0, 0);
                server_->detach();
                log_.reset();
                ownership_ = Fd();
                for (auto& other : jobs)
                    other.link = Fd();
                auto child = job.unit;
                child.channel = peer.get();
                auto config = cfg_;
                config.commander = child.profile;
                config.commander_effort = child.effort;
                auto opt = opt_;
                opt.resume = false;
                opt.headless = false;
                opt.swarm = false;
                opt.prompt = child.task;
                opt.steps = job.steps;
                int rc = 1;
                try {
                    Corps worker(std::move(config), std::move(opt), Fd(), child);
                    rc = worker.run();
                } catch (const std::exception& e) {
                    try {
                        Json result = {{"type", "subagent_result"},
                                       {"payload",
                                        {{"ok", false},
                                         {"actor", child.actor},
                                         {"summary", cfg_.clean(e.what())},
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
            pulse();
            for (size_t i = 0; i < jobs.size(); ++i) {
                auto& job = jobs[i];
                if (job.pid < 0) continue;
                auto& row = meta_["active_units"][i];
                consume(job, row);
                if (interrupted || terminating || paused_)
                    job.cancel(paused_ ? "paused" : "interrupted");
                if (Clock::now() >= job.deadline) {
                    if (job.stopping)
                        kill(job.pid, SIGKILL);
                    else
                        job.cancel("executor timed out");
                }
                if (job.link && !job.stopping) {
                    for (auto it = decisions_.begin(); it != decisions_.end();) {
                        if (it.value().at("actor") != job.unit.actor) {
                            ++it;
                            continue;
                        }
                        send_decision(job.link.get(), it.value());
                        it = decisions_.erase(it);
                    }
                }
                int status = 0;
                auto done = waitpid(job.pid, &status, WNOHANG);
                if (done < 0 && errno != EINTR) system_error("wait for executor");
                if (done != job.pid) continue;
                job.pid = -1;
                --remaining;
                consume(job, row);
                close_pending(job.unit.actor);
                const bool ok = job.result.is_object() && job.result.value("ok", false) &&
                                WIFEXITED(status) && WEXITSTATUS(status) == 0 && !job.stopping;
                if (!job.result.is_object())
                    job.result = {{"actor", job.unit.actor},
                                  {"summary", "executor exited without a report"},
                                  {"risks", {"missing report"}}};
                auto& report = job.result;
                report["name"] = job.unit.name;
                report["ok"] = ok;
                if (job.stopping) report["summary"] = job.stop_reason;
                if (!report.contains("changes")) report["changes"] = row.at("changes");
                row["status"] = ok ? "done" : job.stopping ? "interrupted" : "error";
                row["changes"] = report.at("changes");
                row["summary"] = clip(report.value("summary", ""), 400);
                auto route = with_effort(cfg_.profiles.at(job.unit.profile), job.unit.effort);
                log_->append("subagent_result", report, nullptr, &route);
                if (!opt_.headless)
                    std::cerr << "  " << (ok ? "✓ " : "× ") << job.unit.name << "  "
                              << one_line(report.value("summary", ""), 160) << "\n";
                refresh();
            }
            if (remaining) poll(nullptr, 0, 20);
        }
    } catch (...) {
        for (auto& job : jobs)
            job.cancel("cancelled");
        for (auto& job : jobs) {
            if (job.pid > 0) {
                while (waitpid(job.pid, nullptr, WNOHANG) == 0) {
                    if (Clock::now() >= job.deadline) kill(job.pid, SIGKILL);
                    poll(nullptr, 0, 20);
                }
            }
            close_pending(job.unit.actor);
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
    check();
    if (dump(report).size() > output_limit) {
        for (auto& entry : report["reports"]) {
            entry = {{"ok", entry.at("ok")},
                     {"actor", entry.at("actor")},
                     {"summary", clip(entry.value("summary", ""), 300)}};
        }
        report["messages"] = Json::array();
        report["compact"] = true;
    }
    return {dump(report), ok ? "ok" : "error"};
}
}
