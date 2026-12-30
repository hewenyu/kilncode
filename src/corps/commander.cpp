#include "corps/commander.hpp"
#include "corps/session_lifecycle.hpp"
#include "protocol/protocol.hpp"
#include "tui/delivery.hpp"
#include "tui/screen.hpp"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <poll.h>

namespace kilncode {
namespace {
// Only a rejection of the first request can exclude an interactive input.
// A later failure must preserve the goal of any already executed tools.
struct RejectedInput : AuthenticationError {
    using AuthenticationError::AuthenticationError;
};

// Keep individual calls in the protocol and journal. Only the validated work, hooks,
// approval and worker lifetime are shared, exactly as for one explicit units array.
std::vector<Result> dispatch_wave(ToolDispatcher& tools, const Json& calls, const Json& schemas,
                                  size_t limit) {
    const std::string hint = "Send a single spawn_unit with a units array of independent tasks "
                             "within the slot limit, separately from other tools.";
    const auto reject = [&](const std::string& reason) {
        return std::vector<Result>(calls.size(), {reason + ". " + hint, "error"});
    };
    for (const auto& call : calls) {
        const auto& task = call.at("arguments");
        if (call.at("name") != "spawn_unit" || !task.is_object() || task.contains("units"))
            return reject("Mixed or nested calls not started");
    }
    if (calls.size() > limit)
        return reject("max_concurrent_units exceeded, limit " + std::to_string(limit));
    Json units = Json::array();
    std::vector<std::string> ids;
    for (const auto& call : calls) {
        units.push_back(call.at("arguments"));
        ids.push_back(call.at("id"));
    }
    auto result = tools.dispatch({{"name", "spawn_unit"}, {"arguments", {{"units", units}}}},
                                 schemas, std::move(ids));
    auto wave = Json::parse(result.content, nullptr, false);
    if (!wave.contains("wave") || !wave.contains("reports") || !wave.contains("messages") ||
        wave.at("reports").size() != calls.size()) {
        if (result.status == "error" && !result.changed)
            result.content = hint + " " + result.content;
        return std::vector<Result>(calls.size(), result);
    }
    std::vector<Result> results;
    for (const auto& member : wave.at("reports")) {
        Json report = {{"wave", wave.at("wave")}, {"wave_size", calls.size()},
                       {"reports", Json::array({member})}, {"messages", Json::array()}};
        for (const auto& message : wave.at("messages"))
            if (message.contains("from") && message.at("from") == member.at("name"))
                report["messages"].push_back(message);
        if (wave.contains("messages_omitted"))
            report["messages_omitted"] = wave.at("messages_omitted");
        bool changed = !member.value("changes", Json::array()).empty() ||
                       member.value("changes_count", 0) > 0;
        results.push_back(
            {encode_wave_report(report), member.value("ok", false) ? "ok" : "error", changed});
    }
    return results;
}

// Record the selection made at dispatch, even when a user switches models
// while workers run. An assignment alone is not proof that a worker started.
Json member_state(const Json& row, const std::string& status) {
    Json state = {{"status", status}};
    for (auto field : {"turn_id", "wave_index", "wave_size", "call_id", "actor", "name", "started",
                       "route_source", "profile", "provider", "model", "reasoning_level"})
        state[field] = row.at(field);
    return state;
}
} // namespace

void Corps::hook_note(const std::string& text) {
    log_->append("context_note", {{"source", "tool_hook"}, {"text", text}});
}

void Corps::worker_event(const Json& event) {
    if (event.at("type") == "file_mutation")
        changes_.insert(event.at("payload").at("path").get<std::string>());
    emit(event);
}

void Corps::begin_wave() {
    ++wave_;
    meta_["active_units"] = Json::array();
}

void Corps::assign_unit(const Json& row, const ModelProfile& route) {
    log_->append("subagent_spawn", row, nullptr, &route);
    active_units().push_back(row);
}

void Corps::start_unit(Json& row, const ModelProfile& route) {
    row["started"] = true;
    auto start = member_state(row, "running");
    log_->append("subagent_started", start, nullptr, &route);
    if (auto* view = SessionScreen::current()) {
        row["status"] = "running";
        view->refresh(true);
    } else if (!opt_.headless) render_unit(start);
}

void Corps::complete_unit(Json& row, Json& report, const ModelProfile& route) {
    const char* status = !row.at("started").get<bool>() ? "not_started"
                         : report.value("interrupted", false) ? "interrupted"
                         : report.value("ok", false) ? "done" : "error";
    row["finished_ms"] = now_ms();
    report.update(member_state(row, status));
    log_->append("subagent_result", report, nullptr, &route);
    apply_unit_report(row, report);
    if (auto* view = SessionScreen::current()) view->refresh(true);
    else if (!opt_.headless) render_unit(row);
    refresh();
}

void Corps::finish_wave() {
    // Only the settled rows belong in scrollback. Updates stayed in the pinned panel.
    if (SessionScreen::current() && !active_units().empty()) {
        std::cerr << "蜂群 · 第 " << wave_ << " 波  ·  " << unit_route(active_units().front()) << "\n";
        for (const auto& row : active_units()) render_unit(row);
    }
    for (auto& row : active_units()) meta_["last_units"].push_back(std::move(row));
    meta_["active_units"] = Json::array();
    if (!opt_.headless) render_wave_totals(meta_.at("last_units"));
    refresh();
}

void Corps::render_progress() {
    if (!is_headless()) render_units(active_units());
}

Json Corps::turn(std::string user, bool swarm, bool continuing, const Json* inbound) {
    if (!cfg_.configured()) throw Error("请先用 /provider 配置模型。");
    if (paused_) throw Error("paused; use /resume first");
    if (user.size() > 128 * 1024) throw Error("task exceeds 128 KiB");
    busy_ = true;
    telemetry_.reset_turn();
    outcome_ = WaveOutcome::Required;
    opt_.swarm = swarm;
    std::map<std::string, std::string> blocked;
    struct PendingWave {
        uint64_t response = 0;
        bool partial = false;
        size_t succeeded = 0;
    };
    std::map<std::string, PendingWave> unverified;
    uint64_t response = 0;
    TurnDelivery delivery;
    auto track = [&](const std::string& name, const Json& args, const std::string& status,
                     const std::string& id, const Json& details) {
        if (interactive_) delivery.record(name, args, status, details);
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
        if (!opt_.swarm || outcome_ == WaveOutcome::Succeeded) return;
        if (name == "spawn_unit") {
            auto report = Json::parse(details.value("content", ""), nullptr, false);
            if (!report.is_object() || !report.contains("wave") || !report.contains("reports"))
                return; // Validation or transport errors supply no results to verify.
            const auto& members = report.at("reports");
            auto& pending = unverified[report.at("wave").get<std::string>()];
            pending.response = response;
            // A successful sibling cannot satisfy /swarm for a partially failed or missing wave.
            if (status == "ok") {
                if (++pending.succeeded == report.value("wave_size", size_t{1}))
                    outcome_ = WaveOutcome::Succeeded;
            } else if (status == "unknown") {
                outcome_ = WaveOutcome::Incomplete;
            } else if (status == "error" && !members.empty()) {
                if (outcome_ != WaveOutcome::Incomplete) outcome_ = WaveOutcome::Failed;
            } else {
                return;
            }
            pending.partial |= std::any_of(members.begin(), members.end(),
                                           [](const Json& row) { return row.value("ok", false); });
        } else if (!unverified.empty() && status == "ok" &&
                   ((name == "read_file" && details.value("read_file", false)) ||
                    (name == "shell" && details.value("check_output", false)))) {
            auto wave = unverified.find(args.value("verify_wave", ""));
            // Older clients verified a single partial wave by inspecting a file.
            if (!args.contains("verify_wave") && name == "read_file" && unverified.size() == 1 &&
                unverified.begin()->second.partial)
                wave = unverified.begin();
            // A check issued alongside dispatch cannot have considered its result.
            if (wave != unverified.end() && wave->second.response != response) {
                unverified.erase(wave);
                if (unverified.empty()) outcome_ = WaveOutcome::Verified;
            }
        }
    };
    struct Done {
        bool& value;
        ~Done() {
            value = false;
            if (auto* view = SessionScreen::current()) view->end_turn();
        }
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
        if (inbound) {
            commit_mail(*inbound, turn_id_);
            inbox_.pop_front();
        }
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
            if (e.at("type") == "assistant_output") response = e.at("seq");
            if (e.at("type") == "tool_call") args[p.at("call_id")] = &p.at("arguments");
            if (e.at("type") == "tool_result" && args.contains(p.at("call_id").get<std::string>()))
                track(p.at("name"), *args.at(p.at("call_id")), p.at("status"), p.at("call_id"), p);
        }
    }
    if (auto* view = SessionScreen::current()) view->begin_turn();
    files_.turn_id = turn_id_;
    transition(CorpsState::Thinking);
    if (auto* view = SessionScreen::current(); view && opt_.swarm) view->refresh(true);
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
        // Every call in this response must match the definitions sent in this step.
        const auto schemas = tools_.schemas();
        log_->setup(tools_.instructions(), schemas);
        if (log_->compact(false, true) && !unit_.active())
            std::cerr << "  上下文已压缩，原始记录保留。\n";
        meta_["tool"] = "";
        telemetry_.reset_attempt();
        transition(CorpsState::Thinking);
        // A live model switch is for the next inference. Keep this response on its actual route.
        auto used = cfg_.active(role_);
        auto body = log_->request();
        const bool live = interactive_ && !opt_.swarm && isatty(STDOUT_FILENO);
        Terminal::Request waiting(live ? &*terminal_ : nullptr, [this](TaskAction action) {
            if (action == TaskAction::Exit) {
                stop_ = true;
                return;
            }
            if (!foreground_) throw Error("没有可分离的终端");
            meta_["headless"] = true;
            meta_["pid"] = getpid();
            try {
                refresh();
                foreground_->detach(opt_.id);
            } catch (...) {
                meta_["headless"] = false;
                meta_["pid"] = foreground_->pid();
                refresh();
                throw;
            }
            interactive_ = false;
            opt_.headless = true; // Keep RPC approvals and shutdown available.
        });
        int attempt = 1;
        bool output = false;
        auto delta = [&](std::string_view part) {
            if (live) {
                waiting.append(part);
                output = true;
            }
            if (!unit_.active())
                emit({{"type", "text_delta"}, {"actor", actor_}, {"turn_id", turn_id_},
                      {"attempt", attempt}, {"text", std::string(part)}});
        };
        auto before_commit = [&] {
            if (!live) return;
            // Paint the final packet before the signal handshake without
            // reading keys that belong to the next idle prompt.
            if (auto* screen = SessionScreen::current()) screen->refresh(true);
            if (foreground_) foreground_->sync_signals();
            // No more keyboard reads here. Enter after the last response
            // packet belongs to the next prompt, not the busy editor.
            check();
        };
        auto retry = [&](const Json& data) {
            before_commit();
            waiting.flush();
            log_->append("upstream_retry", data, nullptr, &used);
            ++attempt;
            telemetry_.reset_attempt();
            if (output) std::cerr << "\n  本次输出未完成，以上草稿已作废。";
            output = false;
            if (!unit_.active())
                std::cerr << "\n  " << used.name << " · " << data.at("attempt") << "/"
                          << cfg_.attempts << "  " << one_line(data.value("reason", "")) << "\n";
        };
        auto on_progress = [&](const StreamProgress& p) {
            const auto now = Clock::now();
            auto update_rate = [&] {
                if (!telemetry_.has_delta) return;
                double elapsed =
                    std::chrono::duration<double>(now - telemetry_.first_delta_at).count();
                if (elapsed < 0.05) return;
                double out_tok = static_cast<double>(
                    telemetry_.step_output_exact >= 0 ? telemetry_.step_output_exact
                                                      : telemetry_.step_output_est);
                double rate = std::round((out_tok / elapsed) * 10.0) / 10.0;
                if (std::isfinite(rate) && rate >= 0.0) telemetry_.tok_s = rate;
            };
            if (p.kind == StreamProgress::Kind::Phase) {
                bool changed =
                    telemetry_.phase != p.phase || telemetry_.tool_name != p.tool_name;
                telemetry_.phase = p.phase;
                telemetry_.tool_name = p.tool_name;
                if (p.phase != StreamPhase::Retrying) {
                    telemetry_.retry_attempt = 0;
                    telemetry_.retry_max = 0;
                    telemetry_.retry_sec = 0;
                    telemetry_.retry_reason.clear();
                }
                if (unit_.active() && changed) refresh(true);
            } else if (p.kind == StreamProgress::Kind::Delta) {
                if (!telemetry_.has_delta) {
                    telemetry_.has_delta = true;
                    telemetry_.first_delta_at = now;
                }
                int64_t est = p.delta_tokens_est > 0
                                  ? static_cast<int64_t>(p.delta_tokens_est)
                                  : static_cast<int64_t>((p.delta_bytes + 3) / 4);
                telemetry_.step_output_est += est;
                update_rate();
                if (unit_.active() &&
                    now - telemetry_.last_unit_emit >= std::chrono::seconds(1))
                    refresh(true);
            } else if (p.kind == StreamProgress::Kind::Usage) {
                bool updated = false;
                if (p.input_tokens > 0) {
                    telemetry_.live_input_tokens = p.input_tokens;
                    if (p.cached_tokens >= 0 && p.cached_tokens <= p.input_tokens) {
                        int pct = static_cast<int>(
                            (p.cached_tokens * 100 + p.input_tokens / 2) / p.input_tokens);
                        telemetry_.cache_pct = std::clamp(pct, 0, 100);
                        if (interactive_) {
                            cache_profile_ = used.name;
                            cache_rate_ = std::to_string(telemetry_.cache_pct) + "%";
                        }
                    }
                    if (!unit_.active()) {
                        meta_["context"] = {{"used", static_cast<uint64_t>(p.input_tokens)},
                                            {"resident_events", log_->events().size()},
                                            {"limit", used.context_limit},
                                            {"compact_ratio", used.compact_ratio}};
                    }
                    updated = true;
                }
                if (p.output_tokens >= 0) {
                    telemetry_.step_output_exact = p.output_tokens;
                    update_rate();
                    updated = true;
                }
                if (updated) {
                    if (unit_.active())
                        refresh(true);
                    else if (auto* screen = SessionScreen::current())
                        screen->refresh();
                }
            } else if (p.kind == StreamProgress::Kind::RetryWait) {
                bool phase_changed = telemetry_.phase != StreamPhase::Retrying;
                telemetry_.phase = StreamPhase::Retrying;
                telemetry_.retry_attempt = p.attempt;
                telemetry_.retry_max = p.max_attempts;
                int sec = p.remaining_ms > 0 ? (p.remaining_ms + 999) / 1000 : 0;
                bool sec_changed = sec != telemetry_.retry_sec;
                telemetry_.retry_sec = sec;
                telemetry_.retry_reason = one_line(cfg_.clean(p.reason), 120);
                if (unit_.active() &&
                    (phase_changed ||
                     (sec_changed &&
                      now - telemetry_.last_unit_emit >= std::chrono::seconds(1))))
                    refresh(true);
            }
        };
        auto pump = [&] {
            waiting.poll();
            check();
        };
        Json reply;
        try {
            reply = exchange_model(cfg_, used, body, pump, delta, retry, on_progress);
        } catch (const AuthenticationError& e) {
            if (interactive_ && !step && !continuing && !inbound) throw RejectedInput(e.what());
            throw;
        }
        before_commit();
        waiting.finish();
        {
            const auto& raw_usage = reply.at("usage");
            int64_t step_out = raw_usage.contains("output_tokens") &&
                                       raw_usage.at("output_tokens").is_number_integer()
                                   ? std::max<int64_t>(0, raw_usage.at("output_tokens").get<int64_t>())
                                   : (telemetry_.step_output_exact >= 0 ? telemetry_.step_output_exact
                                                                        : telemetry_.step_output_est);
            telemetry_.live_output_tokens += step_out;
            telemetry_.step_output_est = 0;
            telemetry_.step_output_exact = -1;
            telemetry_.retry_sec = 0;
        }
        auto msg = reply.value("text", "");
        auto& calls = reply.at("calls");
        const bool truncated = reply.value("truncated", false);
        const bool swarm_ok =
            !opt_.swarm || outcome_ == WaveOutcome::Succeeded || outcome_ == WaveOutcome::Verified;
        const bool swarm_rejected = calls.empty() && !swarm_ok;
        Json out_payload = {{"text", msg},
                            {"usage", reply.at("usage")},
                            {"final", calls.empty() && !swarm_rejected}};
        if (truncated) {
            out_payload["truncated"] = true;
            out_payload["stop_reason"] = reply.value("stop_reason", "max_output_tokens");
        }
        log_->append("assistant_output", std::move(out_payload),
                     reply.value("provider_opaque", Json(nullptr)), &used);
        response = log_->seq();
        {
            const auto& usage = log_->events().back().at("token_usage");
            const auto total = usage.at("input").get<int64_t>();
            const auto hits = usage.at("cached").get<int64_t>();
            const auto& raw = reply.at("usage");
            if (total > 0 && hits <= total && raw.contains("input_tokens") &&
                raw.contains("cache_read_input_tokens") && raw["cache_read_input_tokens"] >= 0) {
                telemetry_.cache_pct = static_cast<int>((hits * 100 + total / 2) / total);
                if (interactive_) {
                    cache_profile_ = used.name;
                    cache_rate_ = std::to_string(telemetry_.cache_pct) + "%";
                }
            } else if (interactive_) {
                cache_profile_ = used.name;
                cache_rate_.clear();
            }
        }
        if (unit_.active()) refresh(true);
        if (calls.empty()) {
            if (swarm_rejected)
                throw Error(outcome_ == WaveOutcome::Incomplete ? "incomplete wave; verify missing reports"
                                             : "swarm did not complete a successful wave");
            // A pipe cannot retract failed attempts or intermediate tool progress.
            if (!live && !unit_.active() && !opt_.headless)
                std::cout << printable(msg) << "\n" << std::flush;
            if (truncated && !unit_.active() && !opt_.headless)
                std::cerr << "\n  输出已达单次上限，可继续发送“继续”衔接。\n";
            meta_["summary"] = clip(msg, 2400);
            meta_["last_error"] = "";
            meta_["tool"] = "";
            telemetry_.live_input_tokens = -1;
            if (log_->compact(false) && !unit_.active())
                std::cerr << "  上下文已压缩，原始记录保留。\n";
            reply_pending(msg);
            meta_["unfinished"] = false;
            transition(CorpsState::Idle);
            if (interactive_) std::cerr << delivery.render(cfg_, changes_, cache_rate_);
            Json risks = Json::array();
            for (auto& [key, risk] : blocked) risks.push_back(risk);
            Json turn_result = {{"actor", actor_},     {"ok", blocked.empty()},
                                {"summary", clip(msg, 4000)}, {"changes", changes_},
                                {"risks", risks},      {"turn_id", turn_id_},
                                {"session", actor_}};
            if (truncated) turn_result["truncated"] = true;
            return turn_result;
        }
        const auto spawns = std::count_if(calls.begin(), calls.end(), [](const Json& call) {
            return call.at("name") == "spawn_unit";
        });
        const bool batch = !unit_.active() && spawns > 1;
        for (size_t i = 0; i < calls.size(); ++i) {
            const auto& call = calls.at(i);
            Json row = {{"call_id", call.at("id")}, {"name", call.at("name")},
                        {"arguments", call.at("arguments")}};
            if (batch && call.at("name") == "spawn_unit") row["wave_member"] = i + 1;
            log_->append("tool_call", std::move(row), nullptr, &used);
        }
        for (size_t i = 0; i < calls.size();) {
            check();
            const auto& call = calls.at(i);
            auto name = batch ? "spawn_unit" : call.value("name", "");
            const auto& args = call.at("arguments");
            meta_["tool"] = name;
            if (unit_.active())
                meta_["tool_path"] = args.contains("path") && args.at("path").is_string()
                                         ? args.at("path").get<std::string>() : "";
            transition(CorpsState::ToolRunning);
            auto* view = SessionScreen::current();
            std::string target;
            if (!unit_.active()) {
                for (auto field : {"path", "command", "to", "corps_id"})
                    if (!batch && args.contains(field) && args.at(field).is_string()) {
                        target = cfg_.clean(args.at(field).get<std::string>());
                        break;
                    }
                if (view) view->start_tool(name, target);
                else std::cerr << "  → " << printable(name)
                               << (target.empty() ? "" : " " + one_line(dump(target))) << "\n";
            }
            auto start = Clock::now();
            std::vector<Result> results;
            if (batch)
                results = dispatch_wave(tools_, calls, schemas, cfg_.slots);
            else
                results.push_back(tools_.dispatch(call, schemas));
            auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
            for (auto& result : results) {
                const auto& item = calls.at(i++);
                result.content = clip(cfg_.clean(result.content));
                result.details.update({{"call_id", item.at("id")},
                                       {"name", item.at("name")},
                                       {"status", result.status},
                                       {"content", result.content},
                                       {"duration_ms", elapsed},
                                       {"changed", result.changed}});
                log_->append("tool_result", result.details, nullptr, &used);
                remember_inline_reply(result.details);
                track(item.at("name"), item.at("arguments"), result.status, item.at("id"),
                      result.details);
                if (view) {
                    view->finish_tool(item.at("name"), target, result.details);
                    continue;
                }
                if (result.status == "ok" || unit_.active()) continue;
                if (batch && i > 1 && result.content == results.front().content) continue;
                // The terminal already rendered each member and the totals. Keep machine
                // reports in the journal and provider reply, but still show validation errors.
                if (!opt_.headless && name == "spawn_unit" &&
                    Json::parse(result.content, nullptr, false).contains("reports"))
                    continue;
                std::cerr << "    " << result.status << "  "
                          << printable(clip(result.content, 600)) << "\n";
            }
            // Commit every result of the completed wave before delivering cancellation.
            check();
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
    SessionScreen screen(meta_, interactive_);
    if (interactive_) {
        terminal_.emplace(opt_.id);
        terminal_->set_commands(slash_commands());
        terminal_->set_mentions(cfg_.paths.root, [this] {
            std::vector<std::string> peers;
            for (const auto& row : discover(cfg_.paths, true, /*reap=*/false))
                if (row.value("online", false) && row.at("corps_id") != opt_.id)
                    peers.push_back(row.at("corps_id").get<std::string>());
            return peers;
        });
        terminal_->set_route([this] { return dump(cfg_.routing()) + cfg_.mode(); });
        terminal_->set_status([this] {
            if (!cfg_.configured()) return std::string("/ 帮助  │  ? 快捷键");
            const auto& m = cfg_.profiles.at(cfg_.commander);
            auto used = std::min<uint64_t>(log_->tokens(), m.context_limit);
            auto percent = 100 * (m.context_limit - used) / m.context_limit;
            auto folder = cfg_.paths.root.filename().string();
            return printable(m.model) + (cfg_.commander_effort.empty() ? "" : " · " + cfg_.commander_effort) +
                   "  │  " + printable(folder.empty() ? "/" : folder) + "  │  上下文剩余 " +
                   std::to_string(percent) + "%  │  缓存 " +
                   (cache_profile_ == m.name && !cache_rate_.empty() ? cache_rate_ : "--") +
                   "  │  ? 快捷键";
        });
        terminal_->set_onboarding([this] {
            return !cfg_.configured() || !cfg_.missing_key(cfg_.profiles.at(cfg_.commander)).empty();
        });
        if (!SessionScreen::current()) render_welcome(meta_);
    } else {
        std::cerr << "  @" << opt_.id << "  " << cfg_.mode();
        if (cfg_.permission == PermissionMode::Full)
            std::cerr << " · 自动运行命令与写入文件，无系统沙箱";
        std::cerr << "\n";
    }
    bool first = true;
    bool retry = opt_.resume && meta_.value("unfinished", false);
    int code = 0;
    for (;;) {
        // A detached interactive session serves the current turn only.
        if (terminating || stop_ || (terminal_ && !interactive_)) break;
        turn_started_ = false;
        bool inbound_turn = false;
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
                if (terminal_ && (paused_ || !inbox_.empty())) terminal_->pause_queue();
                if (cfg_.configured() && !paused_ && !inbox_.empty()) {
                    inbound_turn = true;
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
                if (!cfg_.configured() || !cfg_.missing_key(cfg_.active(role_)).empty())
                    terminal_->pause_queue();
                if (!terminal_->take_queued(input)) {
                    auto state = terminal_->next(input, [this] {
                        pulse();
                        return terminating || stop_ || (cfg_.configured() && !paused_ && !inbox_.empty());
                    });
                    if (state == Input::Exit) break;
                    if (state == Input::Mail || input.empty()) continue;
                    if (input == "/quit" || input == "/exit" || input == "quit" ||
                        input == "exit" || input == "quit()" || input == "exit()")
                        break;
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
                if (!cfg_.configured()) {
                    std::cerr << "  尚未发送 · 按 Enter 配置提供商，↑ 找回输入\n";
                    continue;
                }
                // A local setup failure must not consume context or create a resumable turn.
                auto missing = cfg_.missing_key(cfg_.profiles.at(cfg_.commander));
                if (!missing.empty()) {
                    std::cerr << "  尚未发送 · 未设置 " << one_line(missing)
                              << "\n  /provider 配置密钥或切换提供商 · ↑ 找回输入\n";
                    continue;
                }
            }
            auto result = turn(input, swarm, continuing);
            if (!result.at("ok").get<bool>()) {
                if (terminal_) terminal_->pause_queue();
                if (!interactive_) code = 1;
            }
            if (!interactive_ && !opt_.headless) break;
            if (interactive_) std::cerr << "\n";
        } catch (const Halted& e) {
            if (interactive_ && !opt_.headless && !inbound_turn) {
                if (terminal_) terminal_->pause_queue();
                auto reason = cfg_.clean(e.what());
                close_pending(actor_);
                approvals_.clear_console();
                meta_["last_error"] = clip(reason, 600);
                meta_["tool"] = "";
                try {
                    if (turn_started_) log_->repair();
                    log_->append("corps_halted", {{"reason", reason}, {"attempts", cfg_.attempts}});
                    transition(CorpsState::Halted);
                } catch (...) {
                }
                std::cerr << "\n\033[1;31m  连续 " << cfg_.attempts << " 次请求失败已暂停  "
                          << printable(reason) << "\033[0m\n"
                          << "  可重新发送、切换 /model 或输入 /quit 退出\n";
                continue;
            }
            screen.leave();
            halt(cfg_.clean(e.what()));
            code = 3;
            break;
        } catch (const std::exception& e) {
            if (terminal_) terminal_->pause_queue();
            auto message = cfg_.clean(e.what());
            bool cancelled = interrupted || terminating;
            if (interactive_ && cancelled && !terminating && message == "interrupted")
                std::cerr << (stop_ ? "  任务已中止\n" : "  已中止 · 可以继续编辑下一条消息\n");
            else
                std::cerr << "kilncode: " << printable(message) << "\n";
            const bool rejected = dynamic_cast<const RejectedInput*>(&e);
            if (rejected)
                std::cerr << "  访问被拒绝 · /provider 更新密钥或更换提供商。"
                             "用 Ctrl+R 找回任务后再发送。\n";
            if (turn_started_) {
                close_pending(actor_);
                meta_["last_error"] = clip(message, 600);
                meta_["tool"] = "";
                meta_["unfinished"] = false;
                try {
                    log_->repair();
                    reply_pending("未完成。" + message);
                    refresh(false);
                    Json failure = {{"reason", message}, {"cancelled", cancelled}};
                    if (rejected) failure["input_rejected"] = true;
                    log_->append("turn_error", std::move(failure));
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
    screen.leave();
    if (interactive_ && !terminating && !code)
        std::cerr << "  已退出 · 继续会话请运行\n  kilncode resume " << opt_.id << "\n";
    return code;
}
}
