#include "swarm/swarm_board_internal.hpp"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <map>
#include <sys/file.h>
#include <sys/stat.h>

namespace kilncode {
namespace {

bool board_alive(Json& row, const fs::path& swarms_dir, bool reap) {
    const auto sid = row.at("session_id").get<std::string>();
    if (!identifier(sid)) return false;
    const auto pid = row.value("pid", 0);
    if (!row.value("online", false) && pid <= 0) return false;
    const auto lock_path = swarms_dir / (sid + ".lock");
    auto pid_running = [&] { return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM); };
    if (!reap) {
        Fd fd(open(lock_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (!fd) return false;
        struct stat st{};
        if (fstat(fd.get(), &st) < 0 || !S_ISREG(st.st_mode)) return false;
        if (flock(fd.get(), LOCK_SH | LOCK_NB) == 0) return false;
        return (errno == EWOULDBLOCK || errno == EAGAIN) && pid_running();
    }
    struct stat st{};
    if (lstat(lock_path.c_str(), &st) == 0 && !S_ISREG(st.st_mode)) return pid_running();
    Fd shared;
    try {
        shared = lock_file(lock_path, LOCK_SH | LOCK_NB);
    } catch (const std::exception&) {
        return pid_running();
    }
    if (!shared && pid_running()) return true;
    if (shared && row.value("online", false)) {
        shared = Fd();
        Fd owned;
        try {
            owned = lock_file(lock_path, LOCK_EX | LOCK_NB);
        } catch (const std::exception&) {
            return pid_running();
        }
        if (!owned && pid_running()) return true;
        if (!owned) return false;
        const auto file = swarms_dir / (sid + ".meta.json");
        auto latest = load_json(file);
        if (latest.value("pid", 0) == pid && latest.value("online", false)) {
            unlink((swarms_dir / (sid + ".sock")).c_str());
            latest["revision"] = latest.value("revision", uint64_t{}) + 1;
            latest["updated_ms"] = now_ms();
            latest["online"] = false;
            latest["pid"] = 0;
            latest.erase("pid_start_us");
            latest["pending_approvals"] = Json::array();
            latest["active_units"] = Json::array();
            if (latest.value("board_state", "") == "running") {
                latest["board_state"] = "stopped";
                latest["status"] = "stopped";
                if (!latest.value("controller", "").empty())
                    latest["last_controller"] = latest.at("controller");
                latest["controller"] = "";
                latest["lease_token_hash"] = "";
            }
            atomic_json(file, latest, true);
            row = std::move(latest);
        }
    }
    return false;
}

} // namespace

uint64_t meta_start_us(const Json& obj) {
    if (!obj.is_object() || !obj.contains("pid_start_us")) return 0;
    const auto& v = obj.at("pid_start_us");
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer() && v.get<int64_t>() > 0)
        return static_cast<uint64_t>(v.get<int64_t>());
    return 0;
}

bool matches_board_process(pid_t pid, uint64_t expected_start_us) {
    if (pid <= 0 || pid == getpid()) return false;
    ProcInfo info{};
    if (expected_start_us > 0) {
        if (!read_proc_info(pid, info) || info.zombie) return false;
        return info.start_us == expected_start_us;
    }
    if (read_proc_info(pid, info) && info.zombie) return false;
    return true;
}

const ModelProfile& log_profile_or_empty(const Settings& cfg, const ModelProfile& empty,
                                         ModelProfile& scratch) {
    if (!cfg.configured()) return empty;
    scratch = cfg.active(RoleKind::Executor);
    return scratch;
}

Json board_routing(const Settings& cfg, const std::string& mode) {
    if (!cfg.configured()) return Json::object();
    auto all = cfg.routing();
    Json out = Json::object();
    if (all.contains("executor")) out["executor"] = all.at("executor");
    if (mode == "auto" && all.contains("auditor")) out["auditor"] = all.at("auditor");
    return out;
}

void restore_saved_executor(Settings& cfg, const Json& saved, const std::string& cli_executor,
                            const std::string& cli_executor_effort) {
    if (!cfg.configured()) return;
    const auto routes = saved.value("routing", Json::object());
    if (!routes.is_object() && !routes.is_null()) throw Error("invalid saved routing");
    if (routes.is_object() && routes.contains("executor") && routes.at("executor").is_object()) {
        const auto& r = routes.at("executor");
        if (!r.contains("profile") || !r.at("profile").is_string())
            throw Error("invalid saved routing for executor");
        const auto profile = r.at("profile").get<std::string>();
        if (cli_executor.empty() || cli_executor == profile) {
            auto found = cfg.profiles.find(profile);
            if (found == cfg.profiles.end() || r.value("target", "") != found->second.target_id()) {
                if (cli_executor.empty())
                    throw Error("模型或服务已变更，或原地址无法确认。请用 kilncode models 核对后，"
                                "在当前命令中明确指定 --executor <执行配置>");
            } else {
                auto level = r.value("reasoning_level", Json(nullptr));
                if (!level.is_null() && !level.is_string())
                    throw Error("invalid saved reasoning_level for executor");
                cfg.assign("executor", profile,
                           !cli_executor_effort.empty() ? cli_executor_effort
                           : level.is_string()          ? level.get<std::string>()
                                                        : "");
            }
        }
    }
    if (saved.contains("session_windows") && !saved.at("session_windows").is_null()) {
        const auto& windows = saved.at("session_windows");
        if (!windows.is_object()) throw Error("invalid saved session_windows");
        for (const auto& [name, w] : windows.items()) {
            if (!w.is_object() || !w.contains("target") || !w.at("target").is_string())
                throw Error("invalid saved session_windows");
            auto found = cfg.profiles.find(name);
            if (found == cfg.profiles.end() ||
                w.at("target").get<std::string>() != found->second.target_id())
                continue;
            if (!w.contains("context_limit") || !w.at("context_limit").is_number_integer())
                throw Error("invalid saved context_limit");
            const auto limit = w.at("context_limit").get<int64_t>();
            if (limit < 64 || limit > 16000000)
                throw Error("invalid saved context_limit");
            if (!w.contains("compact_ratio") || !w.at("compact_ratio").is_number())
                throw Error("invalid saved compact_ratio");
            const double ratio = w.at("compact_ratio").get<double>();
            if (!std::isfinite(ratio) || ratio <= 0 || ratio > 1)
                throw Error("invalid saved compact_ratio");
            cfg.set_context(name, static_cast<uint32_t>(limit), ratio, false);
        }
    }
    if (!cli_executor.empty() || !cli_executor_effort.empty()) {
        cfg.assign("executor", cli_executor.empty() ? cfg.executor : cli_executor,
                   cli_executor_effort);
    }
}

Json compact_report(const Json& report, const Settings& cfg) {
    Json out = {{"unit_id", report.value("actor", "")},
                {"name", cfg.clean(report.value("name", ""))},
                {"wave_index", report.value("wave_index", uint64_t{})},
                {"turn_id", report.value("turn_id", uint64_t{})},
                {"status", report.value("status", report.value("ok", false) ? "done" : "error")},
                {"ok", report.value("ok", false)},
                {"process_ok", report.value("process_ok", false)},
                {"started", report.value("started", true)},
                {"task", one_line(cfg.clean(report.value("task", "")), 240)},
                {"summary", clip(cfg.clean(report.value("summary", "")), 400)},
                {"changes", Json::array()},
                {"risks", Json::array()},
                {"finished_ms", report.value("finished_ms", now_ms())}};
    if (report.contains("changes") && report.at("changes").is_array()) {
        for (const auto& c : report.at("changes")) {
            if (!c.is_string()) continue;
            if (out["changes"].size() >= 50) break;
            out["changes"].push_back(cfg.clean(c.get<std::string>()));
        }
    }
    if (report.contains("risks") && report.at("risks").is_array()) {
        for (const auto& r : report.at("risks")) {
            if (!r.is_string()) continue;
            if (out["risks"].size() >= 8) break;
            out["risks"].push_back(clip(cfg.clean(r.get<std::string>()), 200));
        }
    }
    cfg.scrub(out);
    return out;
}

// Discovery can already have cleared active_units. Replay the parent log by actor
// (session/wave/unit), never by the user-visible name, which can recur next wave.
std::set<uint64_t> reconcile_board_workers(Json& meta, Log& log, const Settings& cfg,
                                           const ModelProfile& used) {
    std::map<std::string, Json> pending;
    std::set<uint64_t> waves;
    std::set<std::string> all_changes;
    if (meta.contains("changes") && meta.at("changes").is_array()) {
        for (const auto& c : meta.at("changes"))
            if (c.is_string()) all_changes.insert(c.get<std::string>());
    }
    size_t prev_changes_count = 0;
    if (meta.contains("changes_count") && meta.at("changes_count").is_number_unsigned())
        prev_changes_count = meta.at("changes_count").get<size_t>();
    Json reports = Json::array();
    auto record = [&](const Json& result) {
        for (const auto& path : result.value("changes", Json::array()))
            if (path.is_string()) all_changes.insert(path.get<std::string>());
        reports.push_back(compact_report(result, cfg));
        if (reports.size() > kMaxStoredReports) reports.erase(reports.begin());
    };
    for (const auto& event : log.events()) {
        const auto& type = event.at("type");
        if (type != "subagent_spawn" && type != "subagent_started" && type != "subagent_result")
            continue;
        const auto& row = event.at("payload");
        const auto actor = row.at("actor").get<std::string>();
        if (type == "subagent_spawn") {
            waves.insert(row.at("wave_index").get<uint64_t>());
            pending[actor] = row;
        } else if (auto it = pending.find(actor); it != pending.end()) {
            if (type == "subagent_started") {
                it->second["started"] = true;
            } else {
                record(row);
                pending.erase(it);
            }
        }
    }
    if (waves.empty()) return waves;
    if (!pending.empty()) {
        // A file can be committed before its mutation frame reaches the dispatcher.
        std::map<std::string, std::set<std::string>> written;
        const auto sid = meta.at("session_id").get<std::string>();
        for (const auto& change : journal_view(cfg.paths, sid, SIZE_MAX)) {
            const auto actor = change.at("actor").get<std::string>();
            auto it = pending.find(actor);
            if (it != pending.end() && change.at("turn_id") == it->second.at("turn_id"))
                written[actor].insert(change.at("path").get<std::string>());
        }
        // Append only after walking log.events(). If recovery itself is interrupted,
        // the next pass consumes each committed result instead of recording it twice.
        for (auto& [actor, row] : pending) {
            const bool started = row.at("started").get<bool>() || !written[actor].empty();
            row.update({{"started", started}, {"ok", false}, {"process_ok", false},
                        {"status", started ? "interrupted" : "not_started"},
                        {"interrupted", started}, {"synthetic", true}, {"finished_ms", now_ms()},
                        {"changes", written[actor]},
                        {"summary", started ? "调度中断，未收到最终报告，请核对已写入的文件。"
                                            : "调度中断，未记录启动。"}});
            log.append("subagent_result", row, nullptr, &used);
            record(row);
        }
    }
    meta["wave"] = std::max(meta.value("wave", uint64_t{}), *waves.rbegin());
    meta["reports"] = std::move(reports);
    Json stored_changes = Json::array();
    for (const auto& path : all_changes) {
        if (stored_changes.size() >= kMaxStoredChanges) break;
        stored_changes.push_back(path);
    }
    meta["changes"] = std::move(stored_changes);
    meta["changes_count"] = std::max(prev_changes_count, all_changes.size());
    return waves;
}

std::unique_ptr<Settings> make_scrubber(const Paths& base_paths, const std::string& root) {
    try {
        if (!root.empty() && fs::is_directory(root)) return std::make_unique<Settings>(Paths(root));
    } catch (...) {
    }
    try {
        return std::make_unique<Settings>(base_paths, std::string{}, true);
    } catch (...) {
        return nullptr;
    }
}

// Acquire nonblocking locks and validate the entire selection before appending any events.
PreparedResume prepare_resume(const Paths& base_paths, const std::string& id_or_name,
                              const std::string& cli_permission, const std::string& cli_executor,
                              const std::string& cli_executor_effort, int slots,
                              std::set<std::string>& seen) {
    auto found = find_swarm_board(base_paths, id_or_name, true);
    if (!found) throw Error("unknown swarm board: " + id_or_name);
    const auto sid = found->at("session_id").get<std::string>();
    if (!seen.insert(sid).second) throw Error("duplicate swarm board: " + sid);
    Paths p = require_board_workspace(base_paths, *found);
    p.init();
    auto lock = lock_file(p.swarm_lock(sid), LOCK_EX | LOCK_NB);
    if (!lock) throw Error("swarm board is currently running: " + sid);

    auto meta = load_json(p.swarm_meta(sid));
    if (meta.empty()) throw Error("swarm board disappeared: " + sid);
    const auto prev_state = meta.value("board_state", "");
    if (prev_state != "stopped" && prev_state != "closed")
        throw Error("swarm board is already active (" + prev_state + "): " + sid);

    std::string saved_mode = meta.value("permission_mode", "full");
    if (saved_mode != "full" && saved_mode != "auto")
        throw Error("invalid saved permission_mode");
    if (!cli_permission.empty() && cli_permission != "full" && cli_permission != "auto")
        throw Error("permission mode must be full or auto");
    const std::string effective_cli_mode =
        !cli_permission.empty() ? cli_permission : (saved_mode == "auto" ? "auto" : std::string{});
    Settings cfg(p, effective_cli_mode);
    if (!cli_permission.empty())
        cfg.set_permission(cli_permission);
    else if (saved_mode == "auto")
        cfg.set_permission("auto");
    if (!cfg.configured() && (!cli_executor.empty() || !cli_executor_effort.empty()))
        throw Error("仅支持为已配置的模型设置执行路由，请先运行 kilncode 并用 /provider 配置。");
    restore_saved_executor(cfg, meta, cli_executor, cli_executor_effort);

    int effective_slots = slots;
    if (!effective_slots && meta.contains("max_concurrent_units") &&
        meta.at("max_concurrent_units").is_number_integer()) {
        int saved_slots = meta.at("max_concurrent_units").get<int>();
        if (saved_slots < 1 || saved_slots > 32) throw Error("invalid saved max_concurrent_units");
        effective_slots = saved_slots;
    }
    if (effective_slots) cfg.slots = effective_slots;

    return {sid, std::move(lock), std::move(meta), std::move(cfg)};
}

Json apply_resume(PreparedResume& plan, const std::string& task) {
    auto& [sid, lock, meta, cfg] = plan;
    const auto& p = cfg.paths;
    const auto prev_state = meta.at("board_state");
    Log log(cfg, sid, sid, p.sessions / (sid + ".jsonl"), true, RoleKind::Executor);
    log.repair();
    ModelProfile empty, scratch;
    const auto& used = log_profile_or_empty(cfg, empty, scratch);
    // Offline resume is valid without a provider. Never forget a pinned executor.
    const auto routing = cfg.configured() ? board_routing(cfg, cfg.mode())
                                          : meta.value("routing", Json::object());

    if (!trim(task).empty()) {
        auto clean_task = clip(cfg.clean(trim(task)), 800);
        meta["task"] = clean_task;
        meta["label"] = short_label(clean_task);
    }
    meta["board_state"] = "open";
    meta["status"] = "open";
    meta["online"] = false;
    meta["pid"] = 0;
    meta.erase("pid_start_us");
    meta["controller"] = "";
    meta["lease_token_hash"] = "";
    meta["permission_mode"] = cfg.mode();
    meta["max_concurrent_units"] = cfg.slots;
    meta["routing"] = routing;
    if (cfg.configured()) meta["session_windows"] = cfg.session_windows;
    meta["active_units"] = Json::array();
    meta["pending_approvals"] = Json::array();
    meta.erase("socket");
    const auto waves = reconcile_board_workers(meta, log, cfg, used);
    log.append("session_meta",
               {{"kind", "resume"},
                {"mode", "swarm_board"},
                {"schema", 1},
                {"session_id", sid},
                {"name", meta.value("name", sid)},
                {"root", p.root.string()},
                {"permission_mode", cfg.mode()},
                {"routing", routing}},
               nullptr, &used);
    log.append("board_state",
               {{"state", "open"}, {"resumed_from", prev_state}, {"task", meta.value("task", "")}},
               nullptr, &used);
    meta["seq"] = log.seq();
    meta["revision"] = meta.value("revision", uint64_t{}) + 1;
    meta["updated_ms"] = now_ms();
    atomic_json(p.swarm_meta(sid), meta, true);
    // The resume event has synced the results and the new snapshot is durable.
    for (const auto wave : waves) {
        auto dir = p.swarms / (sid + ".wave-" + (wave < 10 ? "0" : "") + std::to_string(wave));
        std::error_code ec;
        if (fs::is_directory(fs::symlink_status(dir, ec))) fs::remove_all(dir, ec);
    }
    return sanitize_swarm_public(meta, &cfg, 20, false);
}

Json discover_swarms(const Paths& paths, bool all, bool reap, size_t* omitted) {
    Json rows = Json::array();
    auto root = paths.home / "workspaces";
    std::error_code ec;
    if (!fs::exists(root, ec) || ec) return rows;
    fs::directory_iterator work_it(root, fs::directory_options::skip_permission_denied, ec);
    if (ec) return rows;
    for (; work_it != fs::directory_iterator(); work_it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        try {
            const auto& work = *work_it;
            std::error_code item_ec;
            if ((!all && work.path() != paths.space) || work.is_symlink(item_ec) || item_ec)
                continue;
            auto swarms = work.path() / "swarms";
            if (!fs::is_directory(swarms, item_ec) || item_ec) continue;
            fs::directory_iterator file_it(swarms, fs::directory_options::skip_permission_denied,
                                           item_ec);
            if (item_ec) continue;
            for (; file_it != fs::directory_iterator(); file_it.increment(item_ec)) {
                if (item_ec) {
                    item_ec.clear();
                    continue;
                }
                try {
                    const auto& file = *file_it;
                    std::error_code file_ec;
                    if (!file.path().string().ends_with(".meta.json") ||
                        file.is_symlink(file_ec) || file_ec)
                        continue;
                    auto row = load_json(file.path());
                    if (row.empty() || !row.is_object() ||
                        row.value("kind", "") != "swarm_board" ||
                        !row.contains("session_id") || !row.at("session_id").is_string() ||
                        row.at("session_id").get<std::string>() !=
                            file.path().stem().stem().string()) {
                        if (omitted) ++*omitted;
                        continue;
                    }
                    const bool was_online = row.value("online", false);
                    const bool live = board_alive(row, swarms, reap);
                    row["online"] = live;
                    if (!live) {
                        row["pid"] = 0;
                        row.erase("pid_start_us");
                        row["active_units"] = Json::array();
                        row["pending_approvals"] = Json::array();
                        if (!reap && was_online && row.value("board_state", "") == "running") {
                            row["board_state"] = "stopped";
                            row["status"] = "stopped";
                            if (!row.value("controller", "").empty())
                                row["last_controller"] = row.at("controller");
                            row["controller"] = "";
                            row["lease_token_hash"] = "";
                        }
                    } else {
                        row["socket"] =
                            (swarms / (row.at("session_id").get<std::string>() + ".sock")).string();
                    }
                    // Discovery owns the location. Never use a path supplied by board metadata.
                    row["_space"] = work.path().string();
                    rows.push_back(std::move(row));
                } catch (const std::exception&) {
                    if (omitted) ++*omitted;
                    continue;
                }
            }
        } catch (const std::exception&) {
            continue;
        }
    }
    std::sort(rows.begin(), rows.end(), [](const Json& a, const Json& b) {
        // A malformed timestamp must not abort sorting the other boards.
        auto ta = a.value("created_ms", Json(0));
        auto tb = b.value("created_ms", Json(0));
        if (ta != tb) return ta < tb;
        return a.at("session_id") < b.at("session_id");
    });
    return rows;
}

std::optional<Json> find_swarm_board(const Paths& paths, const std::string& id_or_name, bool reap) {
    if (!identifier(id_or_name)) throw Error("invalid swarm board ID: " + id_or_name);
    auto rows = discover_swarms(paths, true, reap);
    for (auto& row : rows) {
        if (row.at("session_id") == id_or_name) return row;
    }
    std::vector<Json> by_name;
    for (auto& row : rows) {
        if (row.value("name", "") == id_or_name) by_name.push_back(row);
    }
    if (by_name.size() == 1) return by_name.front();
    if (by_name.size() > 1) {
        std::vector<Json> local;
        for (auto& row : by_name) {
            if (row.value("root", "") == paths.root.string()) local.push_back(row);
        }
        if (local.size() == 1) return local.front();
        throw Error("ambiguous swarm board name; specify session_id: " + id_or_name);
    }
    return std::nullopt;
}

Json sanitize_swarm_public(const Json& raw, const Settings* scrubber, size_t report_limit,
                           bool include_pending_ids) {
    auto clean_str = [&](std::string s) { return scrubber ? scrubber->clean(std::move(s)) : s; };
    auto safe_level = [&](const Json& obj) -> Json {
        if (!obj.contains("reasoning_level") || obj.at("reasoning_level").is_null())
            return nullptr;
        if (!obj.at("reasoning_level").is_string()) return nullptr;
        return one_line(clean_str(obj.at("reasoning_level").get<std::string>()), 64);
    };
    const auto state = one_line(raw.value("board_state", "open"), 64);
    const auto status = one_line(raw.value("status", state), 64);
    const auto owner = one_line(clean_str(raw.value("controller", "")), 128);
    const bool taken_over = !owner.empty() && state == "running";
    const bool lease_active = taken_over && !raw.value("lease_token_hash", "").empty();

    std::string exec_model;
    Json exec_route = Json::object();
    if (raw.contains("routing") && raw.at("routing").is_object() &&
        raw.at("routing").contains("executor") && raw.at("routing").at("executor").is_object()) {
        const auto& e = raw.at("routing").at("executor");
        exec_model = one_line(clean_str(e.value("model", e.value("profile", ""))), 128);
        exec_route = {{"profile", one_line(clean_str(e.value("profile", "")), 128)},
                      {"provider", one_line(clean_str(e.value("provider", "")), 128)},
                      {"model", exec_model},
                      {"reasoning_level", safe_level(e)},
                      {"protocol", one_line(e.value("protocol", ""), 64)}};
    }

    Json active_units = Json::array();
    size_t active_workers = 0;
    if (raw.contains("active_units") && raw.at("active_units").is_array()) {
        for (const auto& u : raw.at("active_units")) {
            if (!u.is_object()) continue;
            const auto ust = one_line(u.value("status", "assigned"), 64);
            if (unit_finished(ust)) continue;
            const bool started = u.value("started", false);
            if (started) ++active_workers;
            active_units.push_back(
                {{"unit_id", one_line(u.value("actor", ""), 160)},
                 {"name", one_line(clean_str(u.value("name", "")), 128)},
                 {"wave_index", u.value("wave_index", uint64_t{})},
                 {"status", ust},
                 {"role", "executor"},
                 {"started", started},
                 {"active", started},
                 {"model", one_line(clean_str(u.value("model", u.value("profile", ""))), 128)},
                 {"reasoning_level", safe_level(u)},
                 {"tool", one_line(clean_str(u.value("tool", "")), 64)},
                 {"path", one_line(clean_str(u.value("path", "")), 256)},
                 {"task", one_line(clean_str(u.value("task", "")), 240)}});
        }
    }

    const auto queued_workers = active_units.size() - active_workers;
    std::stable_partition(active_units.begin(), active_units.end(),
                          [](const Json& unit) { return unit.at("started").get<bool>(); });

    size_t completed_workers = 0;
    size_t failed_workers = 0;
    Json reports = Json::array();
    if (raw.contains("reports") && raw.at("reports").is_array()) {
        const auto& all_reports = raw.at("reports");
        for (const auto& r : all_reports) {
            if (!r.is_object()) continue;
            if (r.value("ok", false))
                ++completed_workers;
            else
                ++failed_workers;
        }
        const size_t start =
            all_reports.size() > report_limit ? all_reports.size() - report_limit : 0;
        for (size_t i = start; i < all_reports.size(); ++i) {
            const auto& r = all_reports[i];
            if (!r.is_object()) continue;
            Json changes = Json::array();
            if (r.contains("changes") && r.at("changes").is_array()) {
                for (const auto& c : r.at("changes")) {
                    if (!c.is_string() || changes.size() >= 20) continue;
                    changes.push_back(one_line(clean_str(c.get<std::string>()), 1024));
                }
            }
            Json risks = Json::array();
            if (r.contains("risks") && r.at("risks").is_array()) {
                for (const auto& rk : r.at("risks")) {
                    if (!rk.is_string() || risks.size() >= 8) continue;
                    risks.push_back(clip(clean_str(rk.get<std::string>()), 200));
                }
            }
            reports.push_back(
                {{"unit_id", one_line(r.value("unit_id", r.value("actor", "")), 160)},
                 {"name", one_line(clean_str(r.value("name", "")), 128)},
                 {"wave_index", r.value("wave_index", uint64_t{})},
                 {"turn_id", r.value("turn_id", uint64_t{})},
                 {"status", one_line(r.value("status", r.value("ok", false) ? "done" : "error"), 64)},
                 {"ok", r.value("ok", false)},
                 {"process_ok", r.value("process_ok", false)},
                 {"started", r.value("started", true)},
                 {"task", one_line(clean_str(r.value("task", "")), 240)},
                 {"summary", clip(clean_str(r.value("summary", "")), 400)},
                 {"changes", std::move(changes)},
                 {"risks", std::move(risks)},
                 {"finished_ms", r.value("finished_ms", int64_t{})}});
            const auto shown = reports.back().at("changes").size();
            if (r.contains("changes") && r.at("changes").is_array() &&
                r.at("changes").size() > shown)
                reports.back()["changes_omitted"] = r.at("changes").size() - shown;
        }
    }

    Json changes = Json::array();
    size_t changes_count = 0;
    if (raw.contains("changes") && raw.at("changes").is_array()) {
        changes_count = raw.at("changes").size();
        for (const auto& c : raw.at("changes")) {
            if (!c.is_string() || changes.size() >= 50) continue;
            changes.push_back(one_line(clean_str(c.get<std::string>()), 1024));
        }
    }
    if (raw.contains("changes_count") && raw.at("changes_count").is_number_unsigned())
        changes_count = std::max(changes_count, raw.at("changes_count").get<size_t>());

    size_t pending_count = 0;
    Json pending = Json::array();
    if (raw.contains("pending_approvals") && raw.at("pending_approvals").is_array()) {
        pending_count = raw.at("pending_approvals").size();
        if (include_pending_ids) {
            for (const auto& p : raw.at("pending_approvals")) {
                if (!p.is_object()) continue;
                pending.push_back(
                    {{"approval_id", one_line(p.value("approval_id", ""), 128)},
                     {"actor", one_line(p.value("actor", ""), 160)},
                     {"tool_name", one_line(clean_str(p.value("tool_name", "")), 128)},
                     {"target_path", one_line(clean_str(p.value("target_path", "")), 256)},
                     {"audit_reason", clip(clean_str(p.value("audit_reason", "")), 300)}});
            }
        }
    }

    std::string progress = status;
    if (!owner.empty()) progress += " · controller=" + owner;
    if (active_workers || queued_workers) progress += " · active=" + std::to_string(active_workers);
    if (queued_workers) progress += " · queued=" + std::to_string(queued_workers);
    if (completed_workers || failed_workers)
        progress += " · done=" + std::to_string(completed_workers) +
                    " failed=" + std::to_string(failed_workers);

    Json out = {{"session_id", one_line(raw.value("session_id", ""), 128)},
                {"name", one_line(clean_str(raw.value("name", "")), 128)},
                {"root", one_line(clean_str(raw.value("root", "")), 1024)},
                {"state", state},
                {"status", status},
                {"active", state == "open" || state == "running"},
                {"online", raw.value("online", false)},
                {"permission_mode", one_line(raw.value("permission_mode", "full"), 32)},
                {"controller",
                 {{"taken_over", taken_over}, {"owner", owner}, {"lease_active", lease_active}}},
                {"last_controller", one_line(clean_str(raw.value("last_controller", "")), 128)},
                {"executor_model", exec_model},
                {"executor", std::move(exec_route)},
                {"max_concurrent_units", raw.value("max_concurrent_units", 4)},
                {"approval_timeout_sec",
                 raw.value("approval_timeout_sec", kDefaultApprovalTimeoutSec)},
                {"wave", raw.value("wave", uint64_t{})},
                {"active_workers", active_workers},
                {"queued_workers", queued_workers},
                {"completed_workers", completed_workers},
                {"failed_workers", failed_workers},
                {"changes_count", changes_count},
                {"changes", std::move(changes)},
                {"goal", clip(clean_str(raw.value("task", "")), 300)},
                {"label", one_line(clean_str(raw.value("label", "")), 160)},
                {"progress_summary", one_line(clean_str(progress), 300)},
                {"active_units", std::move(active_units)},
                {"pending_approvals_count", pending_count},
                {"reports", std::move(reports)},
                {"revision", raw.value("revision", uint64_t{})},
                {"created_ms", raw.value("created_ms", int64_t{})},
                {"updated_ms", raw.value("updated_ms", int64_t{})}};
    if (include_pending_ids) out["pending_approvals"] = std::move(pending);
    if (scrubber) scrubber->scrub(out);
    return out;
}

} // namespace kilncode
