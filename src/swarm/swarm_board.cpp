#include "swarm/swarm_board.hpp"
#include "corps/uds.hpp"
#include "event/log.hpp"
#include "harness/harness.hpp"
#include "plugin/registry.hpp"
#include "security/security.hpp"
#include "swarm/wave_scheduler.hpp"
#include "tools/dispatcher.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>

namespace kilncode {
namespace {

constexpr int kDefaultApprovalTimeoutSec = 60;
constexpr size_t kMaxStoredReports = 200;
constexpr size_t kMaxStoredChanges = 500;
constexpr size_t kMaxRowChanges = 200;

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

bool constant_time_eq(std::string_view a, std::string_view b) {
    if (a.size() != b.size() || a.empty()) return false;
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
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
        ToolDispatcher::validate(schema, task, "unit", true);
    }
    return raw_units;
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

namespace {
class SwarmBoardRunner final : public WaveHost {
    Settings cfg_;
    std::string session_id_, name_;
    Fd lock_;
    int approval_timeout_sec_;
    Json meta_;
    std::set<std::string> changes_;
    std::set<std::string> overflow_changes_;
    size_t changes_count_ = 0;
    std::unique_ptr<Log> log_;
    std::unique_ptr<Server> server_;
    Harness files_;
    Registry plugins_;
    ApprovalBroker approvals_;
    WaveScheduler scheduler_;
    uint64_t turn_id_ = 0;
    uint64_t wave_ = 0;
    Clock::time_point next_reap_{};
    bool watching_ = false;
    bool stop_ = false;
    bool close_on_exit_ = false;
    bool wave_started_ = false;
    std::string pending_controller_, pending_lease_hash_, pending_task_, pending_label_;

    void emit(const Json& event) {
        if (!server_) return;
        // Observers may see progress but are not the recipients of controller notes.
        bool leader_note = false;
        if (event.contains("payload") && event.at("payload").contains("arguments")) {
            const auto& payload = event.at("payload");
            const auto& args = payload.at("arguments");
            leader_note = (payload.value("name", "") == "unit_send" ||
                           payload.value("tool_name", "") == "unit_send") &&
                          args.contains("to") && args.at("to") == "leader";
        }
        if (leader_note || event.contains("provider_opaque")) {
            auto cleaned = event;
            cleaned.erase("provider_opaque");
            if (leader_note) cleaned["payload"]["arguments"].erase("content");
            server_->publish(cleaned);
        } else {
            server_->publish(event);
        }
    }

    void record_change(const std::string& path) {
        if (path.empty() || changes_.contains(path)) return;
        if (changes_.size() < kMaxStoredChanges) {
            changes_.insert(path);
            ++changes_count_;
            if (changes_count_ < changes_.size()) changes_count_ = changes_.size();
            return;
        }
        if (overflow_changes_.insert(path).second) ++changes_count_;
    }

    Json control(const Json& req) {
        const auto op = req.at("op").get<std::string>();
        if (req.contains("target_session_id") && req.at("target_session_id") != session_id_)
            throw Error("session changed: " + session_id_);
        if (op == "snapshot") return sanitize_swarm_public(meta_, &cfg_, 20, true);
        if (op == "approval_detail") {
            const auto id = req.at("approval_id").get<std::string>();
            auto detail = approvals_.pending_detail(id);
            if (!detail) throw Error("approval is already resolved or unknown");
            Json out = {{"approval_id", detail->value("approval_id", id)},
                        {"actor", detail->value("actor", "")},
                        {"tool_name", cfg_.clean(detail->value("tool_name", ""))},
                        {"target_path", one_line(cfg_.clean(detail->value("target_path", "")), 1024)},
                        {"audit_reason", clip(cfg_.clean(detail->value("audit_reason", "")), 600)},
                        {"arguments", detail->value("arguments", Json::object())},
                        {"fingerprint", detail->value("fingerprint", "")},
                        {"allow_whitelist", detail->value("allow_whitelist", false)},
                        {"arguments_truncated", detail->value("arguments_truncated", false)},
                        {"arguments_redacted", detail->value("arguments_redacted", false)}};
            if (detail->contains("local") && detail->at("local").is_boolean())
                out["local"] = detail->at("local");
            if (detail->contains("executable_preview") && detail->at("executable_preview").is_string())
                out["executable_preview"] =
                    clip(cfg_.clean(detail->at("executable_preview").get<std::string>()), 4000);
            cfg_.scrub(out);
            return out;
        }
        if (op == "resolve_approval") {
            const auto id = req.at("approval_id").get<std::string>();
            if (!approvals_.decide(
                    id, req.at("decision"), cfg_.clean(req.value("note", "")),
                    [this](const Json& ev) { emit(ev); }, [this] { refresh(); }))
                throw Error("approval is already resolved or unknown");
            return {{"approval_id", id}, {"resolved", true}};
        }
        if (op == "control") {
            const auto action = req.at("action").get<std::string>();
            if (action == "shutdown") {
                stop_ = true;
                close_on_exit_ = true;
                interrupted = 1;
                refresh();
                return {{"action", "shutdown"}, {"status", "closing"}, {"session_id", session_id_}};
            }
            throw Error("operation not supported on commanderless swarm board");
        }
        throw Error("operation not supported on commanderless swarm board");
    }

  public:
    SwarmBoardRunner(Settings cfg, Json meta, Fd lock, int approval_timeout_sec)
        : cfg_(std::move(cfg)), session_id_(meta.at("session_id").get<std::string>()),
          name_(meta.value("name", session_id_)), lock_(std::move(lock)),
          approval_timeout_sec_(approval_timeout_sec), meta_(std::move(meta)),
          files_(cfg_, session_id_, session_id_), plugins_(cfg_),
          approvals_(cfg_, session_id_, session_id_, -1, {}, cfg_.paths.swarms),
          scheduler_(*this, files_, plugins_, approvals_) {
        plugins_.reload();
        for (const auto& c : meta_.value("changes", Json::array())) {
            if (!c.is_string()) continue;
            if (changes_.size() < kMaxStoredChanges)
                changes_.insert(c.get<std::string>());
            else
                overflow_changes_.insert(c.get<std::string>());
        }
        changes_count_ = changes_.size() + overflow_changes_.size();
        if (meta_.contains("changes_count") && meta_.at("changes_count").is_number_unsigned())
            changes_count_ = std::max(changes_count_, meta_.at("changes_count").get<size_t>());
        wave_ = meta_.value("wave", uint64_t{});
        log_ = std::make_unique<Log>(cfg_, session_id_, session_id_,
                                     cfg_.paths.sessions / (session_id_ + ".jsonl"), true,
                                     RoleKind::Executor);
        log_->repair();
        turn_id_ = log_->seq() + 1;
        files_.turn_id = turn_id_;
    }

    const Settings& settings() const override { return cfg_; }
    const std::string& host_id() const override { return session_id_; }
    const std::string& session_id() const override { return session_id_; }
    const std::string& actor() const override { return session_id_; }
    bool is_unit() const override { return false; }
    bool is_headless() const override { return true; }
    uint64_t turn_id() const override { return turn_id_; }
    uint64_t wave() const override { return wave_; }
    bool cancelled() const override { return interrupted || terminating || stop_; }
    bool paused() const override { return false; }
    fs::path wave_parent_dir() const override { return cfg_.paths.swarms; }
    fs::path policy_dir() const override { return cfg_.paths.swarms; }
    Json& active_units() override { return meta_.at("active_units"); }
    bool closed_by_stop() const { return close_on_exit_; }
    const Json& meta() const { return meta_; }

    void begin_wave() override {
        auto srv = std::make_unique<Server>(cfg_.paths.swarm_socket(session_id_));
        const uint64_t next_wave = wave_ + 1;
        const pid_t self_pid = getpid();
        ProcInfo self_info{};
        const uint64_t self_start_us = read_proc_info(self_pid, self_info) ? self_info.start_us : 0;
        log_->append("board_state", {{"state", "running"},
                                     {"controller", pending_controller_},
                                     {"permission_mode", cfg_.mode()},
                                     {"task", pending_task_}});
        server_ = std::move(srv);
        wave_ = next_wave;
        wave_started_ = true;
        meta_["online"] = true;
        meta_["pid"] = self_pid;
        if (self_start_us > 0)
            meta_["pid_start_us"] = self_start_us;
        else
            meta_.erase("pid_start_us");
        meta_["board_state"] = "running";
        meta_["status"] = "running";
        meta_["controller"] = pending_controller_;
        meta_["lease_token_hash"] = pending_lease_hash_;
        meta_["task"] = pending_task_;
        meta_["label"] = pending_label_;
        meta_["socket"] = cfg_.paths.swarm_socket(session_id_).string();
        meta_["permission_mode"] = cfg_.mode();
        meta_["max_concurrent_units"] = cfg_.slots;
        meta_["approval_timeout_sec"] = approval_timeout_sec_;
        meta_["routing"] = board_routing(cfg_, cfg_.mode());
        meta_["session_windows"] = cfg_.session_windows;
        meta_["wave"] = wave_;
        meta_["active_units"] = Json::array();
        meta_["pending_approvals"] = Json::array();
    }

    void assign_unit(const Json& row, const ModelProfile& route) override {
        log_->append("subagent_spawn", row, nullptr, &route);
        active_units().push_back(row);
    }

    void start_unit(Json& row, const ModelProfile& route) override {
        row["started"] = true;
        row["status"] = "running";
        Json start = {{"status", "running"}};
        for (auto field : {"turn_id", "wave_index", "wave_size", "call_id", "actor", "name",
                           "started", "route_source", "profile", "provider", "model",
                           "reasoning_level"})
            start[field] = row.at(field);
        log_->append("subagent_started", start, nullptr, &route);
        refresh();
    }

    void complete_unit(Json& row, Json& report, const ModelProfile& route) override {
        const char* status = !row.at("started").get<bool>()          ? "not_started"
                             : report.value("interrupted", false)    ? "interrupted"
                             : report.value("ok", false)             ? "done"
                                                                     : "error";
        row["finished_ms"] = now_ms();
        for (auto field : {"turn_id", "wave_index", "wave_size", "call_id", "actor", "name",
                           "started", "route_source", "profile", "provider", "model",
                           "reasoning_level"})
            report[field] = row.at(field);
        report["status"] = status;
        report["task"] = row.value("task", "");
        report["finished_ms"] = row.at("finished_ms");
        log_->append("subagent_result", report, nullptr, &route);
        row["started"] = report.value("started", true);
        row["status"] = status;
        Json capped_changes = Json::array();
        std::set<std::string> seen_row;
        if (report.contains("changes") && report.at("changes").is_array()) {
            for (const auto& c : report.at("changes")) {
                if (!c.is_string()) continue;
                auto path = cfg_.clean(c.get<std::string>());
                if (seen_row.insert(path).second && capped_changes.size() < kMaxRowChanges)
                    capped_changes.push_back(path);
                record_change(path);
            }
        }
        row["changes"] = std::move(capped_changes);
        row["summary"] = clip(cfg_.clean(report.value("summary", "")), 400);
        if (!meta_.contains("reports") || !meta_.at("reports").is_array())
            meta_["reports"] = Json::array();
        meta_["reports"].push_back(compact_report(report, cfg_));
        if (meta_["reports"].size() > kMaxStoredReports)
            meta_["reports"].erase(meta_["reports"].begin(),
                                   meta_["reports"].end() - kMaxStoredReports);
        refresh();
    }

    void finish_wave() override {
        if (!meta_.contains("last_units") || !meta_.at("last_units").is_array())
            meta_["last_units"] = Json::array();
        for (auto& row : active_units()) meta_["last_units"].push_back(std::move(row));
        if (meta_["last_units"].size() > kMaxStoredReports)
            meta_["last_units"].erase(meta_["last_units"].begin(),
                                      meta_["last_units"].end() - kMaxStoredReports);
        meta_["active_units"] = Json::array();
        refresh();
    }

    void refresh(bool notify = true) override {
        const auto status = meta_.value("online", false)
                                ? (!approvals_.empty() ? std::string("awaiting_approval")
                                                       : (close_on_exit_ ? std::string("closing")
                                                                         : std::string("running")))
                                : meta_.value("status", "stopped");
        meta_["revision"] = meta_.value("revision", uint64_t{}) + 1;
        meta_["updated_ms"] = now_ms();
        meta_["status"] = status;
        meta_["wave"] = wave_;
        meta_["changes"] = changes_;
        meta_["changes_count"] = std::max(changes_count_, changes_.size());
        meta_["seq"] = log_->seq();
        auto pending = approvals_.pending_array();
        cfg_.scrub(pending);
        meta_["pending_approvals"] = std::move(pending);
        atomic_json(cfg_.paths.swarm_meta(session_id_), meta_, true);
        if (notify) {
            emit({{"type", "state"},
                  {"session_id", session_id_},
                  {"name", name_},
                  {"status", status},
                  {"ts_ms", now_ms()},
                  {"snapshot", sanitize_swarm_public(meta_, &cfg_, 20, true)}});
        }
    }

    void pulse(const std::function<void()>& before_snapshot = {}) override {
        if (watching_) return;
        watching_ = true;
        struct Guard {
            bool& v;
            ~Guard() { v = false; }
        } guard{watching_};
        if (server_) server_->tick([this, &before_snapshot](const Json& req) {
            if (before_snapshot && req.at("op") == "snapshot") before_snapshot();
            return control(req);
        });
        if (!approvals_.empty()) {
            approvals_.expire_pending(
                approval_timeout_sec_, [this](const Json& ev) { emit(ev); }, [this] { refresh(); });
        }
        if (Clock::now() >= next_reap_) {
            next_reap_ = Clock::now() + std::chrono::milliseconds(100);
            plugins_.reap();
        }
    }

    void check() override {
        pulse();
        if (interrupted || terminating || stop_) throw Cancelled("interrupted");
    }

    void worker_event(const Json& event) override {
        if (event.value("type", "") == "file_mutation" && event.contains("payload") &&
            event.at("payload").is_object() && event.at("payload").contains("path") &&
            event.at("payload").at("path").is_string()) {
            record_change(event.at("payload").at("path").get<std::string>());
        }
        emit(event);
    }

    void close_pending(const std::string& actor) override {
        approvals_.close_actor(
            actor, *log_, [this](const Json& ev) { emit(ev); }, [this] { refresh(); });
    }

    Result execute_wave(const Json& units, bool keep_open, std::string controller,
                        std::string lease_hash, std::string task, std::string label) {
        pending_controller_ = std::move(controller);
        pending_lease_hash_ = std::move(lease_hash);
        pending_task_ = std::move(task);
        pending_label_ = std::move(label);

        Result res;
        std::exception_ptr err;
        try {
            res = scheduler_.spawn({{"units", units}}, {"board_" + new_id()});
        } catch (...) {
            err = std::current_exception();
        }

        approvals_.clear_all();
        if (err && !wave_started_) {
            // Validation failed before begin_wave(): zero metadata or log mutations occurred.
            server_.reset();
            std::rethrow_exception(err);
        }

        meta_["online"] = false;
        meta_["pid"] = 0;
        meta_.erase("pid_start_us");
        meta_["active_units"] = Json::array();
        meta_["pending_approvals"] = Json::array();
        meta_.erase("socket");

        if (close_on_exit_) {
            meta_["board_state"] = "closed";
            meta_["status"] = "closed";
            if (!meta_.value("controller", "").empty())
                meta_["last_controller"] = meta_.at("controller");
            meta_["controller"] = "";
            meta_["lease_token_hash"] = "";
        } else if (keep_open && !err && !interrupted && !terminating) {
            meta_["board_state"] = "running";
            meta_["status"] = "claimed";
        } else {
            meta_["board_state"] = "stopped";
            meta_["status"] = "stopped";
            if (!meta_.value("controller", "").empty())
                meta_["last_controller"] = meta_.at("controller");
            meta_["controller"] = "";
            meta_["lease_token_hash"] = "";
        }
        try {
            log_->append("board_state", {{"state", meta_.at("board_state")},
                                         {"status", meta_.at("status")},
                                         {"last_controller", meta_.value("last_controller", "")}});
        } catch (...) {
        }
        refresh(false);
        emit({{"type", "offline"}, {"session_id", session_id_}, {"status", meta_.at("status")}});
        server_.reset();
        if (err) std::rethrow_exception(err);
        return res;
    }
};

Paths discovered_board_paths(const Paths& base, const Json& row) {
    return Paths::from_space(base.home, row.at("_space").get<std::string>(),
                             row.value("root", ""));
}

Paths require_board_workspace(const Paths& base_paths, const Json& found) {
    auto discovered = discovered_board_paths(base_paths, found);
    if (!found.contains("root") || !found.at("root").is_string())
        throw Error("project directory moved or changed");
    const auto root = found.at("root").get<std::string>();
    if (root.empty()) throw Error("project directory moved or changed");
    std::error_code ec;
    if (!fs::is_directory(root, ec) || ec)
        throw Error("project directory moved or changed");
    try {
        Paths p(root);
        if (p.space != discovered.space)
            throw Error("project directory moved or changed");
        return p;
    } catch (const Error&) {
        throw;
    } catch (const std::exception&) {
        throw Error("project directory moved or changed");
    }
}

void signal_shutdown_if_online(const Paths& base_paths, const Json& row) {
    if (!row.value("online", false)) return;
    const auto sid = row.at("session_id").get<std::string>();
    const auto sock_str = row.value("socket", std::string{});
    if (!sock_str.empty()) {
        try {
            (void)rpc(fs::path(sock_str),
                      {{"op", "control"}, {"action", "shutdown"}, {"target_session_id", sid}},
                      1500);
            return;
        } catch (...) {
        }
    }
    const auto pid = row.value("pid", 0);
    const auto start_us = meta_start_us(row);
    if (!matches_board_process(pid, start_us)) return;
    try {
        auto lock_path = discovered_board_paths(base_paths, row).swarm_lock(sid);
        Fd fd(open(lock_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (!fd) return;
        struct stat st{};
        if (fstat(fd.get(), &st) < 0 || !S_ISREG(st.st_mode)) return;
        if (flock(fd.get(), LOCK_SH | LOCK_NB) == 0) return; // Runner already exited cleanly.
        if ((errno == EWOULDBLOCK || errno == EAGAIN) && matches_board_process(pid, start_us))
            kill(pid, SIGTERM);
    } catch (...) {
    }
}

Json stop_and_close_one(const Paths& base_paths, const Json& initial_row) {
    const auto sid = initial_row.at("session_id").get<std::string>();
    auto p = discovered_board_paths(base_paths, initial_row);
    p.init();
    const auto lock_path = p.swarm_lock(sid);
    const auto meta_path = p.swarm_meta(sid);

    Fd lock = lock_file(lock_path, LOCK_EX | LOCK_NB);
    if (!lock) {
        signal_shutdown_if_online(base_paths, initial_row);
        auto deadline = Clock::now() + std::chrono::milliseconds(4000);
        while (!lock && Clock::now() < deadline) {
            lock = lock_file(lock_path, LOCK_EX | LOCK_NB);
            if (lock) break;
            poll(nullptr, 0, 25);
        }
        if (!lock) {
            auto cur = load_json(meta_path);
            const auto pid = cur.value("pid", initial_row.value("pid", 0));
            const auto start_us = cur.contains("pid_start_us") ? meta_start_us(cur)
                                                               : meta_start_us(initial_row);
            if (matches_board_process(pid, start_us)) {
                kill(pid, SIGTERM);
                auto term_end = Clock::now() + std::chrono::milliseconds(3500);
                while (!lock && Clock::now() < term_end) {
                    lock = lock_file(lock_path, LOCK_EX | LOCK_NB);
                    if (lock) break;
                    poll(nullptr, 0, 25);
                }
                if (!lock && matches_board_process(pid, start_us)) {
                    kill(pid, SIGKILL);
                    auto kill_end = Clock::now() + std::chrono::milliseconds(1500);
                    while (!lock && Clock::now() < kill_end) {
                        lock = lock_file(lock_path, LOCK_EX | LOCK_NB);
                        if (lock) break;
                        poll(nullptr, 0, 25);
                    }
                }
            }
        }
        if (!lock) throw Error("timed out stopping active swarm board: " + sid);
    }

    auto meta = load_json(meta_path);
    if (meta.empty()) throw Error("swarm board disappeared: " + sid);
    const bool already_closed = meta.value("board_state", "") == "closed";
    unlink(p.swarm_socket(sid).c_str());
    if (!already_closed) {
        if (!meta.value("controller", "").empty())
            meta["last_controller"] = meta.at("controller");
        meta["board_state"] = "closed";
        meta["status"] = "closed";
        meta["online"] = false;
        meta["pid"] = 0;
        meta.erase("pid_start_us");
        meta["controller"] = "";
        meta["lease_token_hash"] = "";
        meta["active_units"] = Json::array();
        meta["pending_approvals"] = Json::array();
        meta.erase("socket");
        meta["revision"] = meta.value("revision", uint64_t{}) + 1;
        meta["updated_ms"] = now_ms();
        try {
            // The old checkout may now belong to a different project.
            Settings cfg(p, meta.value("permission_mode", "full"), /*global_only=*/true);
            Log log(cfg, sid, sid, p.sessions / (sid + ".jsonl"), true, RoleKind::Executor);
            ModelProfile empty, scratch;
            log.append("board_state",
                       {{"state", "closed"}, {"last_controller", meta.value("last_controller", "")}},
                       nullptr, &log_profile_or_empty(cfg, empty, scratch));
            meta["seq"] = log.seq();
        } catch (...) {
        }
        atomic_json(meta_path, meta, true);
    }
    auto scrubber = make_scrubber(base_paths, {});
    return sanitize_swarm_public(meta, scrubber.get(), 20, false);
}

struct PreparedResume {
    std::string sid;
    Fd lock;
    Json meta;
    Settings cfg;
};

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

} // namespace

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
