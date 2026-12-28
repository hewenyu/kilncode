#include "corps/commander.hpp"
#include "tui/terminal.hpp"
#include <algorithm>
#include <iostream>
#include <poll.h>
#include <sys/file.h>

namespace kilncode {
namespace {
std::string unit_file(const std::string& actor) {
    auto id = actor.substr(actor.find('/') + 1);
    std::replace(id.begin(), id.end(), '/', '-');
    return id + ".jsonl";
}

// A snapshot is an index. A turn can start or finish durably before the next refresh.
void reconcile_turn(Json& meta, const Json& events) {
    for (size_t i = meta.value("seq", size_t{}); i < events.size(); ++i) {
        const auto& event = events[i];
        const auto& type = event.at("type");
        const auto& p = event.at("payload");
        if (type == "user_input") {
            meta.update({{"turn_id", p.at("turn_id")},
                         {"task", clip(p.at("text").get<std::string>(), 800)},
                         {"label", p.value("label", "")}, {"swarm", p.value("swarm", false)},
                         {"summary", ""}, {"last_error", ""}, {"unfinished", true},
                         {"changes", Json::array()}, {"last_units", Json::array()}});
        } else if (type == "subagent_spawn" && p.contains("wave_index")) {
            meta["wave"] = p.at("wave_index");
        } else if (type == "file_mutation" && p.contains("path") && p.at("path").is_string()) {
            if (!meta.contains("changes") || !meta.at("changes").is_array())
                meta["changes"] = Json::array();
            auto path = p.at("path").get<std::string>();
            bool exists = false;
            for (const auto& c : meta.at("changes"))
                if (c.is_string() && c.get<std::string>() == path) {
                    exists = true;
                    break;
                }
            if (!exists) meta["changes"].push_back(std::move(path));
        } else if (type == "subagent_result") {
            if (p.contains("changes") && p.at("changes").is_array()) {
                if (!meta.contains("changes") || !meta.at("changes").is_array())
                    meta["changes"] = Json::array();
                for (const auto& c : p.at("changes")) {
                    if (!c.is_string()) continue;
                    auto path = c.get<std::string>();
                    bool exists = false;
                    for (const auto& cur : meta.at("changes"))
                        if (cur.is_string() && cur.get<std::string>() == path) {
                            exists = true;
                            break;
                        }
                    if (!exists) meta["changes"].push_back(std::move(path));
                }
            }
            if (!meta.contains("last_units") || !meta.at("last_units").is_array())
                meta["last_units"] = Json::array();
            Json unit_row = {{"actor", p.value("actor", "")},
                             {"name", p.value("name", "")},
                             {"status", p.value("ok", false) ? "done" : "error"},
                             {"changes", p.value("changes", Json::array())},
                             {"summary", clip(p.value("summary", ""), 400)}};
            bool replaced = false;
            for (auto& existing : meta["last_units"]) {
                if (existing.is_object() &&
                    existing.value("actor", "") == unit_row.value("actor", "")) {
                    existing.update(unit_row);
                    replaced = true;
                    break;
                }
            }
            if (!replaced) meta["last_units"].push_back(std::move(unit_row));
        } else if (type == "corps_halted") {
            meta.update({{"last_error", clip(p.value("reason", ""), 600)},
                         {"tool", ""},
                         {"status", "halted"}});
        } else if (type == "corps_msg_in" && p.contains("turn_id") && p.contains("through") &&
                   i + 1 < events.size() && events[i + 1].at("type") == "user_input" &&
                   events[i + 1].at("payload").at("turn_id") == p.at("turn_id")) {
            // Consuming an instruction commits with its user_input, not its snapshot.
            meta["mail_cursor"] =
                std::max(meta.value("mail_cursor", uint64_t{}), p.at("through").get<uint64_t>());
            if (p.at("from") != "operator") {
                bool exists = false;
                if (meta.contains("reply_pending") && meta.at("reply_pending").is_array()) {
                    for (const auto& rp : meta.at("reply_pending"))
                        if (rp.value("id", "") == p.value("id", "")) exists = true;
                }
                if (!exists)
                    meta["reply_pending"].push_back({{"id", p.at("id")},
                                                     {"to", p.at("from")},
                                                     {"turn_id", p.at("turn_id")}});
            }
        } else if (type == "corps_msg_in" && !p.contains("turn_id") && p.contains("through")) {
            meta["mail_cursor"] =
                std::max(meta.value("mail_cursor", uint64_t{}), p.at("through").get<uint64_t>());
            if (p.value("kind", "") == "instruction" && !p.contains("decision") &&
                p.value("from", "") != "operator") {
                bool exists = false;
                if (meta.contains("reply_pending") && meta.at("reply_pending").is_array()) {
                    for (const auto& rp : meta.at("reply_pending"))
                        if (rp.value("id", "") == p.value("id", "")) exists = true;
                }
                if (!exists)
                    meta["reply_pending"].push_back({{"id", p.at("id")},
                                                     {"to", p.at("from")},
                                                     {"turn_id", meta.value("turn_id", uint64_t{})}});
            }
        } else if (type == "context_note" && p.value("source", "") == "blackboard" &&
                   p.contains("through")) {
            meta["board_cursor"] =
                std::max(meta.value("board_cursor", uint64_t{}), p.at("through").get<uint64_t>());
        } else if (type == "corps_msg_out" && p.contains("in_reply_to") &&
                   meta.contains("reply_pending")) {
            auto& pending = meta.at("reply_pending");
            for (auto it = pending.begin(); it != pending.end(); ++it)
                if (it->at("id") == p.at("in_reply_to")) {
                    pending.erase(it);
                    break;
                }
            if (pending.empty()) meta.erase("reply_pending");
        } else if (type == "assistant_output") {
            // Older logs stored tool calls directly after their assistant event.
            bool followed_by_call = i + 1 < events.size() && events[i + 1].at("type") == "tool_call";
            if (!p.value("final", !followed_by_call && !p.value("text", "").empty())) continue;
            meta.update({{"summary", clip(p.value("text", ""), 2400)}, {"last_error", ""},
                         {"tool", ""}, {"unfinished", false}});
        } else if (type == "turn_error") {
            meta.update({{"last_error", clip(p.value("reason", ""), 600)},
                         {"tool", ""}, {"unfinished", false}});
        }
    }
}
}

Corps::Corps(Settings cfg, Options opt, Fd ownership, Unit unit)
    : cfg_(std::move(cfg)), opt_(std::move(opt)), unit_(std::move(unit)),
      role_(unit_.active() ? RoleKind::Executor : RoleKind::Commander),
      actor_(unit_.active() ? unit_.actor : opt_.id), ownership_(std::move(ownership)),
      files_(cfg_, actor_, opt_.session_id), plugins_(cfg_, unit_.channel),
      approvals_(cfg_, opt_.id, actor_, unit_.channel, terminal_approval_hooks(opt_.headless)),
      gate_(cfg_, files_, plugins_, opt_.id, actor_, approvals_), tools_(*this), scheduler_(*this) {
    interactive_ = !unit_.active() && !opt_.headless && opt_.prompt.empty() && isatty(STDIN_FILENO);
    auto& p = cfg_.paths;
    auto path = unit_.active() ? p.sessions / (opt_.id + ".sub") / unit_file(actor_)
                               : p.sessions / (opt_.id + ".jsonl");
    if (opt_.resume) {
        meta_ = load_json(p.meta(opt_.id));
        if (meta_.empty()) meta_ = find_corps(p, opt_.id, true);
        if (meta_.empty() || meta_.value("session_id", "") != opt_.session_id)
            throw Error("session changed before resume: " + opt_.id);
        // Legacy sessions have no trusted key for old journal rows.
        if (opt_.session_id.empty()) files_.session_id = opt_.session_id = new_id();
    } else
        meta_ = Json::object();
    plugins_.reload();
    log_ = std::make_unique<Log>(cfg_, opt_.id, actor_, path, opt_.resume, role_);
    files_.pump = [this] { check(); };
    files_.mutation = [this](const Json& change) { record_change(change); };
    if (!unit_.active()) {
        resume_reply_dedup_ = opt_.resume;
        server_ = std::make_unique<Server>(p.socket(opt_.id));
        if (opt_.resume) reconcile_turn(meta_, log_->events());
        wave_ = meta_.value("wave", uint64_t{});
        board_cursor_ = meta_.value("board_cursor", uint64_t{});
        mail_read_ = mail_cursor_ = meta_.value("mail_cursor", uint64_t{});
        for (const auto& file : meta_.value("changes", Json::array()))
            changes_.insert(file.get<std::string>());
        meta_.update(
            {{"pid", getpid()},
             {"online", true},
             {"corps_id", opt_.id},
             {"session_id", opt_.session_id},
             {"root", p.root.string()},
             {"socket", p.socket(opt_.id).string()},
             {"permission_mode", cfg_.mode()},
             {"max_concurrent_units", cfg_.slots},
             {"headless", opt_.headless},
             {"active_units", Json::array()},
             {"pending_approvals", Json::array()},
             {"candidates",
              {{"commander", cfg_.choices("commander")}, {"executor", cfg_.choices("executor")}}}});
        if (!meta_.contains("last_units")) meta_["last_units"] = Json::array();
        if (!meta_.contains("territory")) meta_["territory"] = Json::array();
        if (!meta_.contains("label")) meta_["label"] = "";
    }
    log_->publish = [this](const Json& e) { emit(e); };
    if (opt_.resume) log_->repair();
    log_->append("session_meta", {{"kind", opt_.resume ? "resume" : "open"},
                                  {"schema", 1},
                                  {"session_id", opt_.session_id},
                                  {"root", p.root.string()},
                                  {"permission_mode", cfg_.mode()},
                                  {"role", unit_.active() ? "executor" : "commander"},
                                  {"label", meta_.value("label", "")},
                                  {"routing", cfg_.routing()}});
    refresh(false);
}

Json Corps::turn(std::string user, bool swarm, bool continuing) {
    if (paused_) throw Error("paused; use /resume first");
    if (user.size() > 128 * 1024) throw Error("task exceeds 128 KiB");
    busy_ = true;
    swarmed_ = false;
    incomplete_wave_ = false;
    failed_wave_ = false;
    verified_wave_ = false;
    opt_.swarm = swarm;
    std::map<std::string, std::string> blocked;
    auto track = [&](const std::string& name, const Json& args, const std::string& status,
                     const std::string& id, const std::string& content) {
        auto path = args.is_object() && args.contains("path") ? dump(args.at("path")) : "";
        // Only a retry of the same plugin action or shell command resolves its failure.
        // Don't expose arbitrary arguments in the report; point to the failing call in the log.
        bool plugin = plugins_.find(name) != nullptr;
        std::string key;
        if (name == "shell") {
            auto cmd = args.is_object() && args.contains("command") && args.at("command").is_string()
                           ? trim(args.at("command").get<std::string>())
                           : dump(args);
            key = "shell " + one_line(cmd, 80) + " [" + sha256(cmd).substr(0, 12) + "]";
        } else {
            key = name + " " + (plugin ? dump(args) : path);
        }
        if (status == "ok")
            blocked.erase(key);
        else if (plugin || status == "denied" || name == "edit_file" || name == "shell")
            blocked[key] = plugin ? name + " (" + id + "): " + status
                           : name == "shell" ? "shell (" + id + "): " + status + " [" +
                                                   sha256(args.is_object() && args.contains("command") &&
                                                                  args.at("command").is_string()
                                                              ? trim(args.at("command").get<std::string>())
                                                              : dump(args))
                                                       .substr(0, 12) +
                                                   "]"
                                             : key;
        if (name == "spawn_unit") {
            if (status == "ok") {
                swarmed_ = true;
                incomplete_wave_ = false;
                failed_wave_ = false;
                verified_wave_ = false;
            } else if (status == "unknown") {
                incomplete_wave_ = true;
                verified_wave_ = false;
            } else if (status == "error") {
                auto parsed = Json::parse(content, nullptr, false);
                if (parsed.is_object() && parsed.contains("reports") &&
                    parsed.at("reports").is_array() && !parsed.at("reports").empty()) {
                    failed_wave_ = true;
                    verified_wave_ = false;
                }
            }
        } else if ((incomplete_wave_ || failed_wave_) && status == "ok") {
            verified_wave_ = true;
        }
    };
    struct Done {
        bool& value;
        ~Done() { value = false; }
    } done{busy_};
    user = cfg_.clean(trim(user));
    if (!continuing) {
        if (user.empty()) throw Error("empty task");
        changes_.clear();
        turn_id_ = unit_.active() ? unit_.turn_id : log_->seq() + 1;
        meta_.update({{"task", clip(user, 800)},
                      {"summary", ""},
                      {"last_error", ""},
                      {"turn_id", turn_id_},
                      {"last_units", Json::array()},
                      {"unfinished", true},
                      {"swarm", swarm}});
        if (meta_.value("label", "").empty()) meta_["label"] = short_label(user);
        log_->append("user_input", {{"text", user},
                                    {"turn_id", turn_id_},
                                    {"label", meta_.at("label")},
                                    {"swarm", swarm}});
        turn_started_ = true;
    } else {
        meta_["unfinished"] = true;
        turn_started_ = true;
        turn_id_ = meta_.value("turn_id", log_->seq());
        // Reconstruct completed work from the log, even across compaction or a stale snapshot.
        std::map<std::string, const Json*> args;
        for (const auto& e : log_->events()) {
            if (e.at("seq") < turn_id_) continue;
            const auto& p = e.at("payload");
            if (e.at("type") == "tool_call") args[p.at("call_id")] = &p.at("arguments");
            if (e.at("type") == "tool_result" && args.contains(p.at("call_id").get<std::string>()))
                track(p.at("name"), *args.at(p.at("call_id")), p.at("status"), p.at("call_id"),
                      p.value("content", ""));
        }
    }
    files_.turn_id = turn_id_;
    transition(CorpsState::Thinking);
    if (!unit_.active())
        while (!inbox_.empty()) {
            check();
            receive(false);
        }
    for (int step = 0; step < opt_.steps; ++step) {
        check();
        sync_board();
        auto note = tools_.hooks("pre_turn", {{"task", meta_.value("task", "")}, {"step", step + 1}});
        if (!note.empty()) log_->append("context_note", {{"source", "pre_turn"}, {"text", note}});
        log_->setup(tools_.instructions(), tools_.schemas());
        if (log_->compact(false, true) && !unit_.active())
            std::cerr << "  上下文已压缩，原始记录保留。\n";
        meta_["tool"] = "";
        transition(CorpsState::Thinking);
        // A live model switch is for the next inference. Keep this response on its actual route.
        auto used = cfg_.active(role_);
        auto body = log_->request();
        const bool live = interactive_ && !opt_.swarm && isatty(STDOUT_FILENO);
        int attempt = 1;
        bool output = false;
        auto delta = [&](std::string_view part) {
            if (live) {
                std::cout << printable(part) << std::flush;
                output = true;
            }
            if (!unit_.active())
                emit({{"type", "text_delta"}, {"actor", actor_}, {"turn_id", turn_id_},
                      {"attempt", attempt}, {"text", std::string(part)}});
        };
        auto retry = [&](const Json& data) {
            log_->append("upstream_retry", data, nullptr, &used);
            ++attempt;
            if (output) std::cerr << "\n  本次输出未完成，以上草稿已作废。";
            output = false;
            if (!unit_.active())
                std::cerr << "\n  " << used.name << " · " << data.at("attempt") << "/"
                          << cfg_.attempts << "  " << one_line(data.value("reason", "")) << "\n";
        };
        auto reply = exchange_model(cfg_, used, body, [this] { check(); }, delta, retry);
        auto msg = reply.value("text", "");
        if (output) std::cout << "\n" << std::flush;
        auto& calls = reply.at("calls");
        const bool swarm_ok =
            !opt_.swarm || swarmed_ || ((incomplete_wave_ || failed_wave_) && verified_wave_);
        const bool swarm_rejected = calls.empty() && !swarm_ok;
        log_->append("assistant_output",
                     {{"text", msg},
                      {"usage", reply.at("usage")},
                      {"final", calls.empty() && !swarm_rejected}},
                     reply.value("provider_opaque", Json(nullptr)), &used);
        if (calls.empty()) {
            if (swarm_rejected)
                throw Error(incomplete_wave_ ? "incomplete wave; verify missing reports"
                                             : "swarm did not complete a successful wave");
            // A pipe cannot retract failed attempts or intermediate tool progress.
            if (!live && !unit_.active() && !opt_.headless)
                std::cout << printable(msg) << "\n" << std::flush;
            meta_["summary"] = clip(msg, 2400);
            meta_["last_error"] = "";
            meta_["tool"] = "";
            if (log_->compact(false) && !unit_.active())
                std::cerr << "  上下文已压缩，原始记录保留。\n";
            reply_pending(msg);
            meta_["unfinished"] = false;
            transition(CorpsState::Idle);
            Json risks = Json::array();
            for (auto& [key, risk] : blocked) risks.push_back(risk);
            return {{"actor", actor_},     {"ok", blocked.empty()}, {"summary", clip(msg, 4000)},
                    {"changes", changes_}, {"risks", risks},         {"turn_id", turn_id_},
                    {"session", actor_}};
        }
        for (auto& call : calls)
            log_->append("tool_call",
                         {{"call_id", call.at("id")},
                          {"name", call.at("name")},
                          {"arguments", call.at("arguments")}},
                         nullptr, &used);
        for (const auto& call : calls) {
            check();
            auto name = call.value("name", "");
            const auto& args = call.at("arguments");
            meta_["tool"] = name;
            transition(CorpsState::ToolRunning);
            if (!unit_.active()) {
                std::cerr << "  → " << printable(name);
                for (auto field : {"path", "command", "to", "corps_id"})
                    if (args.contains(field)) std::cerr << " " << one_line(dump(args.at(field)));
                std::cerr << "\n";
            }
            auto start = Clock::now();
            auto result = tools_.dispatch(call);
            result.content = clip(cfg_.clean(result.content));
            auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
            result.details.update({{"call_id", call.at("id")},
                                   {"name", name},
                                   {"status", result.status},
                                   {"content", result.content},
                                   {"duration_ms", elapsed},
                                   {"changed", result.changed}});
            log_->append("tool_result", result.details, nullptr, &used);
            track(name, args, result.status, call.at("id"), result.content);
            // Deliver cancellation only after a committed write is in the tool result.
            check();
            if (result.status != "ok" && !unit_.active())
                std::cerr << "    " << result.status << "  " << printable(clip(result.content, 600))
                          << "\n";
        }
        if (!unit_.active()) {
            gather_mail();
            while (!inbox_.empty()) {
                check();
                receive(false);
            }
        }
    }
    throw Error("max_turns reached; check the recorded results before continuing");
}

void Corps::halt(const std::string& reason) {
    close_pending(actor_);
    approvals_.clear_console();
    meta_["last_error"] = reason;
    meta_["tool"] = "";
    if (!unit_.active()) {
        log_->append("corps_halted", {{"reason", reason}, {"attempts", cfg_.attempts}});
        transition(CorpsState::Halted);
        std::cerr << "\n\033[1;31m  HALTED  " << actor_ << "  " << printable(reason) << "\033[0m\n"
                  << "  kilncode resume " << actor_ << "\n";
    }
}

int Corps::run() {
    if (unit_.active()) {
        Json result;
        try {
            result = turn(unit_.task);
        } catch (const std::exception& e) {
            auto reason = cfg_.clean(e.what());
            try {
                log_->append("unit_error", {{"reason", reason}});
            } catch (...) {
            }
            result = {{"actor", actor_},
                      {"ok", false},
                      {"summary", reason},
                      {"changes", changes_},
                      {"risks", Json::array({reason})},
                      {"upstream_failed", dynamic_cast<const Halted*>(&e) != nullptr}};
        }
        auto route = cfg_.active(RoleKind::Executor);
        result["name"] = unit_.name;
        result["profile"] = route.name;
        result["reasoning_level"] = route.level();
        try {
            log_->append("subagent_result", result);
        } catch (...) {
            return 1;
        }
        // The report carries task success. Exit status signals delivery failure.
        return 0;
    }
    std::unique_ptr<Terminal> terminal;
    if (interactive_) {
        terminal = std::make_unique<Terminal>(opt_.id);
        render_status(meta_, true);
    }
    std::cerr << "  @" << opt_.id << "  " << cfg_.mode();
    if (cfg_.permission == PermissionMode::Full)
        std::cerr << " · 自动运行命令与写入文件，无系统沙箱";
    std::cerr << "\n";
    bool first = true;
    bool retry = opt_.resume && meta_.value("unfinished", false);
    int code = 0;
    for (;;) {
        if (terminating || stop_) break;
        turn_started_ = false;
        try {
            interrupted = 0;
            std::string input;
            bool swarm = false, continuing = false;
            if (first) {
                first = false;
                input = opt_.prompt;
                swarm = opt_.swarm;
                if (retry && input.empty()) {
                    continuing = true;
                    swarm = meta_.value("swarm", false);
                }
                if (opt_.resume) {
                    if (!continuing) {
                        reply_pending(retry || !meta_.value("last_error", "").empty()
                                          ? "原协作任务已中断。" : meta_.value("summary", ""));
                        if (!meta_.contains("reply_pending")) resume_reply_dedup_ = false;
                    } else if (!meta_.contains("reply_pending")) {
                        resume_reply_dedup_ = false;
                    }
                    sync_board();
                    gather_mail();
                }
            }
            if (input.empty() && !continuing) {
                pulse();
                if (!paused_ && !inbox_.empty()) {
                    receive(true);
                    if (!interactive_ && !opt_.headless && inbox_.empty()) break;
                    continue;
                }
                if (opt_.headless) {
                    if (interrupted || terminating) break;
                    poll(nullptr, 0, 40);
                    continue;
                }
                if (!interactive_) break;
                auto state = terminal->next(input, [this] {
                    pulse();
                    return terminating || stop_ || (!paused_ && !inbox_.empty());
                });
                if (state == Input::Exit) break;
                if (state == Input::Mail || input.empty()) continue;
                if (input == "/quit" || input == "/exit") break;
                if (input == "/swarm" || (input.starts_with("/swarm") &&
                                          std::isspace(static_cast<unsigned char>(input[6])))) {
                    auto goal = trim(input.substr(6));
                    if (goal.empty()) {
                        std::cerr << "kilncode: swarm requires a goal\n";
                        continue;
                    }
                    input = goal;
                    swarm = true;
                } else {
                    try {
                        if (command(input)) continue;
                    } catch (const std::exception& e) {
                        std::cerr << "kilncode: " << printable(cfg_.clean(e.what())) << "\n";
                        continue;
                    }
                }
            }
            auto result = turn(input, swarm, continuing);
            if (!result.at("ok").get<bool>() && !interactive_) code = 1;
            if (!interactive_ && !opt_.headless) break;
            if (interactive_) render_status(meta_);
        } catch (const Halted& e) {
            halt(cfg_.clean(e.what()));
            code = 3;
            break;
        } catch (const std::exception& e) {
            auto message = cfg_.clean(e.what());
            bool cancelled = interrupted || terminating;
            std::cerr << "kilncode: " << printable(message) << "\n";
            if (turn_started_) {
                close_pending(actor_);
                meta_["last_error"] = clip(message, 600);
                meta_["tool"] = "";
                meta_["unfinished"] = false;
                try {
                    log_->repair();
                    reply_pending("未完成。" + message);
                    refresh(false);
                    log_->append("turn_error", {{"reason", message}, {"cancelled", cancelled}});
                } catch (...) {
                }
                transition(CorpsState::Idle);
            } else {
                close_pending(actor_);
                if (interactive_ || opt_.headless) poll(nullptr, 0, 200);
            }
            if (!interactive_ && !opt_.headless) {
                code = cancelled ? 130 : 1;
                break;
            }
        }
    }
    finish();
    return code;
}

int start(Settings cfg, Options options) {
    cfg.paths.init();
    auto guard = lock_file(cfg.paths.home / "workspaces" / ".names.lock", LOCK_EX);
    if (options.id.empty()) options.id = next_id(cfg.paths);
    check_id(options.id);
    if (!options.resume) {
        options.session_id = new_id();
        for (auto& row : discover(cfg.paths)) {
            if (row.at("corps_id") == options.id)
                throw Error("corps ID already assigned; use kilncode resume " + options.id);
        }
    }
    Fd ownership;
    for (int attempt = 0; attempt < 5; ++attempt) {
        ownership = lock_file(cfg.paths.run / (options.id + ".lock"), LOCK_EX | LOCK_NB);
        if (ownership) break;
        poll(nullptr, 0, 15);
    }
    if (!ownership) throw Error("corps already online: " + options.id);
    Corps leader(std::move(cfg), std::move(options), std::move(ownership));
    guard = Fd();
    return leader.run();
}
}
