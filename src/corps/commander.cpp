#include "corps/commander.hpp"
#include "corps/session_lifecycle.hpp"
#include "protocol/protocol.hpp"
#include "tui/delivery.hpp"
#include "tui/screen.hpp"
#include <algorithm>
#include <cctype>
#include <iostream>
#include <poll.h>

namespace kilncode {
namespace {
// Only a rejection of the first request can exclude an interactive input.
// A later failure must preserve the goal of any already executed tools.
struct RejectedInput : AuthenticationError {
    using AuthenticationError::AuthenticationError;
};

// Record the selection made at dispatch, even when a user switches models
// while workers run. An assignment alone is not proof that a worker started.
Json member_state(const Json& row, const std::string& status) {
    Json state = {{"status", status}};
    for (auto field : {"turn_id", "wave_index", "wave_size", "call_id", "actor", "name", "started",
                       "route_source", "profile", "provider", "model", "reasoning_level"})
        state[field] = row.at(field);
    return state;
}

struct ParsedShell {
    std::vector<std::vector<std::string>> segments;
    bool has_pipe = false;
};

ParsedShell parse_shell_segments(std::string_view cmd) {
    ParsedShell out;
    std::vector<std::string> seg;
    std::string tok;
    bool in_s = false, in_d = false, esc = false;
    auto push_tok = [&] {
        if (!tok.empty()) {
            seg.push_back(std::move(tok));
            tok.clear();
        }
    };
    auto push_seg = [&] {
        push_tok();
        size_t s = 0;
        while (s < seg.size()) {
            auto eq = seg[s].find('=');
            if (eq == std::string::npos || eq == 0 ||
                !(std::isalpha(static_cast<unsigned char>(seg[s][0])) || seg[s][0] == '_'))
                break;
            bool ok = true;
            for (size_t k = 0; k < eq; ++k)
                if (!(std::isalnum(static_cast<unsigned char>(seg[s][k])) || seg[s][k] == '_'))
                    ok = false;
            if (!ok) break;
            ++s;
        }
        if (s < seg.size()) {
            if (s) seg.erase(seg.begin(), seg.begin() + static_cast<std::ptrdiff_t>(s));
            out.segments.push_back(std::move(seg));
        }
        seg.clear();
    };
    for (size_t i = 0; i < cmd.size(); ++i) {
        char c = cmd[i];
        if (esc) { tok.push_back(c); esc = false; continue; }
        if (in_s) { if (c == '\'') in_s = false; else tok.push_back(c); continue; }
        if (in_d) {
            if (c == '\\') esc = true;
            else if (c == '"') in_d = false;
            else tok.push_back(c);
            continue;
        }
        if (c == '\\') { esc = true; continue; }
        if (c == '\'') { in_s = true; continue; }
        if (c == '"') { in_d = true; continue; }
        if (c == ';' || c == '\n') { push_seg(); continue; }
        if (c == '&' && i + 1 < cmd.size() && cmd[i + 1] == '&') { push_seg(); ++i; continue; }
        if (c == '|') {
            if (i + 1 < cmd.size() && cmd[i + 1] == '|') ++i;
            else out.has_pipe = true;
            push_seg();
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) { push_tok(); continue; }
        tok.push_back(c);
    }
    push_seg();
    return out;
}

std::string_view basename_of(std::string_view tok) {
    auto slash = tok.rfind('/');
    return slash == std::string_view::npos ? tok : tok.substr(slash + 1);
}

bool tokens_match_test_runner(const std::vector<std::string>& toks, size_t off = 0) {
    if (off >= toks.size()) return false;
    for (size_t i = off + 1; i < toks.size(); ++i)
        if (toks[i] == "--help" || toks[i] == "--version" || toks[i] == "--dry-run" ||
            toks[i] == "--collect-only")
            return false;
    const auto bin = basename_of(toks[off]);
    for (std::string_view direct :
         {"pytest", "py.test", "ctest", "vitest", "jest", "mocha", "phpunit", "rspec",
          "nosetests", "tox", "nox", "mypy", "flake8", "eslint", "tsc"})
        if (bin == direct) return true;
    if (off + 1 >= toks.size()) return false;
    const auto& a1 = toks[off + 1];
    if (bin == "ruff") return a1 == "check";
    if (bin == "python" || bin == "python3" || bin == "pypy3") {
        if (a1 == "-m" && off + 2 < toks.size())
            return toks[off + 2] == "unittest" || toks[off + 2] == "pytest" ||
                   toks[off + 2] == "py_compile";
        return a1.starts_with("tests/") && a1.ends_with(".py");
    }
    if (bin == "uv" && a1 == "run") return tokens_match_test_runner(toks, off + 2);
    if (bin == "npx") return tokens_match_test_runner(toks, off + 1);
    if (bin == "cargo") return a1 == "test" || a1 == "check" || a1 == "clippy";
    if (bin == "go") return a1 == "test" || a1 == "vet";
    if (bin == "npm" || bin == "pnpm" || bin == "yarn" || bin == "bun") {
        if (a1 == "test" || a1 == "check" || a1 == "lint" || a1 == "typecheck") return true;
        return a1 == "run" && off + 2 < toks.size() &&
               (toks[off + 2] == "test" || toks[off + 2] == "check" ||
                toks[off + 2] == "lint" || toks[off + 2] == "typecheck");
    }
    if (bin == "make") return a1 == "test" || a1 == "check";
    if (bin == "node")
        return a1 == "--test" || a1 == "tools/verify-v1.mjs" || a1 == "npm/test-launcher.mjs";
    if (bin == "sh" || bin == "bash") return a1 == "tools/ctest.sh";
    return false;
}

bool is_test_runner_command(std::string_view cmd, bool* out_piped = nullptr) {
    auto parsed = parse_shell_segments(cmd);
    if (out_piped) *out_piped = parsed.has_pipe;
    return std::any_of(parsed.segments.begin(), parsed.segments.end(),
                       [](const auto& seg) { return tokens_match_test_runner(seg); });
}

bool output_shows_test_failure(std::string_view content) {
    return content.find("FAILED (") != std::string_view::npos ||
           content.find("FAILURES!") != std::string_view::npos ||
           content.find("=== FAILURES ===") != std::string_view::npos ||
           content.find("AssertionError:") != std::string_view::npos ||
           content.find("\nFAIL\t") != std::string_view::npos;
}

bool is_readonly_search_diff_command(std::string_view cmd) {
    auto parsed = parse_shell_segments(cmd);
    if (parsed.segments.empty()) return false;
    bool has_search = false;
    for (const auto& toks : parsed.segments) {
        if (toks.empty()) return false;
        for (const auto& t : toks)
            if (t != "2>&1" && t != "1>&2" && t != "2>/dev/null" &&
                t.find('>') != std::string::npos)
                return false;
        const auto bin = basename_of(toks[0]);
        if (bin == "rg" || bin == "grep" || bin == "egrep" || bin == "fgrep" || bin == "diff") {
            has_search = true;
            continue;
        }
        if (bin == "git" && toks.size() >= 2 &&
            (toks[1] == "grep" ||
             (toks[1] == "diff" &&
              std::any_of(toks.begin() + 2, toks.end(), [](const std::string& f) {
                  return f == "--check" || f == "--quiet" || f == "--exit-code";
              })))) {
            has_search = true;
            continue;
        }
        if (parsed.has_pipe && (bin == "head" || bin == "tail" || bin == "wc" || bin == "sort" ||
                                bin == "uniq" || bin == "cat"))
            continue;
        return false;
    }
    return has_search;
}

bool is_exit_code_1(std::string_view content) {
    return content == "exit 1" || content.starts_with("exit 1\n");
}

bool is_process_exit_error(std::string_view content) {
    return content.starts_with("exit ");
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
    telemetry_.active = true;
    telemetry_.turn_started = Clock::now();
    outcome_ = WaveOutcome::Required;
    opt_.swarm = swarm;
    struct BlockedEntry {
        std::string risk;
        std::string tool;
        std::string status;
        std::set<std::string> paths;
        bool is_test_runner = false;
        bool process_exit = false;
        uint64_t step_response = 0;
    };
    std::map<std::string, BlockedEntry> blocked;
    struct PendingWave {
        uint64_t response = 0;
        bool partial = false;
        size_t succeeded = 0;
    };
    std::map<std::string, PendingWave> unverified;
    uint64_t response = 0;
    auto track = [&](const std::string& name, const Json& args, const std::string& status,
                     const std::string& id, const Json& details) {
        if (!unit_.active()) delivery_.record(name, args, status, details);
        auto path = args.is_object() && args.contains("path") ? dump(args.at("path")) : "";
        auto raw_path = args.is_object() && args.contains("path") && args.at("path").is_string()
                            ? args.at("path").get<std::string>()
                            : std::string{};
        auto content = details.value("content", std::string{});
        // Only a retry of the same plugin action or shell command resolves its failure.
        // Don't expose arbitrary arguments in the report; point to the failing call in the log.
        bool plugin = plugins_.find(name) != nullptr;
        std::string cmd;
        std::string key;
        if (name == "shell") {
            cmd = args.is_object() && args.contains("command") && args.at("command").is_string()
                      ? trim(args.at("command").get<std::string>())
                      : dump(args);
            key = "shell " + one_line(cmd, 80) + " [" + sha256(cmd).substr(0, 12) + "]";
        } else if (name == "apply_patch") {
            key = "apply_patch " + id;
        } else {
            key = name + " " + (plugin ? dump(args) : path);
        }
        std::set<std::string> patch_paths;
        if (name == "apply_patch" && details.contains("paths") && details.at("paths").is_array()) {
            for (const auto& item : details.at("paths"))
                if (item.is_string()) patch_paths.insert(item.get<std::string>());
        }
        if (status == "ok") {
            blocked.erase(key);
            if (!unit_.active()) {
                if (name == "shell") {
                    bool piped = false;
                    if (is_test_runner_command(cmd, &piped) &&
                        (!piped || !output_shows_test_failure(content))) {
                        for (auto it = blocked.begin(); it != blocked.end();) {
                            if (it->second.tool == "shell" && it->second.is_test_runner &&
                                it->second.status == "error")
                                it = blocked.erase(it);
                            else
                                ++it;
                        }
                    }
                } else if (name == "apply_patch") {
                    for (auto it = blocked.begin(); it != blocked.end();) {
                        if (it->second.tool == "apply_patch" && it->second.status == "error") {
                            for (const auto& p : patch_paths) it->second.paths.erase(p);
                            if (it->second.paths.empty()) {
                                it = blocked.erase(it);
                                continue;
                            }
                        } else if (it->second.tool == "edit_file" && it->second.status == "error") {
                            bool matched = false;
                            for (const auto& p : patch_paths) {
                                if (it->first == "edit_file " + dump(Json(p))) {
                                    matched = true;
                                    break;
                                }
                            }
                            if (matched) {
                                it = blocked.erase(it);
                                continue;
                            }
                        }
                        ++it;
                    }
                } else if (name == "edit_file" && !raw_path.empty()) {
                    for (auto it = blocked.begin(); it != blocked.end();) {
                        if (it->second.tool == "apply_patch" && it->second.status == "error" &&
                            !it->second.paths.empty()) {
                            it->second.paths.erase(raw_path);
                            if (it->second.paths.empty()) {
                                it = blocked.erase(it);
                                continue;
                            }
                        }
                        ++it;
                    }
                }
            }
        } else if (status != "skipped_by_steering" &&
                   (plugin || status == "denied" || name == "edit_file" ||
                    name == "apply_patch" || name == "shell")) {
            const bool readonly_search_exit1 =
                !unit_.active() && name == "shell" && status == "error" &&
                is_exit_code_1(content) && is_readonly_search_diff_command(cmd);
            if (!readonly_search_exit1) {
                std::string risk =
                    plugin ? name + " (" + id + "): " + status
                    : name == "shell"
                        ? "shell (" + id + "): " + status + " [" + sha256(cmd).substr(0, 12) + "]"
                    : name == "apply_patch" ? "apply_patch (" + id + "): " + status
                                            : key;
                BlockedEntry entry;
                entry.risk = std::move(risk);
                entry.tool = name;
                entry.status = status;
                entry.paths = std::move(patch_paths);
                entry.is_test_runner =
                    !unit_.active() && name == "shell" && is_test_runner_command(cmd);
                entry.process_exit =
                    !unit_.active() && name == "shell" && status == "error" &&
                    is_process_exit_error(content);
                entry.step_response = response;
                blocked[key] = std::move(entry);
            }
        }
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
        LiveTelemetry& telemetry;
        std::deque<std::string>& rpc_steers;
        ~Done() {
            value = false;
            telemetry.active = false;
            telemetry.compacting = false;
            telemetry.in_thinking = false;
            rpc_steers.clear();
            if (auto* view = SessionScreen::current()) view->end_turn();
        }
    } done{busy_, telemetry_, rpc_steers_};
    user = cfg_.clean(trim(user));
    const bool resume_halted = halted_turn_ && !continuing &&
                               (user == "继续" || user == "continue" || user == "Continue" ||
                                user == "CONTINUE");
    halted_turn_ = false;
    if (!continuing) {
        if (user.empty()) throw Error("empty task");
        if (!resume_halted) {
            changes_.clear();
            delivery_.reset();
        }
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
    int preempt_count = 0;
    constexpr int kMaxPreemptsPerTurn = 16;
    for (int step = 0; step < opt_.steps; ++step) {
        check();
        sync_board();
        if (step > 0) consume_steering(false);
        auto note = tools_.hooks("pre_turn", {{"task", meta_.value("task", "")}, {"step", step + 1}});
        if (!note.empty()) log_->append("context_note", {{"source", "pre_turn"}, {"text", note}});
        // Every call in this response must match the definitions sent in this step.
        const auto schemas = tools_.schemas();
        log_->setup_layered(tools_.prompt_layers(outcome_).to_json(), schemas);
        {
            struct CompactGuard {
                LiveTelemetry& t;
                ~CompactGuard() { t.compacting = false; }
            } compact_guard{telemetry_};
            telemetry_.compacting = true;
            if (log_->compact(false, true) && !unit_.active())
                std::cerr << "  上下文已压缩，原始记录保留。\n";
        }
        meta_["tool"] = "";
        telemetry_.reset_attempt();
        if (!unit_.active()) {
            if (auto* screen = SessionScreen::current()) screen->record_reasoning_tokens(0);
        }
        transition(CorpsState::Thinking);
        // A live model switch is for the next inference. Keep this response on its actual route.
        auto used = cfg_.active(role_);
        auto body = log_->request();
        const bool live = interactive_ && isatty(STDOUT_FILENO);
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
        int64_t attempt_wall_start_ms = now_ms();
        auto retry = [&](const Json& data) {
            before_commit();
            waiting.flush();
            log_->append("upstream_retry", data, nullptr, &used);
            ++attempt;
            telemetry_.reset_attempt();
            if (!unit_.active()) {
                if (auto* screen = SessionScreen::current()) screen->record_reasoning_tokens(0);
            }
            attempt_wall_start_ms = now_ms();
            telemetry_.timing.request_sent_ms = attempt_wall_start_ms;
            if (output) std::cerr << "\n  本次输出未完成，以上草稿已作废。";
            output = false;
            if (!unit_.active())
                std::cerr << "\n  " << used.name << " · " << data.at("attempt") << "/"
                          << cfg_.attempts << "  " << one_line(data.value("reason", "")) << "\n";
        };
        auto on_progress = [&](const StreamProgress& p) { on_stream_progress(p, used); };
        auto pump = [&] {
            waiting.poll();
            check();
        };
        auto should_preempt = [&] {
            return preempt_count < kMaxPreemptsPerTurn && has_pending_steer();
        };
        Json reply;
        try {
            attempt_wall_start_ms = now_ms();
            telemetry_.timing.request_sent_ms = attempt_wall_start_ms;
            reply = exchange_model(cfg_, used, body, pump, delta, retry, on_progress,
                                   should_preempt);
        } catch (const SteeringPreempted&) {
            waiting.retract();
            telemetry_.reset_attempt();
            if (!unit_.active()) {
                if (auto* screen = SessionScreen::current()) screen->record_reasoning_tokens(0);
            }
            const bool injected = consume_steering(true, /*stream_preempt=*/true);
            if (!unit_.active()) {
                if (auto* screen = SessionScreen::current()) screen->refresh(true);
            }
            ++preempt_count;
            if (injected && preempt_count <= kMaxPreemptsPerTurn) --step;
            continue;
        } catch (const AuthenticationError& e) {
            if (interactive_ && !step && !continuing && !inbound) throw RejectedInput(e.what());
            throw;
        }
        before_commit();
        waiting.finish();
        if (telemetry_.in_thinking) {
            auto extra = std::chrono::duration_cast<std::chrono::milliseconds>(
                             Clock::now() - telemetry_.thinking_started)
                             .count();
            if (extra > 0) {
                telemetry_.thinking_ms += extra;
                telemetry_.timing.thinking_ms += extra;
            }
            telemetry_.in_thinking = false;
            telemetry_.thinking_started = {};
        }
        if (!unit_.active() && telemetry_.thinking_ms > 0) {
            if (auto* screen = SessionScreen::current())
                screen->record_thinking(telemetry_.thinking_ms);
            telemetry_.thinking_ms = 0;
        }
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
        auto phase = reply.value("phase", "");
        auto commentary = reply.value("commentary", "");
        auto& calls = reply.at("calls");
        const bool truncated = reply.value("truncated", false);
        const bool swarm_ok =
            !opt_.swarm || outcome_ == WaveOutcome::Succeeded || outcome_ == WaveOutcome::Verified;
        const bool swarm_rejected = calls.empty() && !swarm_ok;
        Json out_payload = {{"text", msg},
                            {"usage", reply.at("usage")},
                            {"final", calls.empty() && !swarm_rejected}};
        if (!phase.empty()) out_payload["phase"] = phase;
        if (!commentary.empty()) out_payload["commentary"] = commentary;
        if (truncated) {
            out_payload["truncated"] = true;
            out_payload["stop_reason"] = reply.value("stop_reason", "max_output_tokens");
        }
        record_step_metrics(out_payload, attempt_wall_start_ms);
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
            if (!unit_.active() && !rpc_steers_.empty() && preempt_count < kMaxPreemptsPerTurn &&
                consume_steering(true, /*stream_preempt=*/true)) {
                ++preempt_count;
                continue;
            }
            // A pipe cannot retract failed attempts or intermediate tool progress.
            if (!live && !unit_.active() && !opt_.headless) {
                if (!trim(commentary).empty())
                    std::cerr << "  • " << printable(trim(commentary)) << "\n" << std::flush;
                std::cout << printable(msg) << "\n" << std::flush;
            }
            if (truncated && !unit_.active() && !opt_.headless)
                std::cerr << "\n  输出已达单次上限，可继续发送“继续”衔接。\n";
            meta_["summary"] = clip(msg, 2400);
            meta_["last_error"] = "";
            meta_["tool"] = "";
            telemetry_.live_input_tokens = -1;
            {
                struct CompactGuard {
                    LiveTelemetry& t;
                    ~CompactGuard() { t.compacting = false; }
                } compact_guard{telemetry_};
                telemetry_.compacting = true;
                if (log_->compact(false) && !unit_.active())
                    std::cerr << "  上下文已压缩，原始记录保留。\n";
            }
            reply_pending(msg);
            meta_["unfinished"] = false;
            transition(CorpsState::Idle);
            if (interactive_) std::cerr << delivery_.render(cfg_, changes_, cache_rate_);
            if (!unit_.active() && changes_.empty() && !blocked.empty()) {
                const bool diagnostic_only =
                    std::all_of(blocked.begin(), blocked.end(), [&](const auto& kv) {
                        const auto& b = kv.second;
                        return b.tool == "shell" && b.status == "error" && b.is_test_runner &&
                               b.process_exit && b.step_response < response;
                    });
                if (diagnostic_only) blocked.clear();
            }
            Json risks = Json::array();
            for (auto& [key, entry] : blocked) risks.push_back(entry.risk);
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
        if (!live && !unit_.active() && !opt_.headless && !calls.empty()) {
            if (!trim(commentary).empty())
                std::cerr << "  • " << printable(trim(commentary)) << "\n" << std::flush;
            if (!trim(msg).empty())
                std::cerr << "  • " << printable(trim(msg)) << "\n" << std::flush;
        }
        execute_tool_calls(calls, schemas, used, batch, track);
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
    screen.set_telemetry([this] { return telemetry_snapshot(); });
    if (interactive_) {
        terminal_.emplace(opt_.id);
        terminal_->set_commands(slash_commands());
        terminal_->set_telemetry([this] { return telemetry_snapshot(); });
        terminal_->set_mode_toggle([this] { return toggle_permission_mode(); });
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
                halted_turn_ = true;
                std::cerr << "\n\033[1;31m  连续 " << cfg_.attempts << " 次请求失败已暂停  "
                          << printable(reason) << "\033[0m\n"
                          << "  可重新发送、切换 /model 或输入 /quit 退出\n";
                render_interrupted_delivery("已暂停");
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
                render_interrupted_delivery(cancelled ? "已中止" : "异常中断");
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
