#include "swarm/swarm_board_internal.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>

namespace kilncode {

void SwarmBoardRunner::emit(const Json& event) {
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

void SwarmBoardRunner::record_change(const std::string& path) {
    if (path.empty() || changes_.contains(path)) return;
    if (changes_.size() < kMaxStoredChanges) {
        changes_.insert(path);
        ++changes_count_;
        if (changes_count_ < changes_.size()) changes_count_ = changes_.size();
        return;
    }
    if (overflow_changes_.insert(path).second) ++changes_count_;
}

Json SwarmBoardRunner::control(const Json& req) {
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

SwarmBoardRunner::SwarmBoardRunner(Settings cfg, Json meta, Fd lock, int approval_timeout_sec)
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

void SwarmBoardRunner::begin_wave() {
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

void SwarmBoardRunner::assign_unit(const Json& row, const ModelProfile& route) {
    log_->append("subagent_spawn", row, nullptr, &route);
    active_units().push_back(row);
}

void SwarmBoardRunner::start_unit(Json& row, const ModelProfile& route) {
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

void SwarmBoardRunner::complete_unit(Json& row, Json& report, const ModelProfile& route) {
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
            if (seen_row.insert(path).second && capped_changes.size() < kMaxBoardRowChanges)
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

void SwarmBoardRunner::finish_wave() {
    if (!meta_.contains("last_units") || !meta_.at("last_units").is_array())
        meta_["last_units"] = Json::array();
    for (auto& row : active_units()) meta_["last_units"].push_back(std::move(row));
    if (meta_["last_units"].size() > kMaxStoredReports)
        meta_["last_units"].erase(meta_["last_units"].begin(),
                                  meta_["last_units"].end() - kMaxStoredReports);
    meta_["active_units"] = Json::array();
    refresh();
}

void SwarmBoardRunner::refresh(bool notify) {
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

void SwarmBoardRunner::pulse(const std::function<void()>& before_snapshot) {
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

void SwarmBoardRunner::check() {
    pulse();
    if (interrupted || terminating || stop_) throw Cancelled("interrupted");
}

void SwarmBoardRunner::worker_event(const Json& event) {
    if (event.value("type", "") == "file_mutation" && event.contains("payload") &&
        event.at("payload").is_object() && event.at("payload").contains("path") &&
        event.at("payload").at("path").is_string()) {
        record_change(event.at("payload").at("path").get<std::string>());
    }
    emit(event);
}

void SwarmBoardRunner::close_pending(const std::string& actor) {
    approvals_.close_actor(
        actor, *log_, [this](const Json& ev) { emit(ev); }, [this] { refresh(); });
}

Result SwarmBoardRunner::execute_wave(const Json& units, bool keep_open, std::string controller,
                                      std::string lease_hash, std::string task,
                                      std::string label) {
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

} // namespace kilncode
