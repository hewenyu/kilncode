#include "swarm/wave_scheduler_internal.hpp"
#include "event/log.hpp"
#include "harness/harness.hpp"
#include "ipc/uds.hpp"
#include "plugin/registry.hpp"
#include "security/security.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <iostream>
#include <limits>
#include <poll.h>
#include <sys/wait.h>

namespace kilncode {
namespace {

std::string folded(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string wave_name(uint64_t n) {
    return std::string("wave-") + (n < 10 ? "0" : "") + std::to_string(n);
}

bool is_string_array(const Json& arr) {
    if (!arr.is_array()) return false;
    for (const auto& item : arr)
        if (!item.is_string()) return false;
    return true;
}

bool allowed_worker_status(std::string_view status) {
    return status == "idle" || status == "thinking" || status == "tool_running" ||
           status == "auditing" || status == "awaiting_approval" || status == "running" ||
           status == "paused" || status == "halted";
}

bool allowed_worker_phase(std::string_view phase) {
    return phase == "connecting" || phase == "thinking" || phase == "responding" ||
           phase == "tool" || phase == "retrying";
}

// Repeated state updates (approval, mutations) belong to the same invocation.
// Only a result or worker exit closes it. Never copy arguments or output here.
void start_tool(Json& row, const Json& state) {
    if (!state.contains("tool") || !row.value("tool", "").empty()) return;
    if (!state.at("tool").is_string()) return;
    auto name = one_line(state.at("tool").get<std::string>(), 64);
    if (name.empty()) return;
    std::string path;
    if (state.contains("path") && state.at("path").is_string())
        path = one_line(state.at("path").get<std::string>(), 256);
    row["tool"] = name;
    if (!path.empty()) row["path"] = path;
    auto& recent = row["recent_tools"];
    if (recent.size() >= 8) recent.erase(recent.begin());
    recent.push_back({{"name", name}, {"path", path}, {"status", "running"},
                      {"started_ms", now_ms()}});
}

void finish_tool(Json& row, const std::string& status, int64_t duration = -1) {
    if (row.value("tool", "").empty()) return;
    auto& last = row.at("recent_tools").back();
    if (duration < 0)
        duration = std::max<int64_t>(0, now_ms() - last.at("started_ms").get<int64_t>());
    last["status"] = status;
    last["duration_ms"] = duration;
    row["tool"] = "";
}

} // namespace

struct WaveScheduler::Job : WaveJob {};

struct WaveScheduler::WaveContext {
    std::string wave;
    fs::path dir;
    std::set<std::string> mailboxes{"leader"};
    std::set<std::string> seen_approvals;
    std::vector<Job> jobs;
};

bool WaveScheduler::validate_wave_units(const Json& args, WaveContext& ctx, Result& early_result) {
    auto& cfg = host_.settings();
    auto& files = files_;
    auto& plugins = plugins_;
    auto& actor = host_.actor();
    if (host_.is_unit()) throw Error("maximum depth is 2");
    auto tasks = args.contains("units") ? args.at("units") : Json::array({args});
    if (tasks.empty()) throw Error("spawn_unit requires at least one task");
    if (tasks.size() > static_cast<size_t>(cfg.slots)) {
        early_result = {dump({{"error", "max_concurrent_units exceeded"},
                              {"limit", cfg.slots},
                              {"active_slots", host_.active_units()}}),
                        "error"};
        return false;
    }
    ctx.wave = wave_name(host_.wave() + 1);
    ctx.dir = host_.wave_parent_dir() / (actor + "." + ctx.wave);
    std::set<std::string> names{"leader"};
    std::vector<std::pair<std::string, std::string>> claims;
    for (const auto& task : tasks) {
        Job job;
        auto& unit = job.unit;
        auto number = std::to_string(ctx.jobs.size() + 1);
        unit.actor = actor + "/" + ctx.wave + "/unit-" + number;
        unit.name = task.value("name", "unit-" + number);
        if (!identifier(unit.name) || !names.insert(folded(unit.name)).second)
            throw Error("invalid or duplicate unit name");
        ctx.mailboxes.insert(unit.name);
        unit.task = trim(task.value("task", ""));
        if (unit.task.empty() || unit.task.size() > 32768) throw Error("invalid execution brief");
        job.brief = clip(cfg.clean(unit.task), 500); // Keep context out of the display row.
        if (task.contains("context")) {
            if (!task.at("context").is_string())
                throw Error("execution context must be a string");
            auto ctx_text = task.at("context").get<std::string>();
            if (ctx_text.size() > 65536) throw Error("execution context exceeds 64 KiB");
            unit.task += "\nRelevant context:\n" + ctx_text;
        }
        if (task.contains("preset")) {
            auto preset = plugins.find(task.at("preset"), "preset");
            if (!preset) throw Error("unknown executor preset");
            unit.system = preset->value("system_prompt", "");
            if (preset->contains("allowed_tools"))
                unit.allowed = preset->at("allowed_tools").get<std::set<std::string>>();
        }
        // Freeze the user's active executor selection for this wave.
        unit.profile = cfg.executor;
        unit.effort = cfg.executor_effort;
        unit.dir = ctx.dir;
        unit.policy_dir = host_.policy_dir();
        unit.turn_id = host_.turn_id();
        unit.timeout = task.value("timeout_sec", cfg.timeout);
        job.steps = task.value("max_turns", cfg.unit_turns);
        unit.restricted = task.contains("files");
        for (auto& file : task.value("files", Json::array())) {
            auto path = files.checked(file.get<std::string>());
            if (path.find_first_of("*?[]") != path.npos || fs::is_directory(cfg.paths.root / path))
                throw Error("unit assignments must use exact file paths");
            auto key = folded(path);
            for (const auto& [other, claimed] : claims) {
                if (other == key && path != claimed) {
                    // Keep the conservative policy for ambiguous new names. Existing
                    // case variants may refer to distinct files on this volume.
                    std::error_code ec;
                    if (!fs::equivalent(cfg.paths.root / path, cfg.paths.root / claimed, ec) && !ec)
                        continue;
                }
                if (other == key || key.starts_with(other + "/") || other.starts_with(key + "/"))
                    throw Error("conflicting file ownership: " + path);
            }
            claims.emplace_back(key, path);
            unit.files.push_back(path);
        }
        for (const auto& tool : task.value("required_tools", Json::array())) {
            const auto name = tool.get<std::string>();
            if (!unit.permits(name))
                throw Error(unit.name + " requires unavailable tool " + name +
                            ". No units started. Keep the restrictions and run this step as commander.");
        }
        ctx.jobs.push_back(std::move(job));
    }
    return true;
}

void WaveScheduler::consume_job_frames(Job& job, Json& row, std::set<std::string>& seen_approvals,
                                       bool cleanup) {
    if (!job.link) return;
    auto& approvals = approvals_;
    bool dirty = false;
    // Once waitpid has reaped the unit this is the last chance to read its report.
    for (int j = 0; job.pid < 0 || j < 96; ++j) {
        std::string line;
        FrameStatus status = FrameStatus::WouldBlock;
        try {
            status = read_frame_ex(job.link.get(), job.pending, line);
        } catch (const Error&) {
            job.link = Fd();
            break;
        }
        if (status == FrameStatus::WouldBlock) break;
        if (status == FrameStatus::Eof) {
            job.link = Fd();
            break;
        }
        if (status == FrameStatus::TooLarge) {
            job.link = Fd();
            if (!cleanup) job.cancel("executor frame too large");
            break;
        }
        try {
            auto event = Json::parse(line);
            if (!event.is_object() || !event.contains("type") || !event.at("type").is_string())
                throw Error("invalid frame envelope");
            auto type = event.at("type").get<std::string>();
            if (type == "group_open" || type == "group_closed") {
                if (!event.contains("pid") || !event.at("pid").is_number_integer())
                    throw Error("invalid executor process group");
                auto raw_pid = event.at("pid").get<int64_t>();
                if (raw_pid <= 1 ||
                    raw_pid > static_cast<int64_t>(std::numeric_limits<pid_t>::max())) {
                    job.link = Fd();
                    if (!cleanup) job.cancel("invalid executor process group");
                    break;
                }
                auto group = static_cast<pid_t>(raw_pid);
                if (group == getpgrp() || group == getpid()) {
                    job.link = Fd();
                    if (!cleanup) job.cancel("invalid executor process group");
                    break;
                }
                if (type == "group_open") {
                    if (!job.groups.contains(group) && job.groups.size() >= kMaxWorkerGroups) {
                        job.link = Fd();
                        if (!cleanup) job.cancel("too many executor process groups");
                        break;
                    }
                    if (job.pid <= 0) continue;
                    ProcInfo info{};
                    if (read_proc_info(group, info)) {
                        if (info.pgid != group || !is_descendant(job.pid, group, info)) {
                            job.link = Fd();
                            if (!cleanup) job.cancel("invalid executor process group");
                            break;
                        }
                        if (!info.zombie) {
                            job.groups[group] = info.start_us;
                            if (job.stopping &&
                                verified_group_target(job.pid, group, info.start_us))
                                kill(-group, SIGTERM);
                        }
                    } else {
                        if (kill(group, 0) == 0 || errno == EPERM) {
                            job.link = Fd();
                            if (!cleanup) job.cancel("invalid executor process group");
                            break;
                        }
                    }
                } else {
                    job.groups.erase(group);
                }
                continue;
            }
            if (cleanup && type != "unit_state") continue;
            if (type == "unit_state") {
                if (!event.contains("status") || !event.at("status").is_string() ||
                    !event.contains("context_tokens") ||
                    !event.at("context_tokens").is_number_integer())
                    throw Error("invalid unit_state frame");
                const auto st = event.at("status").get<std::string>();
                if (!allowed_worker_status(st)) throw Error("invalid unit_state status");
                if (event.contains("actor") &&
                    (!event.at("actor").is_string() ||
                     event.at("actor").get<std::string>() != job.unit.actor))
                    throw Error("spoofed unit_state actor");
                // The worker has loaded its route and entered its turn. A
                // successful posix_spawn or bootstrap write cannot prove this.
                if (!row.at("started").get<bool>()) {
                    const auto& model = host_.settings().profiles.at(job.unit.profile);
                    row["started_ms"] = now_ms();
                    host_.start_unit(row, with_effort(model, job.unit.effort));
                }
                if (cleanup) continue;
                row["status"] = st;
                row["context_tokens"] = event.at("context_tokens");
                if (event.contains("output_tokens")) {
                    if (!event.at("output_tokens").is_number_integer())
                        throw Error("invalid unit_state output_tokens");
                    row["output_tokens"] = std::clamp<int64_t>(
                        event.at("output_tokens").get<int64_t>(), 0, 100000000);
                }
                if (event.contains("tok_s")) {
                    if (!event.at("tok_s").is_number()) throw Error("invalid unit_state tok_s");
                    double v = event.at("tok_s").get<double>();
                    if (!std::isfinite(v)) throw Error("invalid unit_state tok_s");
                    row["tok_s"] = v < 0.0 ? -1.0 : std::clamp(v, 0.0, 100000.0);
                }
                if (event.contains("cache_pct")) {
                    if (!event.at("cache_pct").is_number_integer())
                        throw Error("invalid unit_state cache_pct");
                    int v = event.at("cache_pct").get<int>();
                    row["cache_pct"] = v < 0 ? -1 : std::clamp(v, 0, 100);
                }
                if (event.contains("phase")) {
                    if (!event.at("phase").is_string()) throw Error("invalid unit_state phase");
                    const auto ph = event.at("phase").get<std::string>();
                    if (!allowed_worker_phase(ph)) throw Error("invalid unit_state phase");
                    row["phase"] = ph;
                }
                if (event.contains("retry_sec")) {
                    if (!event.at("retry_sec").is_number_integer())
                        throw Error("invalid unit_state retry_sec");
                    row["retry_sec"] = std::clamp(event.at("retry_sec").get<int>(), 0, 3600);
                }
                start_tool(row, event);
            } else if (type == "tool_result") {
                if (event.at("actor") != job.unit.actor) throw Error("spoofed tool_result actor");
                const auto& result = event.at("payload");
                finish_tool(row, result.at("status").get<std::string>(),
                            result.at("duration_ms").get<int64_t>());
                dirty = true;
            } else if (type == "approval_requested") {
                if (!event.contains("payload") || !event.at("payload").is_object())
                    throw Error("invalid approval_requested payload");
                const auto& p = event.at("payload");
                if (!p.contains("approval_id") || !p.at("approval_id").is_string() ||
                    !identifier(p.at("approval_id").get<std::string>()) ||
                    !p.contains("actor") || !p.at("actor").is_string() ||
                    p.at("actor").get<std::string>() != job.unit.actor ||
                    !p.contains("corps_id") || !p.at("corps_id").is_string() ||
                    p.at("corps_id").get<std::string>() != host_.host_id() ||
                    !p.contains("tool_name") || !p.at("tool_name").is_string() ||
                    p.at("tool_name").get<std::string>().empty() ||
                    !p.contains("arguments") || !p.at("arguments").is_object() ||
                    !p.contains("audit_reason") || !p.at("audit_reason").is_string() ||
                    (p.contains("fingerprint") && !p.at("fingerprint").is_string()))
                    throw Error("invalid approval_requested schema");
                const auto aid = p.at("approval_id").get<std::string>();
                if (!seen_approvals.insert(aid).second) throw Error("duplicate approval_id");
                approvals.enqueue_external(p);
                row["status"] = "awaiting_approval";
            } else if (type == "file_mutation") {
                if (!event.contains("payload") || !event.at("payload").is_object() ||
                    !event.at("payload").contains("path") ||
                    !event.at("payload").at("path").is_string())
                    throw Error("invalid file_mutation payload");
                auto file = one_line(event.at("payload").at("path").get<std::string>(), 1024);
                auto& row_changes = row["changes"];
                if (!row_changes.is_array()) row_changes = Json::array();
                if (std::find(row_changes.begin(), row_changes.end(), file) == row_changes.end()) {
                    if (row_changes.size() < kMaxRowChanges)
                        row_changes.push_back(std::move(file));
                    else
                        row["changes_omitted"] = row.value("changes_omitted", size_t{}) + 1;
                }
            } else if (type == "subagent_result") {
                if (job.has_result) throw Error("duplicate subagent_result");
                if (!event.contains("payload") || !event.at("payload").is_object())
                    throw Error("invalid subagent_result payload");
                const auto& p = event.at("payload");
                if (!p.contains("actor") || !p.at("actor").is_string() ||
                    p.at("actor").get<std::string>() != job.unit.actor ||
                    !p.contains("ok") || !p.at("ok").is_boolean() ||
                    !p.contains("summary") || !p.at("summary").is_string() ||
                    (p.contains("changes") && !is_string_array(p.at("changes"))) ||
                    (p.contains("risks") && !is_string_array(p.at("risks"))) ||
                    (p.contains("upstream_failed") && !p.at("upstream_failed").is_boolean()) ||
                    (p.contains("name") && !p.at("name").is_string()))
                    throw Error("invalid subagent_result schema");
                job.has_result = true;
                job.result = p;
                continue;
            }
            if (type != "approval_resolved") host_.worker_event(event);
            if (type == "approval_requested" || type == "unit_state" || type == "file_mutation")
                dirty = true;
        } catch (const std::exception&) {
            job.link = Fd();
            if (!cleanup) job.cancel("invalid executor frame");
            break;
        }
    }
    if (dirty && !cleanup) host_.refresh();
}

void WaveScheduler::spawn_wave_jobs(WaveContext& ctx) {
    WaveSpawnEnv env(host_.settings());
    std::cout.flush();
    std::cerr.flush();
    for (auto& job : ctx.jobs) spawn_wave_job(host_, job, env);
}

void WaveScheduler::drive_wave_loop(WaveContext& ctx) {
    auto& cfg = host_.settings();
    auto& approvals = approvals_;
    size_t remaining = ctx.jobs.size();
    auto drain_progress = [&] {
        for (size_t i = 0; i < ctx.jobs.size(); ++i) {
            auto& job = ctx.jobs[i];
            if (job.pid >= 0)
                consume_job_frames(job, host_.active_units()[i], ctx.seen_approvals);
        }
    };
    while (remaining) {
        // A commander's time slice can end between a drain and accepting an RPC.
        // Recheck bounded batches after parsing a snapshot, before copying its rows.
        drain_progress();
        host_.pulse(drain_progress);
        std::vector<pollfd> fds;
        fds.reserve(remaining);
        for (size_t i = 0; i < ctx.jobs.size(); ++i) {
            auto& job = ctx.jobs[i];
            if (job.pid < 0) continue;
            auto& row = host_.active_units()[i];
            job.flush_outbound();
            if (host_.cancelled())
                job.cancel(host_.paused() ? "paused" : "interrupted");
            job.check_timeout();
            int status = 0;
            auto done = waitpid(job.pid, &status, WNOHANG);
            if (done < 0 && errno != EINTR) system_error("wait for executor");
            if (done != job.pid) {
                if (job.link && !job.stopping) {
                    for (const auto& decision : approvals.take_decisions_for(job.unit.actor)) {
                        if (!job.enqueue_decision(decision)) break;
                    }
                }
                if (job.link) {
                    short ev = POLLIN;
                    if (!job.out_buf.empty()) ev |= POLLOUT;
                    fds.push_back({job.link.get(), ev, 0});
                }
                continue;
            }
            job.pid = -1;
            --remaining;
            consume_job_frames(job, row, ctx.seen_approvals);
            job.out_buf.clear();
            job.kill_groups(); // Abnormal executor exit, no group_closed frame.
            host_.close_pending(job.unit.actor);
            const bool process_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            const bool ok = process_ok && job.has_result && job.result.is_object() &&
                            job.result.value("ok", false) && !job.stopping;
            if (!job.has_result || !job.result.is_object())
                job.result = {{"actor", job.unit.actor},
                              {"summary", "executor exited without a report"},
                              {"risks", {"missing report"}}};
            auto& report = job.result;
            report["actor"] = job.unit.actor;
            report["name"] = job.unit.name;
            report["ok"] = ok;
            report["process_ok"] = process_ok;
            if (!report.contains("summary") || !report.at("summary").is_string())
                report["summary"] = "";
            if (job.stopping) report["summary"] = job.stop_reason;
            if (!report.contains("changes") || !report.at("changes").is_array())
                report["changes"] = row.at("changes");
            if (!report.contains("risks") || !report.at("risks").is_array())
                report["risks"] = Json::array();
            report["interrupted"] = job.stop_reason == "interrupted" || job.stop_reason == "paused";
            finish_tool(row, report.at("interrupted").get<bool>() ? "interrupted" : "error");
            auto route = with_effort(cfg.profiles.at(job.unit.profile), job.unit.effort);
            host_.complete_unit(row, report, route);
        }
        if (remaining) {
            if (fds.empty())
                poll(nullptr, 0, 20);
            else
                poll(fds.data(), fds.size(), 20);
        }
    }
}

void WaveScheduler::cleanup_wave_dir(const WaveContext& ctx) {
    host_.finish_wave();
    std::error_code ec;
    fs::remove_all(ctx.dir, ec);
}

void WaveScheduler::cleanup_aborted_wave(WaveContext& ctx) {
    for (size_t i = 0; i < ctx.jobs.size(); ++i) {
        if (i < host_.active_units().size()) {
            try {
                consume_job_frames(ctx.jobs[i], host_.active_units()[i], ctx.seen_approvals, true);
            } catch (...) {
            }
        }
        ctx.jobs[i].cancel("cancelled");
    }
    for (size_t i = 0; i < ctx.jobs.size(); ++i) {
        auto& job = ctx.jobs[i];
        if (job.pid > 0) {
            for (;;) {
                auto done = waitpid(job.pid, nullptr, WNOHANG);
                if (done == job.pid || (done < 0 && errno != EINTR)) break;
                if (i < host_.active_units().size()) {
                    try {
                        consume_job_frames(job, host_.active_units()[i], ctx.seen_approvals, true);
                    } catch (...) {
                    }
                }
                job.check_timeout();
                poll(nullptr, 0, 20);
            }
            job.pid = -1;
            if (i < host_.active_units().size()) {
                try {
                    consume_job_frames(job, host_.active_units()[i], ctx.seen_approvals, true);
                } catch (...) {
                }
            }
        }
        job.out_buf.clear();
        job.kill_groups();
        try {
            host_.close_pending(job.unit.actor);
        } catch (...) {
        }
        if (i < host_.active_units().size()) {
            try {
                // An exception between launches leaves some assignments without
                // a process. Settle those too, without duplicating closed members.
                auto& row = host_.active_units().at(i);
                if (row.contains("summary")) continue;
                finish_tool(row, host_.cancelled() ? "interrupted" : "error");
                Json report = {{"ok", false}, {"process_ok", false}, {"interrupted", host_.cancelled()},
                               {"summary", job.stop_reason}, {"changes", row.at("changes")},
                               {"risks", {"incomplete dispatch"}}};
                const auto& model = host_.settings().profiles.at(job.unit.profile);
                host_.complete_unit(row, report, with_effort(model, job.unit.effort));
            } catch (...) {
            }
        }
    }
    try {
        cleanup_wave_dir(ctx);
    } catch (...) {
    }
}

Result WaveScheduler::finalize_wave_report(WaveContext& ctx) {
    struct WaveDirCleanup {
        WaveScheduler& self;
        const WaveContext& ctx;
        bool done = false;
        void run() {
            if (done) return;
            done = true;
            self.cleanup_wave_dir(ctx);
        }
        ~WaveDirCleanup() {
            try {
                run();
            } catch (...) {
            }
        }
    } cleanup{*this, ctx};

    Json report = {{"wave", ctx.wave}, {"reports", Json::array()}, {"messages", Json::array()}};
    bool ok = true;
    for (auto& job : ctx.jobs) {
        ok = ok && job.result.at("ok").get<bool>();
        if (ctx.jobs.size() > 4)
            job.result["summary"] = clip(job.result.value("summary", ""), 10240 / ctx.jobs.size());
        report["reports"].push_back(job.result);
    }
    try {
        for (auto& message : lines(ctx.dir / "leader.inbox.jsonl")) {
            if (dump(report).size() + dump(message).size() < output_limit - 200)
                report["messages"].push_back(message);
            else
                report["messages_omitted"] = report.value("messages_omitted", 0) + 1;
        }
    } catch (const std::exception& e) {
        report["messages_omitted"] = report.value("messages_omitted", 0) + 1;
        std::cerr << "  波次信箱读取失败  "
                  << printable(host_.settings().clean(e.what())) << "\n";
    }
    auto encoded = encode_wave_report(report);
    cleanup.run();
    // Do not throw Cancelled after cleanup_wave_dir() has already removed leader.inbox.jsonl;
    // Corps::turn checks cancellation right after committing this tool_result.
    try {
        host_.pulse();
    } catch (...) {
    }
    return {encoded, ok ? "ok" : "error"};
}

Result WaveScheduler::spawn(const Json& args, const std::vector<std::string>& call_ids) {
    WaveContext ctx;
    Result early;
    if (!validate_wave_units(args, ctx, early)) return early;

    auto& cfg = host_.settings();
    auto& actor = host_.actor();
    {
        std::error_code ec;
        fs::remove_all(ctx.dir, ec);
    }
    bool wave_begun = false;
    struct PreBeginDirGuard {
        const fs::path& dir;
        bool& wave_begun;
        ~PreBeginDirGuard() {
            if (!wave_begun) {
                std::error_code ec;
                fs::remove_all(dir, ec);
            }
        }
    } dir_guard{ctx.dir, wave_begun};

    private_dir(ctx.dir);
    private_dir(cfg.paths.sessions / (actor + ".sub"));
    host_.begin_wave();
    wave_begun = true;
    try {
        for (size_t i = 0; i < ctx.jobs.size(); ++i) {
            auto& job = ctx.jobs[i];
            const auto& call_id = call_ids.at(call_ids.size() == 1 ? 0 : i);
            auto& u = job.unit;
            u.peers = ctx.mailboxes;
            auto route = with_effort(cfg.profiles.at(u.profile), u.effort);
            Json row = {{"actor", u.actor},
                        {"call_id", call_id},
                        {"wave_index", host_.wave()},
                        {"wave_size", ctx.jobs.size()},
                        {"turn_id", u.turn_id},
                        {"route_source", "user_executor"},
                        {"started", false},
                        {"name", cfg.clean(u.name)},
                        {"task", job.brief},
                        {"files", u.files},
                        {"changes", Json::array()},
                        {"profile", route.name},
                        {"model", route.model},
                        {"provider", route.provider},
                        {"reasoning_level", route.level()},
                        {"protocol", route.origin()},
                        {"status", "assigned"},
                        {"max_turns", job.steps},
                        {"timeout_sec", u.timeout}};
            cfg.scrub(row.at("files"));
            host_.assign_unit(row, route);
        }
        host_.refresh();
        host_.render_progress();
        spawn_wave_jobs(ctx);
        drive_wave_loop(ctx);
    } catch (...) {
        cleanup_aborted_wave(ctx);
        throw;
    }
    return finalize_wave_report(ctx);
}
} // namespace kilncode
