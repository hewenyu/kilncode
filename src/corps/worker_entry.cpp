#include "corps/commander.hpp"
#include "ipc/uds.hpp"
#include "swarm/wave_scheduler_internal.hpp"
#include <algorithm>
#include <cstdlib>
#include <poll.h>

namespace kilncode {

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
