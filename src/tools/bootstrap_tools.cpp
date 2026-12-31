#include "tools/dispatcher.hpp"
#include "core/schema.hpp"
#include "event/log.hpp"
#include "harness/harness.hpp"
#include "ipc/uds.hpp"
#include "plugin/registry.hpp"
#include "swarm/swarm_board.hpp"
#include "swarm/wave_scheduler.hpp"
#include <algorithm>
#include <iostream>
#include <set>

namespace kilncode {
namespace {
Json str(std::string desc = {}) {
    if (desc.empty()) return {{"type", "string"}};
    return {{"type", "string"}, {"description", std::move(desc)}};
}
Json integer(int max) {
    return {{"type", "integer"}, {"minimum", 1}, {"maximum", max}};
}
Json object(Json properties, std::vector<std::string> required = {}) {
    return {{"type", "object"},
            {"properties", std::move(properties)},
            {"required", required},
            {"additionalProperties", false}};
}
SandboxMode resolve_sandbox_mode(const Settings& cfg) {
    const auto override = env("KILNCODE_SANDBOX");
    if (override == "workspace" || override == "on" || override == "1" || override == "strict")
        return SandboxMode::WorkspaceWrite;
    if (override == "off" || override == "0" || override == "full")
        return SandboxMode::DangerFullAccess;
    return cfg.permission == PermissionMode::Full ? SandboxMode::DangerFullAccess
                                                  : SandboxMode::WorkspaceWrite;
}
Result run_shell(ToolHost& host, Harness& files, const Json& a, bool direct_exec) {
    const auto& cfg = host.settings();
    const auto inferred = lease_for(a.at("command").get<std::string>());
    auto lease_name = a.value("lease", inferred);
    if (inferred != "build-test" && lease_name == "build-test") lease_name = inferred;
    auto lease = acquire_lease(cfg.paths, lease_name, [&] { host.check(); });
    const size_t max_secret = cfg.secret_values.empty() ? 0 : cfg.secret_values.front().size();
    std::function<void(std::string_view)> on_output;
    if (!host.unit().active())
        on_output = [&host](std::string_view chunk) { host.shell_output(chunk); };
    SandboxSpec sandbox;
    sandbox.mode = resolve_sandbox_mode(cfg);
    sandbox.workspace_root = cfg.paths.root;
    sandbox.allow_git_write = (inferred == "git-write");
    return files.track("shell", [&] {
        return execute_shell(
            a, [&] { host.check(); }, host.unit().channel,
            [&](std::string s) { return host.settings().clean(std::move(s)); }, max_secret,
            direct_exec, on_output, sandbox);
    });
}
Result run_plugin(ToolHost& host, Harness& files, Registry& plugins, const std::string& name,
                  const Json& a, const std::optional<std::string>& expected_fp) {
    const auto* plugin = plugins.find(name);
    if (!plugin) throw Error("unknown tool: " + name);
    const bool is_global = plugins.global(name);
    const auto h = plugin->value("harness", Json::object());
    const bool mutates = !is_global || h.value("mutates_files", true);
    if (host.unit().active() && host.unit().restricted && (!is_global || mutates))
        return {"workspace or mutating plugin tool not available to restricted executor: " + name,
                "denied"};
    auto lease =
        acquire_lease(host.settings().paths, h.value("lease", ""), [&] { host.check(); });
    auto run = [&] { return plugins.invoke(name, a, [&] { host.check(); }, expected_fp); };
    return mutates ? files.track(name, run) : run();
}

Json board_for_tool(const Json& raw, const Settings& cfg, size_t limit, size_t budget) {
    auto board = sanitize_swarm_public(raw, &cfg, limit, /*include_pending_ids=*/false);
    auto& reports = board.at("reports");
    const auto total =
        board.value("completed_workers", size_t{}) + board.value("failed_workers", size_t{});
    board["reports_omitted"] = total - reports.size();
    board["changes_omitted"] = board.at("changes_count").get<size_t>() - board.at("changes").size();
    if (dump(board).size() <= budget) return board;

    // Drop duplicate path lists before sacrificing any report summaries.
    board["changes_omitted"] = board.at("changes_count");
    board["changes"].clear();
    if (dump(board).size() <= budget) return board;
    for (auto& report : reports) {
        auto& paths = report.at("changes");
        report["changes_omitted"] = report.value("changes_omitted", size_t{}) + paths.size();
        paths.clear();
    }
    if (dump(board).size() <= budget) return board;

    // Reserve the board's identity, state and counts, then fill with the newest reports.
    auto recent = std::move(reports);
    reports = Json::array();
    board["reports_omitted"] = total;
    const auto latest = recent.empty() ? 0 : dump(recent.back()).size() + 1;
    if (dump(board).size() + latest > budget) {
        board["compact"] = true;
        board["active_units_omitted"] = board.at("active_units").size();
        board["active_units"].clear();
        for (auto field :
             {"executor", "executor_model", "root", "goal", "label", "progress_summary"})
            board.erase(field);
    }
    size_t used = dump(board).size();
    for (auto it = recent.rbegin(); it != recent.rend(); ++it) {
        used += dump(*it).size() + 1;
        if (used > budget) break;
        reports.push_back(std::move(*it));
    }
    std::reverse(reports.begin(), reports.end());
    board["reports_omitted"] = total - reports.size();
    return board;
}
} // namespace

ToolDispatcher::ToolDispatcher(ToolHost& host, Harness& files, Registry& plugins,
                               WaveScheduler& scheduler)
    : host_(host), files_(files), plugins_(plugins), scheduler_(scheduler),
      pty_(std::make_unique<PtyExecManager>(host_.settings().paths)),
      env_(capture_workspace_env(host_.settings().paths.root, host_.settings().mode())) {}

ToolDispatcher::~ToolDispatcher() {
    terminate_pty_sessions(/*graceful=*/false);
}

void ToolDispatcher::terminate_pty_sessions(bool graceful) {
    if (pty_) pty_->terminate_all(graceful);
    authorized_pty_sessions_.clear();
}

void ToolDispatcher::validate(const Json& schema, const Json& data, const std::string& at,
                              bool enforce_max_items) {
    validate_json_schema(schema, data, at, enforce_max_items);
}

Json ToolDispatcher::schemas() const {
    auto& unit = host_.unit();
    auto& cfg = host_.settings();
    auto& plugins = plugins_;
    auto defs = Json::array();
    auto add = [&](const std::string& name, const std::string& description, Json params) {
        if (!unit.permits(name)) return;
        if (host_.options().swarm && (name == "read_file" || name == "shell"))
            params["properties"]["verify_wave"] =
                str("Wave ID (e.g. wave-01) whose failed or missing results this check verifies");
        defs.push_back(
            {{"name", name}, {"description", description}, {"parameters", std::move(params)}});
    };
    auto path = str("Relative path");
    add("read_file",
        "List dir (path=\".\") or read numbered lines (default offset=1, limit=200; supports "
        ".kilncode/skills/*.md). Read before editing.",
        object({{"path", path}, {"offset", integer(1048576)}, {"limit", integer(2000)}}, {"path"}));
    add("edit_file",
        "Edit/create/delete a file: unique old_str replaces, omit old_str to create, replace_all "
        "replaces read file, delete removes read file.",
        object({{"path", path},
                {"old_str", str()},
                {"new_str", str()},
                {"replace_all", {{"type", "boolean"}}},
                {"delete", {{"type", "boolean"}}}},
               {"path"}));
    if (!unit.active() || !unit.restricted) {
        add("search_files",
            "Read-only search by regex/text pattern and/or path glob (omit pattern to list files).",
            object({{"pattern", str()},
                    {"glob", str()},
                    {"path", str()},
                    {"case_insensitive", {{"type", "boolean"}}},
                    {"max_results", integer(500)}}));
        add("apply_patch",
            "Atomic multi-hunk/multi-file Codex patch (*** Begin Patch ... *** End Patch). Read "
            "existing files first.",
            object({{"patch", str()}}, {"patch"}));
        add("exec_command",
            "Run command in a persistent PTY/pipe session; returns output or session_id for "
            "write_stdin.",
            object({{"cmd", str()},
                    {"workdir", str()},
                    {"tty", {{"type", "boolean"}}},
                    {"yield_time_ms", {{"type", "integer"}, {"minimum", 0}, {"maximum", 300000}}},
                    {"max_output_tokens", integer(100000)}},
                   {"cmd"}));
        add("write_stdin",
            "Write chars to a running exec_command session or poll output (empty polls; \\u0003=Ctrl-C).",
            object({{"session_id", integer(1000000)},
                    {"chars", str()},
                    {"yield_time_ms", {{"type", "integer"}, {"minimum", 0}, {"maximum", 300000}}},
                    {"max_output_tokens", integer(100000)}},
                   {"session_id"}));
    }
    add("shell",
        "Run one-shot /bin/sh command in cwd for builds, tests, git. Prefer read_file/search_files "
        "for search.",
        object({{"command", str()},
                {"timeout_sec", integer(3600)},
                {"lease",
                 {{"type", "string"}, {"enum", {"git-write", "pkg-install", "build-test"}}}}},
               {"command"}));
    if (unit.active()) {
        add("unit_send",
            "Send a note to another named unit in this wave. Notes to leader go to the commander "
            "or board dispatch caller in the size-limited wave result. Excess notes may be omitted. "
            "Include blockers in your final report.",
            object({{"to", str("Unit name or leader")}, {"content", str("Note")}},
                   {"to", "content"}));
        add("unit_receive",
            "Read up to 8 complete notes from this wave. Call again to drain any remaining notes.",
            object({{"wait_seconds", integer(30)}}));
    } else {
        add("corps_list",
            "List local commanders (all=true across projects; offset=next_offset).",
            object({{"all", {{"type", "boolean"}}}, {"offset", integer(1000000)}}));
        add("corps_inspect", "Read commander status, units and recent turns without waking it.",
            object({{"corps_id", str()}, {"limit", integer(20)}}, {"corps_id"}));
        add("corps_send",
            "Send a note or instruction to a commander (instructions return replies).",
            object({{"to", str()},
                    {"content", str()},
                    {"priority", {{"type", "string"}, {"enum", {"normal", "urgent"}}}},
                    {"kind", {{"type", "string"}, {"enum", {"note", "instruction"}}}},
                    {"wait_seconds", integer(60)}},
                   {"to", "content"}));
        add("blackboard_post",
            "Post a team-wide decision, blocker, bug, or territory update.",
            object({{"content", str()}, {"kind", str()}}, {"content"}));
        add("board_read",
            "Read redacted swarm boards without waking a commander (target for one, or "
            "all/offset/limit).",
            object({{"all", {{"type", "boolean"}}},
                    {"target", str()},
                    {"limit", integer(20)},
                    {"offset", integer(1000000)}}));
        auto task = object({{"name", str()},
                            {"task", str("Assignment")},
                            {"context", str()},
                            {"files",
                             {{"type", "array"},
                              {"items", path},
                              {"description", "Write paths ([]=RO)"}}},
                            {"required_tools",
                             {{"type", "array"},
                              {"items", {{"type", "string"}, {"enum", {"read_file", "edit_file", "shell"}}}}}},
                            {"preset", str()},
                            {"max_turns", integer(cfg.unit_turns)},
                            {"timeout_sec", integer(cfg.timeout)}},
                           {"task"});
        auto params = task;
        params["required"] = Json::array();
        params["properties"]["units"] = {
            {"type", "array"}, {"items", task}, {"maxItems", cfg.slots}, {"minItems", 1}};
        add("spawn_unit",
            "Spawn a parallel worker wave and wait for results (prefer units array with disjoint "
            "files).",
            params);
    }
    for (auto& spec : plugins.schemas()) {
        auto name = spec.at("name").get<std::string>();
        if (unit.active() && unit.restricted) {
            const auto h = plugins.find(name)->value("harness", Json::object());
            if (!plugins.global(name) || !unit.allowed || !unit.allowed->contains(name) ||
                h.value("mutates_files", true))
                continue;
        }
        add(name, spec.at("description"), spec.at("parameters"));
    }
    return defs;
}

std::string ToolDispatcher::instructions() const {
    return prompt_layers().flat();
}

PromptLayers ToolDispatcher::prompt_layers(WaveOutcome wave) const {
    auto env = env_;
    env.permission_mode = host_.settings().mode();
    std::vector<std::string> presets;
    if (!host_.unit().active()) {
        for (const auto& item : plugins_.list()) {
            if (item.value("kind", "") == "preset") {
                if (auto name = item.value("name", ""); !name.empty())
                    presets.push_back(std::move(name));
            }
        }
    }
    const WaveOutcome outcome = (wave == WaveOutcome::None) ? host_.outcome() : wave;
    PromptContext ctx{
        std::move(env),
        host_.unit(),
        host_.actor(),
        host_.options().id,
        host_.options().swarm,
        outcome,
        std::move(presets),
        plugins_.skills(),
        files_.instructions(),
    };
    return build_prompt_layers(ctx);
}

std::string ToolDispatcher::hooks(const std::string& point, Json data) {
    std::string note;
    data["actor"] = host_.actor();
    data["hook_point"] = point;
    host_.settings().scrub(data);
    for (auto& name : plugins_.hooks(point)) {
        const auto& m = *plugins_.find(name, "hook");
        auto h = m.value("harness", Json::object());
        const bool is_global = plugins_.global(name);
        if (host_.unit().active() && host_.unit().restricted && !is_global)
            continue;
        const bool mutates = !is_global || h.value("mutates_files", false);
        if (host_.unit().active() && host_.unit().restricted && mutates)
            continue;
        std::optional<std::string> expected_fp;
        if (host_.settings().permission == PermissionMode::Auto && !is_global) {
            auto gate = host_.authorize(name, data);
            if (!gate.at("allowed").get<bool>())
                throw Error("Permission rejected for workspace hook " + name + ": " +
                            gate.value("reason", ""));
            if (gate.contains("fingerprint") && gate.at("fingerprint").is_string())
                expected_fp = gate.at("fingerprint").get<std::string>();
        }
        auto run = [&] {
            return plugins_.invoke(name, data, [this] { host_.check(); }, expected_fp);
        };
        auto lease = acquire_lease(host_.settings().paths, h.value("lease", ""), [this] { host_.check(); });
        auto result = mutates ? files_.track(name, run) : run();
        if (result.status != "ok")
            throw Error("hook failed: " + clip(host_.settings().clean(result.content), 500));
        auto response = Json::parse(result.content);
        auto action = response.at("action").get<std::string>();
        auto message = host_.settings().clean(response.value("message", ""));
        if (action == "block") throw Error("blocked by hook " + name + ": " + message);
        if (action == "inject")
            note += "\n" + clip(message, 3072);
        else if (action != "continue")
            throw Error("unknown hook action: " + action);
    }
    return note;
}

Result ToolDispatcher::invoke(const std::string& name, const Json& a) {
    auto& cfg = host_.settings();
    auto& unit = host_.unit();
    auto& files = files_;
    auto& plugins = plugins_;
    if (name == "read_file") return files.read(a);
    if (name == "search_files") {
        SearchRequest req;
        req.pattern = a.value("pattern", std::string{});
        req.glob = a.value("glob", std::string{});
        req.path = a.value("path", std::string("."));
        if (req.path.empty()) req.path = ".";
        req.case_insensitive = a.value("case_insensitive", false);
        req.max_results = a.value("max_results", 100);
        return {files.search_files(req)};
    }
    if (name == "edit_file") {
        auto path = files.checked(a.at("path"));
        if (unit.active() && unit.restricted &&
            std::find(unit.files.begin(), unit.files.end(), path) == unit.files.end())
            return {"outside the executor's assigned files: " + path, "denied"};
        auto warning = files.territory(path);
        if (!warning.empty() && !unit.active()) std::cerr << "  " << printable(warning);
        auto result = files.edit(a);
        result.content = warning + result.content;
        return result;
    }
    if (name == "shell") return run_shell(host_, files_, a, false);
    if (name == "unit_send") {
        auto to = a.at("to").get<std::string>();
        if (to == unit.name || !unit.peers.contains(to)) throw Error("unknown wave recipient");
        if (dump(a.at("content")).size() > output_limit - 512)
            throw Error("wave note too large; split into shorter notes");
        enqueue(unit.dir, to,
                {{"from", unit.name}, {"content", a.at("content")}, {"kind", "note"}});
        return {"queued"};
    }
    if (name == "unit_receive") {
        auto until = Clock::now() + std::chrono::seconds(a.value("wait_seconds", 0));
        for (;;) {
            Json messages = Json::array();
            size_t bytes = 2;
            while (messages.size() < 8) {
                auto next = unit_mail_;
                auto page = lines(unit.dir / (unit.name + ".inbox.jsonl"), next, 1);
                if (page.empty()) break;
                bytes += dump(page[0]).size() + 1;
                if (bytes > output_limit) break;
                messages.push_back(std::move(page[0]));
                unit_mail_ = next;
            }
            if (!messages.empty() || Clock::now() >= until) return {dump(messages)};
            nap(60, [this] { host_.check(); });
        }
    }
    if (unit.active() && reserved_tool(name))
        return {"executor cannot delegate or contact other commanders", "denied"};
    if (name == "corps_list") {
        auto rows = discover(cfg.paths, a.value("all", false), /*reap=*/false);
        Json page = Json::array();
        size_t used = 2;
        for (size_t i = a.value("offset", 1) - 1; i < rows.size(); ++i) {
            auto& row = rows[i];
            Json item = {{"corps_id", row.at("corps_id")},
                         {"label", row.at("label")},
                         {"root", one_line(row.at("root").get<std::string>(), 512)},
                         {"status", row.at("status")},
                         {"online", row.at("online")},
                         {"permission_mode", row.at("permission_mode")},
                         {"task", one_line(row.value("task", ""), 320)},
                         {"summary", one_line(row.value("summary", ""), 320)},
                         {"active_unit_count", row.at("active_units").size()},
                         {"changed_files", row.at("changes").size()}};
            used += dump(item).size() + 1;
            if (used > output_limit - 128) {
                if (!page.empty()) page.back()["next_offset"] = i + 1;
                break;
            }
            page.push_back(std::move(item));
        }
        return {dump(page)};
    }
    if (name == "corps_inspect") {
        auto target = find_corps(cfg.paths, a.at("corps_id"), false, /*reap=*/false);
        auto file = fs::path(target.at("socket").get<std::string>()).parent_path().parent_path() /
                    "sessions" / (a.value("corps_id", "") + ".jsonl");
        for (auto field : {"socket", "pending_approvals", "reply_pending", "candidates"})
            target.erase(field);
        target["turns"] = tail_turns(lines(file, LineLock::Session), a.value("limit", 5));
        for (auto field :
             {"last_units", "turns", "changes", "active_units", "territory", "routing"}) {
            if (dump(target).size() <= output_limit) break;
            target["omitted"].push_back(field);
            target.erase(field);
        }
        if (dump(target).size() > output_limit)
            throw Error("snapshot too large; inspect with kilncode status");
        return {dump(target)};
    }
    if (name == "corps_send") return host_.send_tool(a);
    if (name == "blackboard_post") {
        host_.post_board(a.at("content"), a.value("kind", "notice"));
        return {"posted"};
    }
    if (name == "board_read") {
        const auto limit = a.value("limit", size_t{10});
        if (a.contains("target")) {
            if (a.contains("offset")) throw Error("offset applies only to board lists");
            const auto target = a.at("target").get<std::string>();
            if (target.empty()) throw Error("target must not be empty");
            auto found = find_swarm_board(cfg.paths, target, /*reap=*/false);
            if (!found) throw Error("unknown swarm board: " + target);
            try {
                return {dump(board_for_tool(*found, cfg, limit, output_limit))};
            } catch (const Json::exception&) {
                throw Error("damaged swarm board metadata: " + target);
            }
        }
        size_t omitted = 0;
        auto raw_rows = discover_swarms(cfg.paths, a.value("all", false), /*reap=*/false, &omitted);
        std::vector<Json> rows;
        rows.reserve(raw_rows.size());
        for (auto& row : raw_rows) {
            try {
                (void)sanitize_swarm_public(row, nullptr, limit, /*include_pending_ids=*/false);
                rows.push_back(std::move(row));
            } catch (const Json::exception&) {
                ++omitted;
            }
        }
        auto active = [](const Json& row) {
            const auto state = row.contains("board_state") && row.at("board_state").is_string()
                                   ? row.at("board_state").get<std::string>()
                                   : std::string("open");
            return state == "open" || state == "running";
        };
        auto updated_of = [](const Json& row) {
            return row.contains("updated_ms") && row.at("updated_ms").is_number_integer()
                       ? row.at("updated_ms").get<int64_t>()
                       : int64_t{};
        };
        std::sort(rows.begin(), rows.end(), [&](const Json& x, const Json& y) {
            if (active(x) != active(y)) return active(x);
            auto tx = updated_of(x), ty = updated_of(y);
            if (tx != ty) return tx > ty;
            return x.at("session_id") < y.at("session_id");
        });

        const auto offset = a.value("offset", size_t{1});
        Json page = {{"boards", Json::array()}, {"total", rows.size()}, {"offset", offset},
                     {"next_offset", rows.size()}, {"boards_omitted", rows.size()}};
        if (omitted) page["invalid_boards_omitted"] = omitted;
        // Reserve the full envelope, including the longest possible cursor and remaining count.
        const auto budget = output_limit - dump(page).size();
        size_t used = 0;
        size_t index = std::min(offset - 1, rows.size());
        for (; index < rows.size(); ++index) {
            Json board;
            try {
                board = board_for_tool(rows[index], cfg, limit, budget);
            } catch (const Json::exception&) {
                ++omitted;
                continue;
            }
            used += dump(board).size() + (page["boards"].empty() ? 0 : 1);
            if (used > budget) break;
            page["boards"].push_back(std::move(board));
        }
        page["boards_omitted"] = rows.size() - index;
        if (omitted) page["invalid_boards_omitted"] = omitted;
        if (index < rows.size())
            page["next_offset"] = index + 1;
        else
            page.erase("next_offset");
        return {dump(page)};
    }
    return run_plugin(host_, files, plugins, name, a, std::nullopt);
}

Result ToolDispatcher::dispatch(const Json& call, const Json& table,
                                std::vector<std::string> spawn_ids) {
    auto name = call.value("name", "");
    const auto before = host_.log().seq();
    auto collect_changed = [&] {
        Json changed = Json::array();
        for (auto i = before; i < host_.log().seq(); ++i) {
            const auto& event = host_.log().event(i);
            if (event.at("type") == "file_mutation")
                changed.push_back(event.at("payload").at("path"));
        }
        return changed;
    };
    std::optional<PatchPreview> patch_preview;
    try {
        auto entry = std::find_if(table.begin(), table.end(),
                                  [&](const auto& spec) { return spec.at("name") == name; });
        if (entry == table.end()) return {"tool not available to this actor: " + name, "denied"};
        Json data = {{"tool_name", name}, {"arguments", call.at("arguments")}};
        auto& args = data.at("arguments");
        if (name == "spawn_unit") {
            // Keep the original response in history. Only the assignments go to
            // validation, hooks and approval, even if the model included route hints.
            auto drop_route = [](Json& task) {
                if (!task.is_object()) return;
                task.erase("profile");
                task.erase("reasoning_level");
            };
            drop_route(args);
            if (args.contains("units") && args.at("units").is_array())
                for (auto& task : args.at("units")) drop_route(task);
        }
        validate(entry->at("parameters"), args, "arguments", name != "spawn_unit");
        auto note = hooks("pre_tool", data);
        if (name == "apply_patch") {
            // Parse and validate target paths before authorization or any file lease.
            patch_preview = files_.preview_patch(args.at("patch").get<std::string>());
            const auto& unit = host_.unit();
            if (unit.active() && unit.restricted) {
                for (const auto& p : patch_preview->target_paths) {
                    if (std::find(unit.files.begin(), unit.files.end(), p) == unit.files.end()) {
                        Result denied{"outside the executor's assigned files: " + p, "denied"};
                        auto changed = collect_changed();
                        if (!changed.empty()) {
                            denied.changed = true;
                            denied.details["changes"] = std::move(changed);
                        }
                        return denied;
                    }
                }
            }
        }
        Json auth_args = args;
        std::map<std::string, std::string> preset_fingerprints;
        if (name == "spawn_unit") {
            Json resolved = Json::object();
            auto collect_preset = [&](const Json& task) {
                if (!task.is_object() || !task.contains("preset") || !task.at("preset").is_string())
                    return;
                auto pname = task.at("preset").get<std::string>();
                if (resolved.contains(pname)) return;
                if (auto* preset = plugins_.find(pname, "preset")) {
                    const bool is_local = !plugins_.global(pname);
                    auto fp = plugins_.fingerprint(pname);
                    preset_fingerprints[pname] = fp;
                    resolved[pname] = {{"local", is_local},
                                       {"source", is_local ? "workspace" : "global"},
                                       {"fingerprint", std::move(fp)},
                                       {"manifest", *preset}};
                }
            };
            if (args.contains("units") && args.at("units").is_array()) {
                for (const auto& task : args.at("units"))
                    collect_preset(task);
            } else {
                collect_preset(args);
            }
            if (!resolved.empty()) auth_args["resolved_presets"] = std::move(resolved);
        } else if (name == "write_stdin") {
            const int sid = args.at("session_id").get<int>();
            if (auto it = authorized_pty_sessions_.find(sid);
                it != authorized_pty_sessions_.end()) {
                auth_args["_session_authorized"] = true;
                auth_args["_session_cmd"] = it->second;
            }
        }
        auto gate = host_.authorize(name, auth_args);
        if (!gate.at("allowed").get<bool>()) {
            Result denied{"Permission rejected: " + gate.value("reason", "") + " " +
                              gate.value("note", ""),
                          "denied"};
            auto changed = collect_changed();
            if (!changed.empty()) {
                denied.changed = true;
                denied.details["changes"] = std::move(changed);
            }
            return denied;
        }
        for (const auto& [pname, expected_fp] : preset_fingerprints) {
            if (plugins_.fingerprint(pname) != expected_fp) {
                Result denied{"Permission rejected: preset " + pname +
                                  " changed while awaiting authorization",
                              "denied"};
                auto changed = collect_changed();
                if (!changed.empty()) {
                    denied.changed = true;
                    denied.details["changes"] = std::move(changed);
                }
                return denied;
            }
        }
        host_.check();
        if (name == "spawn_unit" && spawn_ids.empty()) spawn_ids.push_back(call.at("id"));
        std::optional<std::string> expected_fp;
        if (gate.contains("fingerprint") && gate.at("fingerprint").is_string())
            expected_fp = gate.at("fingerprint").get<std::string>();
        const bool direct_exec = gate.value("direct_exec", false);
        auto run_exec_command = [&]() -> Result {
            const auto& cfg = host_.settings();
            const auto cmd = args.at("cmd").get<std::string>();
            const auto inferred = lease_for(cmd);
            auto lease = acquire_lease(cfg.paths, inferred, [this] { host_.check(); });
            ExecCommandRequest req;
            req.cmd = cmd;
            req.workdir = args.value("workdir", std::string{});
            req.tty = args.value("tty", true);
            req.yield_time_ms = args.value("yield_time_ms", 10000);
            req.max_output_tokens = args.value("max_output_tokens", 10000);
            req.allow_git_write = (inferred == "git-write");
            req.sandbox_mode = resolve_sandbox_mode(cfg);
            req.unit_channel = host_.unit().channel;
            req.clean = [this](std::string s) { return host_.settings().clean(std::move(s)); };
            std::function<void(std::string_view)> on_output;
            if (!host_.unit().active())
                on_output = [this](std::string_view chunk) { host_.shell_output(chunk); };
            return files_.track("exec_command", [&]() -> Result {
                if (pty_->active_sessions() == 0) authorized_pty_sessions_.clear();
                auto exec_res = pty_->exec_command(req, [this] { host_.check(); }, on_output);
                if (exec_res.running && exec_res.session_id > 0)
                    authorized_pty_sessions_[exec_res.session_id] = cmd;
                Result out{std::move(exec_res.output), exec_res.ok ? "ok" : "error"};
                out.details["exit_code"] = exec_res.exit_code;
                out.details["running"] = exec_res.running;
                if (exec_res.session_id > 0) out.details["session_id"] = exec_res.session_id;
                return out;
            });
        };
        auto run_write_stdin = [&]() -> Result {
            WriteStdinRequest req;
            req.session_id = args.at("session_id").get<int>();
            req.chars = args.value("chars", std::string{});
            req.yield_time_ms = args.value("yield_time_ms", 250);
            req.max_output_tokens = args.value("max_output_tokens", 10000);
            req.clean = [this](std::string s) { return host_.settings().clean(std::move(s)); };
            std::function<void(std::string_view)> on_output;
            if (!host_.unit().active())
                on_output = [this](std::string_view chunk) { host_.shell_output(chunk); };
            auto run_once = [&]() -> Result {
                auto exec_res = pty_->write_stdin(req, [this] { host_.check(); }, on_output);
                if (!exec_res.running) authorized_pty_sessions_.erase(req.session_id);
                Result out{std::move(exec_res.output), exec_res.ok ? "ok" : "error"};
                out.details["exit_code"] = exec_res.exit_code;
                out.details["running"] = exec_res.running;
                if (exec_res.session_id > 0) out.details["session_id"] = exec_res.session_id;
                return out;
            };
            return req.chars.empty() ? run_once() : files_.track("write_stdin", run_once);
        };
        auto run_apply_patch = [&]() -> Result {
            const auto& unit = host_.unit();
            std::string warnings;
            if (patch_preview) {
                for (const auto& p : patch_preview->target_paths) {
                    auto warning = files_.territory(p);
                    if (!warning.empty()) {
                        if (!unit.active()) std::cerr << "  " << printable(warning);
                        warnings += warning;
                    }
                }
            }
            std::function<bool(std::string_view)> path_allowed;
            if (unit.active() && unit.restricted) {
                path_allowed = [&unit](std::string_view p) {
                    return std::find(unit.files.begin(), unit.files.end(), p) != unit.files.end();
                };
            }
            // Harness::apply_patch acquires sorted unique file leases + journal.lock
            // internally and invokes mutation(row) for every committed journal record.
            auto outcome = files_.apply_patch(args.at("patch").get<std::string>(), path_allowed);
            Result res{warnings + outcome.summary, "ok", !outcome.changes.empty()};
            Json files_json = Json::array();
            Json paths_json = Json::array();
            std::set<std::string> seen_paths;
            std::string combined_diff;
            for (const auto& f : outcome.files) {
                Json item = {{"op", std::string(1, f.op)},
                             {"path", f.path},
                             {"added", f.added},
                             {"removed", f.removed}};
                if (!f.moved_from.empty()) item["moved_from"] = f.moved_from;
                if (!f.diff_preview.empty()) {
                    item["diff_preview"] = f.diff_preview;
                    if (combined_diff.size() < 4096) {
                        if (!combined_diff.empty() && combined_diff.back() != '\n')
                            combined_diff.push_back('\n');
                        combined_diff += f.diff_preview;
                    }
                }
                files_json.push_back(std::move(item));
                if (seen_paths.insert(f.path).second) paths_json.push_back(f.path);
                if (!f.moved_from.empty() && seen_paths.insert(f.moved_from).second)
                    paths_json.push_back(f.moved_from);
            }
            res.details["files"] = std::move(files_json);
            res.details["paths"] = std::move(paths_json);
            if (!combined_diff.empty())
                res.details["diff_preview"] =
                    clip(host_.settings().clean(std::move(combined_diff)), 4096);
            return res;
        };
        auto result = name == "spawn_unit"     ? scheduler_.spawn(args, spawn_ids)
                      : name == "shell"        ? run_shell(host_, files_, args, direct_exec)
                      : name == "exec_command" ? run_exec_command()
                      : name == "write_stdin"  ? run_write_stdin()
                      : name == "apply_patch"  ? run_apply_patch()
                      : name == "search_files" ? invoke(name, args)
                      : plugins_.find(name)
                          ? run_plugin(host_, files_, plugins_, name, args, expected_fp)
                          : invoke(name, args);
        if (name == "edit_file" && result.status == "ok" &&
            !result.details.contains("diff_preview")) {
            std::string diff_preview;
            for (auto i = before; i < host_.log().seq(); ++i) {
                const auto& event = host_.log().event(i);
                if (event.at("type") != "file_mutation") continue;
                const auto& p = event.at("payload");
                if (p.contains("patch") && p.at("patch").is_string()) {
                    auto piece = p.at("patch").get<std::string>();
                    if (!piece.empty()) {
                        if (!diff_preview.empty() && diff_preview.back() != '\n')
                            diff_preview.push_back('\n');
                        diff_preview += piece;
                    }
                }
            }
            if (!diff_preview.empty())
                result.details["diff_preview"] =
                    clip(host_.settings().clean(std::move(diff_preview)), 4096);
        }
        auto changed = collect_changed();
        if (!changed.empty()) {
            data["changes"] = changed;
            data["status"] = result.status;
            result.changed = true;
            try {
                note += hooks("post_file_edit", data);
            } catch (const std::exception& e) {
                // The primary action has committed. Do not suggest repeating it.
                auto error = clip(host_.settings().clean(e.what()), 1000);
                result.details.update({{"operation_status", result.status},
                                       {"changes", changed}, {"hook_error", error}});
                result.content = "Files changed: " + clip(dump(changed), 1500) +
                                 ". Check post_file_edit only; do not repeat the write. " +
                                 error + "\n" + result.content;
                result.status = "error";
            }
        }
        // Keep JSON tool results machine-readable when a hook also supplied context.
        if (!note.empty() && Json::accept(result.content)) {
            host_.hook_note(note);
            note.clear();
        }
        result.content = host_.settings().clean(result.content + note);
        if (result.content.size() > output_limit && Json::accept(result.content)) {
            // Escaping a prefix inside the preview can nearly double its wire size.
            size_t end = 16384;
            for (;;) {
                while (end && (static_cast<unsigned char>(result.content[end]) & 0xc0) == 0x80)
                    --end;
                auto envelope = dump({{"truncated", true},
                                      {"bytes", result.content.size()},
                                      {"preview", result.content.substr(0, end)}});
                if (envelope.size() <= output_limit) {
                    result.content = std::move(envelope);
                    break;
                }
                end -= std::min(end, envelope.size() - output_limit);
            }
        }
        result.content = clip_middle(result.content, output_limit);
        return result;
    } catch (const Cancelled&) {
        throw;
    } catch (const std::exception& e) {
        Result err{clip(host_.settings().clean(e.what())), "error"};
        if (patch_preview && !patch_preview->target_paths.empty())
            err.details["paths"] = patch_preview->target_paths;
        auto changed = collect_changed();
        if (!changed.empty()) {
            err.changed = true;
            err.details["changes"] = std::move(changed);
        }
        return err;
    }
}
} // namespace kilncode
