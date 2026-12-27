#include "peers.hpp"
#include "session.hpp"
#include "tools.hpp"
#include <algorithm>
#include <cctype>
#include <fcntl.h>
#include <iostream>
#include <set>
#include <sys/file.h>
#include <sys/wait.h>

namespace kiln {
std::vector<Fd> workspace_lock(const Config& config) {
    std::vector<Fd> locks;
    if (config.worker() || config.permission == Permission::ReadOnly) return locks;
    auto path = config.root;
    for (;;) {
        Fd fd(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!fd) system_error("open workspace for locking");
        auto mode = path == config.root ? LOCK_EX : LOCK_SH;
        if (flock(fd.get(), mode | LOCK_NB) != 0)
            throw Error("workspace busy: another KilnCode turn owns this directory; use "
                        "--read-only or /swarm");
        locks.push_back(std::move(fd));
        if (path == path.root_path()) break;
        path = path.parent_path();
    }
    return locks;
}

Json task_schema() {
    Json fields{
        {"name", {{"type", "string"}, {"description", "Unique short ASCII name, not leader"}}},
        {"task",
         {{"type", "string"},
          {"description", "Goal, relevant context and coordination instructions"}}},
        {"files",
         {{"type", "array"},
          {"items", {{"type", "string"}}},
          {"description",
           "Exact relative file paths owned exclusively by this worker. No globs."}}}};
    return {{"type", "array"},
            {"minItems", 2},
            {"maxItems", 4},
            {"items",
             {{"type", "object"},
              {"properties", fields},
              {"required", {"name", "task", "files"}},
              {"additionalProperties", false}}}};
}

namespace {
struct Job {
    Config config;
    std::string prompt;
    pid_t pid = -1;
    bool succeeded = false;
};

std::string folded(std::string path) {
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return path;
}

std::vector<Job> plan(const Config& leader, const std::string& parent, const std::string& team,
                      const Json& tasks) {
    if (!tasks.is_array() || tasks.size() < 2 || tasks.size() > 4)
        throw Error("delegate requires 2 to 4 workers");
    std::set<std::string> names{"leader"};
    std::map<std::string, std::string> owners;
    std::vector<Job> jobs;
    Files files(leader);
    for (const auto& task : tasks) {
        Config worker = leader;
        worker.swarm = false;
        worker.team = team;
        worker.parent = parent;
        worker.name = task.at("name").get<std::string>();
        if (!valid_name(worker.name) || !names.insert(folded(worker.name)).second)
            throw Error("invalid or duplicate worker name");
        auto prompt = trim(task.at("task").get<std::string>());
        if (prompt.empty() || prompt.size() > 16384) throw Error("invalid worker task");
        const auto& paths = task.at("files");
        if (!paths.is_array() || paths.size() > 32) throw Error("invalid worker files");
        if (leader.permission == Permission::ReadOnly && !paths.empty())
            throw Error("read-only swarm requires empty files lists");
        for (const auto& raw : paths) {
            auto path = files.checked(raw.get<std::string>()).string();
            if (path == "." || path.find_first_of("*?[]\r\n") != path.npos ||
                fs::is_directory(leader.root / path))
                throw Error("assign exact file paths only");
            auto key = folded(path);
            for (const auto& [other, owner] : owners) {
                if (other == key || other.starts_with(key + "/") || key.starts_with(other + "/"))
                    throw Error("conflicting file ownership: " + path + " (" + owner + ", " +
                                worker.name + ")");
            }
            owners.emplace(key, worker.name);
            worker.owned.push_back(path);
        }
        worker.permission = paths.empty() ? Permission::ReadOnly : leader.permission;
        jobs.push_back({std::move(worker), std::move(prompt)});
    }
    return jobs;
}

void execute(Job& job) {
    auto pid = fork();
    if (pid < 0) system_error("start worker");
    if (pid == 0) {
        Fd null(open("/dev/null", O_RDWR));
        if (!null || dup2(null.get(), STDOUT_FILENO) < 0) _exit(1);
        try {
            auto status = run_agent(job.config, "", job.prompt);
            _exit(status);
        } catch (...) {
            _exit(1);
        }
    }
    job.pid = pid;
}

void join(Job& job) {
    if (job.pid <= 0) return;
    int status = 0;
    for (;;) {
        if (interrupted) kill(job.pid, SIGTERM);
        auto rc = waitpid(job.pid, &status, 0);
        if (rc == job.pid) {
            job.succeeded = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            break;
        }
        if (errno != EINTR) break;
    }
    job.pid = -1;
}
}

Result delegate(const Config& config, Mailbox* mailbox, const std::string& parent,
                const Json& tasks) {
    const auto team = new_id();
    auto jobs = plan(config, parent, team, tasks);
    Config lead = config;
    lead.team = team;
    lead.name = "leader";
    Mailbox leader(lead);
    Json names = Json::array();
    for (auto& job : jobs) {
        Mailbox registration(job.config);
        registration.update(
            {{"status", "assigned"}, {"files", job.config.owned}, {"task", job.prompt}});
        names.push_back(job.config.name);
        std::cerr << "    @" << job.config.name << "  "
                  << (job.config.owned.empty() ? "只读" : printable(dump(job.config.owned)))
                  << "\n";
    }
    if (mailbox) mailbox->update({{"status", "coordinating"}, {"workers", names}, {"team", team}});
    std::cout.flush();
    std::cerr.flush();
    try {
        for (auto& job : jobs) {
            if (interrupted) break;
            execute(job);
        }
    } catch (...) {
        for (auto& job : jobs)
            join(job);
        throw;
    }
    for (auto& job : jobs)
        join(job);
    if (mailbox) mailbox->update({{"status", "reviewing"}});
    Json reports = Json::array();
    bool ok = true;
    for (const auto& job : jobs) {
        auto file = lead.board() / (job.config.name + ".json");
        auto status = read_json(file);
        // A worker killed while waiting on the model cannot publish a final status.
        if (!job.succeeded && status.value("status", "") != "error") {
            status["status"] = interrupted ? "interrupted" : "error";
            status["last"] = interrupted ? "interrupted" : "worker exited unexpectedly";
            status["time"] = timestamp();
            save_json(file, status);
        }
        const bool success = job.succeeded && status.value("status", "") == "done";
        ok = ok && success;
        std::cerr << "    " << (success ? "✓ " : "× ") << job.config.name << "  "
                  << status.value("session", "") << "\n";
        reports.push_back({{"name", job.config.name},
                           {"ok", success},
                           {"files", job.config.owned},
                           {"session", status.value("session", "")},
                           {"summary", status.value("last", "")},
                           {"changes", status.value("changes", Json::array())},
                           {"failures", status.value("failures", Json::array())}});
    }
    Json result{{"team", team}, {"reports", reports}, {"messages", Json::array()}};
    if (dump(result).size() > output_limit - 1024) {
        for (auto& report : result["reports"]) {
            report.erase("files");
            report["summary"] = clip(report["summary"].get<std::string>(), 512);
            if (dump(report["changes"]).size() > 1500) {
                report["change_count"] = report["changes"].size();
                report.erase("changes");
            }
        }
        result["compact"] = true;
    }
    size_t remaining = output_limit - std::min(output_limit, dump(result).size() + 128);
    size_t omitted = 0;
    while (leader.pending()) {
        auto incoming = leader.receive();
        if (incoming.empty()) break;
        for (auto& msg : incoming) {
            auto length = dump(msg).size() + 1;
            if (length > remaining) {
                ++omitted;
                continue;
            }
            remaining -= length;
            result["messages"].push_back(std::move(msg));
        }
    }
    if (omitted) result["messages_omitted"] = omitted;
    return {dump(result), ok ? "ok" : "error"};
}
}
