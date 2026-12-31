#include "swarm/swarm_board_internal.hpp"
#include "core/schema.hpp"
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <map>
#include <sys/file.h>

namespace kilncode {
namespace {

bool constant_time_eq(std::string_view a, std::string_view b) {
    if (a.size() != b.size() || a.empty()) return false;
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char acc = diff;
        diff = static_cast<unsigned char>(
            acc | (static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i])));
    }
    return diff == 0;
}

void check_controller(std::string_view id) {
    if (id.empty() || id.size() > 64 || !std::isalnum(static_cast<unsigned char>(id.front())) ||
        id.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.:@-") != id.npos)
        throw Error("invalid controller ID");
}

std::string generate_lease_token() {
    return sha256(new_id() + ":" + new_id() + ":" + std::to_string(getpid()) + ":" +
                  std::to_string(now_ms()));
}

Json unit_task_schema(const Settings& cfg) {
    auto str = [](std::string desc) { return Json{{"type", "string"}, {"description", desc}}; };
    auto integer = [](int max) { return Json{{"type", "integer"}, {"minimum", 1}, {"maximum", max}}; };
    auto path = str("Relative path in this workspace");
    return {{"type", "object"},
            {"properties",
             {{"name", str("Short unique name")},
              {"task", str("Self-contained task, constraints and expected report")},
              {"context", str("Relevant local context only")},
              {"files", {{"type", "array"}, {"items", path}}},
              {"required_tools",
               {{"type", "array"},
                {"items", {{"type", "string"}, {"enum", {"read_file", "edit_file", "shell"}}}}}},
              {"preset", str("Installed role preset")},
              {"max_turns", integer(cfg.unit_turns)},
              {"timeout_sec", integer(cfg.timeout)}}},
            {"required", Json::array({"task"})},
            {"additionalProperties", false}};
}

Json parse_units_input(const BoardOptions& opt, const Settings& cfg) {
    Json raw_units = Json::array();
    if (!opt.units.empty()) {
        for (const auto& item : opt.units) {
            auto parsed = Json::parse(item);
            if (!parsed.is_object()) throw Error("each --unit must be a JSON object");
            raw_units.push_back(std::move(parsed));
        }
    } else {
        std::string text;
        if (!opt.units_json.empty()) {
            text = opt.units_json;
        } else if (opt.units_file == "-") {
            constexpr size_t kMaxStdin = 1024 * 1024;
            char buf[8192];
            for (;;) {
                if (interrupted || terminating) throw Cancelled("interrupted");
                const auto n = read(STDIN_FILENO, buf, sizeof(buf));
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) system_error("read dispatch stdin");
                if (!n) break;
                if (text.size() + static_cast<size_t>(n) > kMaxStdin)
                    throw Error("units input exceeds 1 MiB");
                text.append(buf, static_cast<size_t>(n));
            }
        } else {
            text = slurp(opt.units_file, 1024 * 1024, true);
        }
        auto parsed = Json::parse(text);
        if (parsed.is_array()) {
            raw_units = std::move(parsed);
        } else if (parsed.is_object() && parsed.contains("units") && parsed.at("units").is_array()) {
            raw_units = std::move(parsed.at("units"));
        } else if (parsed.is_object()) {
            raw_units.push_back(std::move(parsed));
        } else {
            throw Error("units input must be a JSON object or array of unit objects");
        }
    }
    if (raw_units.empty()) throw Error("dispatch requires at least one unit task");
    if (raw_units.size() > static_cast<size_t>(cfg.slots))
        throw Error("max_concurrent_units exceeded, limit " + std::to_string(cfg.slots));

    const auto schema = unit_task_schema(cfg);
    for (auto& task : raw_units) {
        if (!task.is_object()) throw Error("each unit must be a JSON object");
        // Never allow per-task dispatch hints to override the user's configured executor route.
        task.erase("profile");
        task.erase("reasoning_level");
        validate_json_schema(schema, task, "unit", true);
    }
    return raw_units;
}

void print_lease_hint() {
    std::cout << "  继续派工请传 --token，保留接管权需每次传 --keep-open。"
                 "结束接管用 kilncode board complete。\n";
}

} // namespace

void print_board_line(const Json& b) {
    auto label = [](const std::string& status) -> std::string {
        static const std::map<std::string, std::string> labels = {
            {"open", "待接管"}, {"claimed", "已接管"}, {"closed", "已关闭"},
            {"stopped", "已停止"}, {"assigned", "排队中"}, {"running", "执行中"},
            {"thinking", "推理中"}, {"tool_running", "调用工具"}, {"awaiting_approval", "待审批"},
            {"interrupted", "已中断"}, {"not_started", "未启动"}, {"done", "完成"}, {"error", "失败"}};
        auto it = labels.find(status);
        return it == labels.end() ? printable(status) : it->second;
    };
    const auto& ctrl = b.at("controller");
    std::cout << (b.value("active", false) ? "● " : "○ ") << printable(b.value("name", ""))
              << "  ·  " << label(b.value("status", "open")) << "  ·  "
              << printable(b.value("permission_mode", "full"));
    if (ctrl.value("taken_over", false))
        std::cout << "  ·  主控 " << printable(ctrl.value("owner", ""));
    if (!b.value("executor_model", "").empty())
        std::cout << "  ·  " << printable(b.value("executor_model", ""));
    std::cout << "\n  " << printable(b.value("session_id", "")) << "  "
              << one_line(b.value("root", ""), 160) << "\n";
    if (!b.value("goal", "").empty())
        std::cout << "  " << one_line(b.value("goal", ""), 200) << "\n";
    std::cout << "  执行中 " << b.at("active_workers") << "  ·  排队 " << b.at("queued_workers")
              << "  ·  已完成 " << b.at("completed_workers") << "  ·  失败 " << b.at("failed_workers")
              << "\n";
    for (const auto& u : b.at("active_units")) {
        std::cout << "  → 第 " << u.at("wave_index") << " 波  执行者 " << printable(u.value("name", ""))
                  << "  ·  " << label(u.value("status", "assigned"));
        if (!u.value("tool", "").empty())
            std::cout << "  ·  " << printable(u.value("tool", "")) << "  "
                      << one_line(u.value("path", ""), 160);
        std::cout << "\n    " << one_line(u.value("task", ""), 200) << "\n";
    }
    for (const auto& r : b.at("reports")) {
        std::cout << (r.value("ok", false) ? "  ✓ " : "  × ") << "第 " << r.at("wave_index")
                  << " 波  " << printable(r.value("name", "")) << "  ·  "
                  << label(r.value("status", "done")) << "  "
                  << one_line(r.value("summary", ""), 160) << "\n";
    }
}

int resume_swarm_board(const Paths& base_paths, const std::string& id_or_name,
                       const std::string& task, const std::string& cli_permission,
                       const std::string& cli_executor, const std::string& cli_executor_effort,
                       int slots, bool json_out) {
    std::set<std::string> seen;
    auto plan = prepare_resume(base_paths, id_or_name, cli_permission, cli_executor,
                               cli_executor_effort, slots, seen);
    auto resumed = apply_resume(plan, task);
    if (json_out)
        std::cout << dump(resumed, 2) << "\n";
    else
        print_board_line(resumed);
    return 0;
}

int swarm_board_cli(const Paths& base_paths, BoardOptions opt) {
    const auto& sub = opt.subcommand;
    if (sub == "open") {
        std::vector<fs::path> targets =
            opt.repos.empty() ? std::vector<fs::path>{base_paths.root} : opt.repos;
        if (!opt.name.empty()) check_id(opt.name);
        if (!opt.permission.empty() && opt.permission != "full" && opt.permission != "auto")
            throw Error("permission mode must be full or auto");
        const int approval_timeout =
            opt.approval_timeout > 0 ? opt.approval_timeout : kDefaultApprovalTimeoutSec;

        // Pre-validate every target repository and config before creating any workspace or board.
        std::vector<Paths> target_paths;
        target_paths.reserve(targets.size());
        std::vector<Settings> target_cfgs;
        target_cfgs.reserve(targets.size());
        for (const auto& repo : targets) {
            Paths p(repo);
            Settings cfg(p, opt.permission);
            if (!opt.permission.empty()) cfg.set_permission(opt.permission);
            if (opt.slots) cfg.slots = opt.slots;
            if (!opt.executor.empty() || !opt.executor_effort.empty()) {
                if (!cfg.configured())
                    throw Error("尚未配置提供商，无法指定执行模型；请先配置提供商。");
                cfg.assign("executor", opt.executor.empty() ? cfg.executor : opt.executor,
                           opt.executor_effort);
            }
            target_paths.push_back(std::move(p));
            target_cfgs.push_back(std::move(cfg));
        }

        Json opened = Json::array();
        std::error_code home_ec;
        if (!fs::exists(base_paths.home, home_ec)) private_dir(base_paths.home);
        private_dir(base_paths.home / "workspaces");
        auto names_lock = lock_file(base_paths.home / "workspaces" / ".names.lock", LOCK_EX);
        if (!opt.name.empty()) {
            for (const auto& row : discover(base_paths, true, false))
                if (row.value("corps_id", "") == opt.name ||
                    row.value("session_id", "") == opt.name)
                    throw Error("name already assigned to a corps: " + opt.name);
            for (const auto& row : discover_swarms(base_paths, true, false))
                if (row.value("name", "") == opt.name || row.value("session_id", "") == opt.name)
                    throw Error("name already assigned to a swarm board: " + opt.name);
        }
        for (size_t i = 0; i < target_paths.size(); ++i) {
            auto& p = target_paths[i];
            auto& cfg = target_cfgs[i];
            p.init();
            const auto sid = new_id();
            const auto board_name = opt.name.empty() ? next_id(p) : opt.name;
            const auto clean_task = clip(cfg.clean(trim(opt.task)), 800);
            const auto label = clean_task.empty() ? std::string{} : short_label(clean_task);
            const auto routing = board_routing(cfg, cfg.mode());
            const auto ts = now_ms();

            Log log(cfg, sid, sid, p.sessions / (sid + ".jsonl"), false, RoleKind::Executor);
            ModelProfile empty, scratch;
            const auto& used = log_profile_or_empty(cfg, empty, scratch);
            log.append("session_meta",
                       {{"kind", "open"},
                        {"mode", "swarm_board"},
                        {"schema", 1},
                        {"session_id", sid},
                        {"name", board_name},
                        {"root", p.root.string()},
                        {"permission_mode", cfg.mode()},
                        {"routing", routing}},
                       nullptr, &used);
            log.append("board_state", {{"state", "open"}, {"task", clean_task}}, nullptr, &used);

            Json meta = {{"kind", "swarm_board"},
                         {"session_id", sid},
                         {"name", board_name},
                         {"root", p.root.string()},
                         {"board_state", "open"},
                         {"status", "open"},
                         {"online", false},
                         {"pid", 0},
                         {"task", clean_task},
                         {"label", label},
                         {"permission_mode", cfg.mode()},
                         {"max_concurrent_units", cfg.slots},
                         {"approval_timeout_sec", approval_timeout},
                         {"controller", ""},
                         {"last_controller", ""},
                         {"lease_token_hash", ""},
                         {"routing", routing},
                         {"session_windows", cfg.session_windows},
                         {"wave", uint64_t{0}},
                         {"active_units", Json::array()},
                         {"last_units", Json::array()},
                         {"reports", Json::array()},
                         {"changes", Json::array()},
                         {"changes_count", size_t{0}},
                         {"pending_approvals", Json::array()},
                         {"seq", log.seq()},
                         {"revision", uint64_t{1}},
                         {"created_ms", ts},
                         {"updated_ms", ts}};
            atomic_json(p.swarm_meta(sid), meta, true);
            opened.push_back(sanitize_swarm_public(meta, &cfg, 20, false));
        }
        if (opt.json) {
            if (targets.size() > 1)
                std::cout << dump({{"boards", opened}}, 2) << "\n";
            else
                std::cout << dump(opened.front(), 2) << "\n";
        } else {
            for (const auto& b : opened) print_board_line(b);
        }
        return 0;
    }

    if (sub == "list") {
        size_t omitted = 0;
        auto raw_rows = discover_swarms(base_paths, opt.all, false, &omitted);
        Json out = Json::array();
        for (const auto& row : raw_rows) {
            try {
                const auto root = row.contains("root") && row.at("root").is_string()
                                      ? row.at("root").get<std::string>()
                                      : std::string{};
                auto scrubber = make_scrubber(base_paths, root);
                out.push_back(sanitize_swarm_public(row, scrubber.get(),
                                                    static_cast<size_t>(opt.limit), true));
            } catch (const Json::exception&) {
                ++omitted;
            }
        }
        if (opt.json) {
            Json reply = {{"boards", out}};
            if (omitted) reply["omitted"] = omitted;
            std::cout << dump(reply, 2) << "\n";
        } else {
            if (out.empty())
                std::cout << "没有无指挥官蜂群看板。\n";
            else
                for (const auto& b : out) print_board_line(b);
            if (omitted)
                std::cerr << "  已跳过 " << omitted << " 条损坏的蜂群看板记录。\n";
        }
        return 0;
    }

    if (sub == "read") {
        auto found = find_swarm_board(base_paths, opt.args.front(), false);
        if (!found) throw Error("unknown swarm board: " + opt.args.front());
        Json pub;
        try {
            const auto root = found->contains("root") && found->at("root").is_string()
                                  ? found->at("root").get<std::string>()
                                  : std::string{};
            auto scrubber = make_scrubber(base_paths, root);
            pub = sanitize_swarm_public(*found, scrubber.get(), static_cast<size_t>(opt.limit),
                                        true);
        } catch (const Json::exception&) {
            throw Error("damaged swarm board metadata: " + opt.args.front());
        }
        if (opt.json)
            std::cout << dump(pub, 2) << "\n";
        else
            print_board_line(pub);
        return 0;
    }

    if (sub == "takeover") {
        check_controller(opt.controller);
        auto found = find_swarm_board(base_paths, opt.args.front(), true);
        if (!found) throw Error("unknown swarm board: " + opt.args.front());
        const auto sid = found->at("session_id").get<std::string>();
        Paths p = require_board_workspace(base_paths, *found);
        p.init();
        auto lock = lock_file(p.swarm_lock(sid), LOCK_EX | LOCK_NB);
        if (!lock)
            throw Error("swarm board already taken over and running: " +
                        found->value("controller", sid));
        auto meta = load_json(p.swarm_meta(sid));
        if (meta.empty()) throw Error("swarm board disappeared: " + sid);
        const auto state = meta.value("board_state", "");
        if (state == "running")
            throw Error("swarm board already taken over by " +
                        meta.value("controller", "another controller"));
        if (state != "open")
            throw Error("swarm board is " + state + "; resume with kilncode resume " + sid);

        const auto lease_token = generate_lease_token();
        meta["board_state"] = "running";
        meta["status"] = "claimed";
        meta["controller"] = opt.controller;
        meta["lease_token_hash"] = sha256(lease_token);
        meta["revision"] = meta.value("revision", uint64_t{}) + 1;
        meta["updated_ms"] = now_ms();
        Settings cfg(p, meta.value("permission_mode", "full"));
        Log log(cfg, sid, sid, p.sessions / (sid + ".jsonl"), true, RoleKind::Executor);
        ModelProfile empty, scratch;
        log.append("board_state",
                   {{"state", "running"}, {"status", "claimed"}, {"controller", opt.controller}},
                   nullptr, &log_profile_or_empty(cfg, empty, scratch));
        meta["seq"] = log.seq();
        atomic_json(p.swarm_meta(sid), meta, true);

        auto pub = sanitize_swarm_public(meta, &cfg, 20, false);
        pub["lease_token"] = lease_token;
        pub["next_action"] = "dispatch_or_complete";
        if (opt.json)
            std::cout << dump(pub, 2) << "\n";
        else {
            print_board_line(pub);
            std::cout << "  lease_token: " << lease_token << "\n";
            print_lease_hint();
        }
        return 0;
    }

    if (sub == "complete") {
        check_controller(opt.controller);
        auto found = find_swarm_board(base_paths, opt.args.front(), true);
        if (!found) throw Error("unknown swarm board: " + opt.args.front());
        const auto sid = found->at("session_id").get<std::string>();
        auto p = discovered_board_paths(base_paths, *found);
        p.init();
        auto lock = lock_file(p.swarm_lock(sid), LOCK_EX | LOCK_NB);
        if (!lock) throw Error("swarm board is currently running a wave: " + sid);
        auto meta = load_json(p.swarm_meta(sid));
        if (meta.empty()) throw Error("swarm board disappeared: " + sid);
        if (meta.value("board_state", "") != "running")
            throw Error("swarm board is not running: " + meta.value("board_state", ""));
        if (meta.value("controller", "") != opt.controller ||
            !constant_time_eq(sha256(opt.token), meta.value("lease_token_hash", "")))
            throw Error("swarm board already taken over by " +
                        meta.value("controller", "another controller"));

        meta["last_controller"] = opt.controller;
        meta["board_state"] = "stopped";
        meta["status"] = "stopped";
        meta["controller"] = "";
        meta["lease_token_hash"] = "";
        meta["revision"] = meta.value("revision", uint64_t{}) + 1;
        meta["updated_ms"] = now_ms();
        Settings cfg(p, meta.value("permission_mode", "full"), /*global_only=*/true);
        Log log(cfg, sid, sid, p.sessions / (sid + ".jsonl"), true, RoleKind::Executor);
        ModelProfile empty, scratch;
        log.append("board_state",
                   {{"state", "stopped"}, {"last_controller", opt.controller}}, nullptr,
                   &log_profile_or_empty(cfg, empty, scratch));
        meta["seq"] = log.seq();
        atomic_json(p.swarm_meta(sid), meta, true);

        auto pub = sanitize_swarm_public(meta, &cfg, 20, false);
        if (opt.json)
            std::cout << dump(pub, 2) << "\n";
        else
            print_board_line(pub);
        return 0;
    }

    if (sub == "dispatch") {
        check_controller(opt.controller);
        auto found = find_swarm_board(base_paths, opt.args.front(), true);
        if (!found) throw Error("unknown swarm board: " + opt.args.front());
        const auto sid = found->at("session_id").get<std::string>();
        Paths p = require_board_workspace(base_paths, *found);
        p.init();

        auto lock = lock_file(p.swarm_lock(sid), LOCK_EX | LOCK_NB);
        if (!lock)
            throw Error("swarm board already taken over and running: " +
                        found->value("controller", sid));
        auto meta = load_json(p.swarm_meta(sid));
        if (meta.empty()) throw Error("swarm board disappeared: " + sid);
        const auto state = meta.value("board_state", "");
        std::string issued_token;
        std::string next_controller = opt.controller;
        std::string next_lease_hash;
        if (state == "open") {
            if (!opt.token.empty()) throw Error("--token requires an existing board takeover");
            issued_token = generate_lease_token();
            next_lease_hash = sha256(issued_token);
        } else if (state == "running") {
            if (meta.value("controller", "") != opt.controller || opt.token.empty() ||
                !constant_time_eq(sha256(opt.token), meta.value("lease_token_hash", "")))
                throw Error("swarm board already taken over by " +
                            meta.value("controller", "another controller"));
            next_lease_hash = meta.value("lease_token_hash", "");
        } else {
            throw Error("swarm board is " + state + "; resume with kilncode resume " + sid);
        }

        const std::string saved_mode = meta.value("permission_mode", "full");
        if (saved_mode != "full" && saved_mode != "auto")
            throw Error("invalid saved permission_mode");
        if (!opt.permission.empty() && opt.permission != "full" && opt.permission != "auto")
            throw Error("permission mode must be full or auto");
        const std::string effective_cli_mode =
            !opt.permission.empty() ? opt.permission : (saved_mode == "auto" ? "auto" : std::string{});
        Settings cfg(p, effective_cli_mode);
        if (!opt.permission.empty())
            cfg.set_permission(opt.permission);
        else if (saved_mode == "auto")
            cfg.set_permission("auto");
        if (!cfg.configured()) {
            const auto* key = std::getenv("KILNCODE_API_KEY");
            std::string detail = key && !*key ? "missing KILNCODE_API_KEY · " : "";
            throw Error(detail + "尚未配置提供商，请先配置执行模型。");
        }
        restore_saved_executor(cfg, meta, opt.executor, opt.executor_effort);
        int effective_slots =
            opt.slots ? opt.slots : meta.value("max_concurrent_units", cfg.slots);
        if (effective_slots < 1 || effective_slots > 32)
            throw Error("expected integer 1..32 for max_concurrent_units");
        cfg.slots = effective_slots;

        const int approval_timeout =
            opt.approval_timeout > 0
                ? opt.approval_timeout
                : meta.value("approval_timeout_sec", kDefaultApprovalTimeoutSec);

        // A producer may withhold EOF indefinitely. Let stop and takeover proceed meanwhile.
        if (!opt.units_file.empty()) lock = Fd();
        auto units = parse_units_input(opt, cfg);
        if (!lock) {
            lock = lock_file(p.swarm_lock(sid), LOCK_EX | LOCK_NB);
            // Compare the original session, lease and revision, even if stop + resume
            // returned the same board to the same visible state.
            if (!lock || load_json(p.swarm_meta(sid)) != meta)
                throw Error("swarm board changed while reading units: " + sid);
        }
        std::string next_task = meta.value("task", "");
        std::string next_label = meta.value("label", "");
        if (!trim(opt.task).empty()) {
            next_task = clip(cfg.clean(trim(opt.task)), 800);
            if (next_label.empty()) next_label = short_label(next_task);
        } else if (next_task.empty()) {
            next_task = clip(cfg.clean(trim(units.front().at("task").get<std::string>())), 800);
            if (next_label.empty()) next_label = short_label(next_task);
        }

        for (const auto& [var, val] : cfg.secrets) {
            (void)val;
            unsetenv(var.c_str());
        }
        fs::current_path(p.root);

        SwarmBoardRunner runner(std::move(cfg), std::move(meta), std::move(lock), approval_timeout);
        auto result = runner.execute_wave(units, opt.keep_open, std::move(next_controller),
                                          std::move(next_lease_hash), std::move(next_task),
                                          std::move(next_label));
        auto wave_report = Json::parse(result.content, nullptr, false);
        auto pub = sanitize_swarm_public(runner.meta(), &runner.settings(), 20, false);
        if (opt.keep_open && !issued_token.empty() && runner.meta().value("board_state", "") == "running")
            pub["lease_token"] = issued_token;
        if (wave_report.is_object()) {
            // Return notes only to this dispatch. Never copy them into board metadata.
            pub["wave_result"] = {{"wave", wave_report.value("wave", "")},
                                  {"ok", result.status == "ok"},
                                  {"reports", wave_report.value("reports", Json::array())},
                                  {"messages", wave_report.value("messages", Json::array())},
                                  {"messages_omitted", wave_report.value("messages_omitted", 0)}};
            runner.settings().scrub(pub["wave_result"]["messages"]);
        }
        const bool claimed = pub.at("state") == "running";
        const bool aborted = runner.closed_by_stop() || interrupted || terminating;
        const bool ok = result.status == "ok";
        pub["next_action"] = claimed ? "dispatch_or_complete" : "resume";
        if (opt.json) {
            std::cout << dump(pub, 2) << "\n";
        } else {
            print_board_line(pub);
            if (pub.contains("wave_result")) {
                const auto& wave = pub.at("wave_result");
                for (const auto& note : wave.at("messages"))
                    std::cout << "  " << printable(note.value("from", "")) << " → leader  "
                              << one_line(note.value("content", ""), output_limit) << "\n";
                if (auto omitted = wave.value("messages_omitted", 0))
                    std::cout << "  messages_omitted: " << omitted << "\n";
            }
            if (pub.contains("lease_token"))
                std::cout << "  lease_token: " << pub.at("lease_token").get<std::string>() << "\n";
            if (!ok && !aborted) std::cerr << "本波有成员失败，请用 kilncode board read "
                                          << runner.session_id() << " 核对结果和改动。\n";
            if (claimed)
                print_lease_hint();
            else
                std::cout << "  继续任务用 kilncode board resume " << runner.session_id() << "\n";
        }
        if (aborted) return 130;
        return ok ? 0 : 4;
    }

    if (sub == "approve") {
        const auto& target = opt.args[0];
        const auto& approval_id = opt.args[1];
        if (!opt.show) {
            const auto& decision = opt.args[2];
            if (decision != "allow_once" && decision != "allow_and_whitelist" &&
                decision != "reject")
                throw Error("decision must be allow_once, allow_and_whitelist, or reject");
        }
        auto found = find_swarm_board(base_paths, target, true);
        if (!found) throw Error("unknown swarm board: " + target);
        if (!found->value("online", false))
            throw Error("swarm board is not running: " + found->at("session_id").get<std::string>());
        const auto sid = found->at("session_id").get<std::string>();
        const auto sock = fs::path(found->at("socket").get<std::string>());
        if (opt.show) {
            auto res = rpc(sock,
                           {{"op", "approval_detail"},
                            {"target_session_id", sid},
                            {"approval_id", approval_id}},
                           3000);
            if (opt.json) {
                std::cout << dump(res, 2) << "\n";
            } else {
                std::cout << "approval_id: " << printable(res.value("approval_id", approval_id))
                          << "\nactor: " << printable(res.value("actor", ""))
                          << "\ntool: " << printable(res.value("tool_name", "")) << "\n";
                if (!res.value("target_path", "").empty())
                    std::cout << "target_path: " << printable(res.value("target_path", "")) << "\n";
                if (!res.value("fingerprint", "").empty())
                    std::cout << "fingerprint: " << printable(res.value("fingerprint", "")) << "\n";
                std::cout << "allow_whitelist: "
                          << (res.value("allow_whitelist", false) ? "true" : "false")
                          << "  truncated: "
                          << (res.value("arguments_truncated", false) ? "true" : "false")
                          << "  redacted: "
                          << (res.value("arguments_redacted", false) ? "true" : "false") << "\n";
                if (!res.value("audit_reason", "").empty())
                    std::cout << "audit_reason: " << printable(res.value("audit_reason", "")) << "\n";
                std::cout << "arguments: "
                          << printable(dump(res.value("arguments", Json::object()), 2)) << "\n";
                if (!res.value("executable_preview", "").empty())
                    std::cout << "executable_preview:\n"
                              << printable(res.value("executable_preview", "")) << "\n";
            }
            return 0;
        }
        const auto& decision = opt.args[2];
        auto res = rpc(sock,
                       {{"op", "resolve_approval"},
                        {"target_session_id", sid},
                        {"approval_id", approval_id},
                        {"decision", decision},
                        {"note", opt.note}},
                       3000);
        if (opt.json)
            std::cout << dump(res, 2) << "\n";
        else
            std::cout << "resolved " << approval_id << " (" << decision << ")\n";
        return 0;
    }

    if (sub == "close" || sub == "stop") {
        if (opt.all) {
            auto rows = discover_swarms(base_paths, true, true);
            std::vector<Json> active;
            for (const auto& row : rows) {
                const auto state = row.value("board_state", "");
                if (state == "open" || state == "running") active.push_back(row);
            }
            for (const auto& row : active) signal_shutdown_if_online(base_paths, row);
            Json closed = Json::array(), failed = Json::array(), retry = Json::array();
            for (const auto& row : active) {
                try {
                    closed.push_back(stop_and_close_one(base_paths, row));
                } catch (const std::exception& error) {
                    const auto sid = row.at("session_id").get<std::string>();
                    auto scrubber = make_scrubber(base_paths, {});
                    auto reason = scrubber ? one_line(scrubber->clean(error.what()), 400)
                                           : "cannot stop swarm board";
                    failed.push_back({{"session_id", sid}, {"error", reason}});
                    retry.push_back(sid);
                    if (!opt.json)
                        std::cerr << "failed to stop " << printable(sid) << ": " << printable(reason)
                                  << "\nretry: kilncode board stop " << printable(sid) << "\n";
                }
            }
            if (opt.json) {
                std::cout << dump({{"stopped", closed}, {"count", closed.size()},
                                   {"failed", failed}, {"retry", retry}}, 2) << "\n";
            } else {
                std::cout << "stopped and closed " << closed.size() << " active swarm board(s)\n";
                for (const auto& b : closed) print_board_line(b);
            }
            return failed.empty() ? 0 : 1;
        }
        auto found = find_swarm_board(base_paths, opt.args.front(), true);
        if (!found) throw Error("unknown swarm board: " + opt.args.front());
        auto closed = stop_and_close_one(base_paths, *found);
        if (opt.json)
            std::cout << dump(closed, 2) << "\n";
        else
            print_board_line(closed);
        return 0;
    }

    if (sub == "resume") {
        if (opt.args.size() == 1)
            return resume_swarm_board(base_paths, opt.args.front(), opt.task, opt.permission,
                                      opt.executor, opt.executor_effort, opt.slots, opt.json);

        std::vector<PreparedResume> plans;
        std::set<std::string> seen;
        Json resumed = Json::array(), failed = Json::array(), retry = Json::array();
        auto failure = [&](const std::string& id, const std::exception& error) {
            auto scrubber = make_scrubber(base_paths, {});
            auto reason = scrubber ? one_line(scrubber->clean(error.what()), 400)
                                   : "cannot resume swarm board";
            failed.push_back({{"id", id}, {"error", reason}});
            if (!opt.json)
                std::cerr << "failed to resume " << printable(id) << ": " << printable(reason) << "\n";
        };
        for (const auto& id : opt.args) {
            try {
                plans.push_back(prepare_resume(base_paths, id, opt.permission, opt.executor,
                                               opt.executor_effort, opt.slots, seen));
            } catch (const std::exception& e) {
                failure(id, e);
            }
        }
        if (!failed.empty()) {
            for (const auto& plan : plans) retry.push_back(plan.sid);
        } else {
            for (auto& plan : plans) {
                try {
                    resumed.push_back(apply_resume(plan, opt.task));
                } catch (const std::exception& e) {
                    failure(plan.sid, e);
                    retry.push_back(plan.sid);
                }
            }
        }
        if (opt.json) {
            std::cout << dump({{"boards", resumed}, {"failed", failed}, {"retry", retry}}, 2) << "\n";
        } else {
            for (const auto& b : resumed) print_board_line(b);
            if (!retry.empty()) {
                std::cerr << "retry: kilncode board resume";
                for (const auto& id : retry) std::cerr << " " << id.get<std::string>();
                std::cerr << "\n";
            }
        }
        return failed.empty() ? 0 : 1;
    }

    throw Error("unknown board subcommand: " + sub +
                "; use open, takeover, dispatch, complete, list, read, approve, close, stop, or resume");
}

} // namespace kilncode
