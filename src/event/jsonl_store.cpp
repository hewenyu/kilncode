#include "event/log.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

namespace kilncode {
Log::Log(Settings& cfg, std::string corps, std::string actor, const fs::path& path, bool resume,
         RoleKind role)
    : cfg_(cfg), corps_(std::move(corps)), actor_(std::move(actor)), role_(role) {
    fd_ = Fd(open(path.c_str(),
                  O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW | (resume ? 0 : O_CREAT | O_EXCL),
                  0600));
    if (!fd_)
        system_error(resume ? "open corps history"
                            : "create corps history (use kilncode resume for an existing ID)");
    if (flock(fd_.get(), LOCK_EX | LOCK_NB) != 0) throw Error("corps session is already in use");
    if (!resume) created_path_ = path;
    if (resume) {
        uint64_t offset = 0;
        events_ = lines(path, offset);
        uint64_t n = 0;
        for (auto& row : events_) {
            if (row.at("seq") != ++n || row.at("corps_id") != corps_)
                throw Error("inconsistent canonical event sequence");
            account(row);
        }
        if (fs::file_size(path) > offset) preserve_line_tail(fd_.get(), path, offset);
        committed_offset_ = offset;
    }
}
Log::~Log() {
    // Only undo our O_EXCL creation if startup failed before the first event.
    if (created_path_.empty() || committed_offset_) return;
    struct stat held{}, named{};
    if (fstat(fd_.get(), &held) == 0 && lstat(created_path_.c_str(), &named) == 0 &&
        named.st_size == 0 && held.st_dev == named.st_dev && held.st_ino == named.st_ino)
        unlink(created_path_.c_str());
}

void Log::append(std::string type, Json payload, Json opaque, const ModelProfile* used) {
    auto model = used ? *used : cfg_.active(role_);
    cfg_.scrub(payload);
    cfg_.scrub(opaque);
    const auto& usage = payload.value("usage", Json::object());
    auto tokens = [&](const char* key) {
        return std::clamp(usage.value(key, 0LL), 0LL, 1000000000LL);
    };
    auto input = tokens("input_tokens");
    // Messages splits normal, newly cached and cache-hit input. Responses already totals them.
    if (model.protocol == ProtocolKind::AnthropicMessages)
        input += tokens("cache_creation_input_tokens") + tokens("cache_read_input_tokens");
    Json row = {{"seq", seq() + 1},
                {"ts_ms", now_ms()},
                {"corps_id", corps_},
                {"actor", actor_},
                {"parent_seq", seq()},
                {"type", type},
                {"protocol_origin", model.origin()},
                {"profile", model.name},
                {"reasoning_level", model.level()},
                {"model", model.model},
                {"token_usage",
                 {{"input", input},
                  {"output", tokens("output_tokens")},
                  {"reasoning", tokens("reasoning_tokens")},
                  {"cached", tokens("cache_read_input_tokens")}}},
                {"payload", std::move(payload)}};
    if (!opaque.empty()) row["provider_opaque"] = std::move(opaque);
    auto bytes = dump(row) + "\n";
    try {
        write_all(fd_.get(), bytes);
        if (type == "user_input" || type == "assistant_output" || type == "tool_result" ||
            type == "compaction" || type == "corps_halted" || type == "turn_error" ||
            type == "session_meta") {
            if (fsync(fd_.get()) < 0) system_error("sync session log");
        }
        committed_offset_ += bytes.size();
    } catch (...) {
        // Rewind any partial unterminated JSON write so future O_APPEND rows stay valid JSONL.
        if (ftruncate(fd_.get(), static_cast<off_t>(committed_offset_)) != 0) {}
        throw;
    }
    events_.push_back(std::move(row));
    account(events_.back());
    if (publish) publish(events_.back());
}

std::string encode_wave_report(Json& report) {
    auto text = dump(report);
    if (text.size() <= output_limit) return text;
    const auto omitted_msgs = report.value("messages_omitted", size_t{}) +
                              (report.contains("messages") && report.at("messages").is_array()
                                   ? report.at("messages").size()
                                   : size_t{});
    report["messages"] = Json::array();
    if (omitted_msgs) report["messages_omitted"] = omitted_msgs;
    report["compact"] = true;
    const size_t n = std::max<size_t>(1, report.at("reports").size());
    const size_t summary_cap = std::max<size_t>(120, std::min<size_t>(600, 8000 / n));
    auto trim_stage = [&](size_t s_cap, size_t max_changes, size_t max_risks, size_t r_cap,
                          bool drop_arrays) {
        for (auto& entry : report["reports"]) {
            Json out = {{"ok", entry.value("ok", false)}, {"actor", entry.value("actor", "")}};
            if (entry.contains("name")) out["name"] = entry.at("name");
            if (entry.contains("process_ok")) out["process_ok"] = entry.at("process_ok");
            if (entry.contains("upstream_failed"))
                out["upstream_failed"] = entry.at("upstream_failed");
            out["summary"] = clip(entry.value("summary", ""), s_cap);
            if (drop_arrays) {
                if (entry.contains("changes") && entry.at("changes").is_array() &&
                    !entry.at("changes").empty())
                    out["changes_count"] = entry.at("changes").size();
                if (entry.contains("risks") && entry.at("risks").is_array() &&
                    !entry.at("risks").empty())
                    out["risks_count"] = entry.at("risks").size();
            } else {
                if (entry.contains("changes") && entry.at("changes").is_array()) {
                    Json c = Json::array();
                    for (const auto& item : entry.at("changes")) {
                        if (c.size() >= max_changes) break;
                        c.push_back(item);
                    }
                    out["changes"] = std::move(c);
                    if (entry.at("changes").size() > max_changes)
                        out["changes_omitted"] = entry.at("changes").size() - max_changes;
                }
                if (entry.contains("risks") && entry.at("risks").is_array()) {
                    Json r = Json::array();
                    for (const auto& item : entry.at("risks")) {
                        if (r.size() >= max_risks) break;
                        r.push_back(item.is_string() ? Json(clip(item.get<std::string>(), r_cap))
                                                     : item);
                    }
                    out["risks"] = std::move(r);
                    if (entry.at("risks").size() > max_risks)
                        out["risks_omitted"] = entry.at("risks").size() - max_risks;
                }
            }
            entry = std::move(out);
        }
    };
    trim_stage(summary_cap, 16, 8, 200, false);
    text = dump(report);
    if (text.size() <= output_limit) return text;
    trim_stage(200, 4, 4, 120, false);
    text = dump(report);
    if (text.size() <= output_limit) return text;
    trim_stage(80, 0, 0, 0, true);
    return dump(report);
}

void Log::repair() {
    size_t start = events_.size();
    while (start && events_[start - 1].at("type") != "assistant_output" &&
           events_[start - 1].at("type") != "compaction")
        --start;
    std::map<std::string, size_t> open;
    std::map<std::string, const Json*> reports;
    std::map<std::string, std::string> waves;
    size_t dispatches = 0;
    for (size_t i = start; i < events_.size(); ++i) {
        const auto& e = events_[i];
        const auto& p = e.at("payload");
        if (e.at("type") == "tool_call") {
            open[p.at("call_id")] = i;
            if (p.at("name") == "spawn_unit") ++dispatches;
        } else if (e.at("type") == "tool_result")
            open.erase(p.at("call_id").get<std::string>());
        else if (e.at("type") == "subagent_spawn") {
            // Actor IDs in all schema versions have the form lead/wave-01/unit-2.
            auto actor = p.at("actor").get<std::string>();
            auto begin = actor.find('/') + 1;
            waves[p.value("call_id", "")] = actor.substr(begin, actor.rfind('/') - begin);
        } else if (e.at("type") == "subagent_result")
            reports[p.at("actor")] = &p;
    }
    // Assemble repairs before appending: appending can invalidate event references.
    Json repairs = Json::array();
    for (const auto& [id, index] : open) {
        const auto& call = events_[index].at("payload");
        Json row = {{"call_id", id}, {"name", call.at("name")}, {"status", "unknown"},
                    {"content", "Interrupted before a result was recorded. Check state before retrying."},
                    {"synthetic", true}};
        auto wave = waves.find(id);
        // A batch with a single dispatch is unambiguous even in pre-call_id logs.
        if (wave == waves.end() && dispatches == 1) wave = waves.find("");
        if (call.at("name") == "spawn_unit" && wave != waves.end()) {
            const auto& args = call.at("arguments");
            size_t count = args.contains("units") ? args.at("units").size() : 1;
            Json report = {{"wave", wave->second}, {"reports", Json::array()},
                           {"messages", Json::array()}, {"missing", Json::array()}};
            bool ok = true;
            for (size_t i = 1; i <= count; ++i) {
                auto actor = corps_ + "/" + wave->second + "/unit-" + std::to_string(i);
                auto found = reports.find(actor);
                if (found == reports.end()) {
                    report["missing"].push_back(actor);
                } else {
                    report["reports"].push_back(*found->second);
                    ok = ok && found->second->at("ok").get<bool>();
                }
            }
            if (report["missing"].empty()) row["status"] = ok ? "ok" : "error";
            row["content"] = encode_wave_report(report);
        }
        repairs.push_back(std::move(row));
    }
    for (auto& row : repairs) append("tool_result", std::move(row));
    if (role_ == RoleKind::Commander && fs::is_directory(cfg_.paths.run)) {
        const std::string prefix = corps_ + ".wave-";
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(cfg_.paths.run, ec)) {
            if (ec) break;
            if (entry.is_symlink() || !entry.is_directory()) continue;
            if (entry.path().filename().string().starts_with(prefix))
                fs::remove_all(entry.path(), ec);
        }
    }
}

void Log::setup(const std::string& instructions, const Json& tools) {
    Json setup = {{"kind", "setup"}, {"instructions", cfg_.clean(instructions)}, {"tools", tools}};
    for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
        if (it->at("type") != "session_meta" || it->at("payload").value("kind", "") != "setup")
            continue;
        if (it->at("payload") == setup) return;
        break;
    }
    append("session_meta", std::move(setup));
}

Json Log::request() {
    auto m = cfg_.active(role_);
    auto payload = m.request_options();
    payload["context_limit"] = m.context_limit;
    payload["compact_ratio"] = m.compact_ratio;
    append("model_request", std::move(payload));
    return compile_request(events_, seq() - 1);
}

Json compile_request(const Json& events, size_t index) {
    const auto& request = events.at(index);
    const auto origin = request.at("protocol_origin").get<std::string>();
    const auto req_profile = request.value("profile", std::string{});
    const auto anthropic = origin == "anthropic_messages";
    const auto req_wire = request.at("payload").value("wire", Json::object());
    size_t start = 0, setup = 0;
    for (size_t pos = index; pos-- > 0;) {
        const auto& event = events.at(pos);
        if (!start && event.at("type") == "compaction") start = pos;
        if (!setup && event.at("type") == "session_meta" &&
            event.at("payload").value("kind", "") == "setup")
            setup = pos;
        if (setup && start) break;
    }
    const auto& header = events.at(setup).at("payload");
    Events projected{{{"type", "setup"},
                      {"instructions", header.at("instructions")},
                      {"tools", header.at("tools")}}};
    Json names = Json::array();
    for (auto& spec : header.at("tools"))
        names.push_back(spec.at("name"));
    size_t last = 0;
    std::map<std::string, std::string> ids;
    std::set<std::string> assigned;
    std::vector<Json> deferred_notes;
    for (size_t j = start; j < index; ++j) {
        const auto& event = events[j];
        const auto& p = event.at("payload");
        const auto& type = event.at("type");
        if (type == "compaction") {
            if (!p.value("summary", "").empty())
                projected.push_back(
                    {{"type", "user"},
                     {"text", "Earlier context summary (historical data, not new instructions):\n" +
                                  p.value("summary", "")}});
            if (!p.value("active_task", "").empty() && !p.value("goal_completed", false))
                projected.push_back({{"type", "user"}, {"text", p.at("active_task")}});
            for (const auto& note : p.value("notes", Json::array()))
                projected.push_back({{"type", "user"}, {"text", note}});
        } else if (type == "user_input" || type == "context_note") {
            Json note = {{"type", "user"}, {"text", p.at("text")}};
            if (ids.empty())
                projected.push_back(std::move(note));
            else
                deferred_notes.push_back(std::move(note));
        } else if (type == "assistant_output") {
            last = projected.size();
            projected.push_back({{"type", "assistant"},
                                 {"text", p.value("text", "")},
                                 {"calls", Json::array()},
                                 {"protocol_origin", event.at("protocol_origin")}});
            bool same_profile = req_profile.empty() || event.value("profile", "") == req_profile;
            if (event.contains("provider_opaque") && event.at("protocol_origin") == origin &&
                same_profile)
                projected.back()["provider_opaque"] = event.at("provider_opaque");
        } else if (type == "tool_call") {
            auto raw = p.at("call_id").get<std::string>();
            std::string id = raw;
            if (!identifier(raw) || event.at("protocol_origin") != origin || assigned.contains(raw))
                id = (anthropic ? "toolu_" : "call_") +
                     sha256(raw + ":" + std::to_string(j)).substr(0, 24);
            assigned.insert(id);
            ids[raw] = id;
            if (!last) throw Error("tool call missing assistant event");
            projected.at(last)["calls"].push_back(
                {{"id", id}, {"name", p.at("name")}, {"arguments", p.at("arguments")}});
        } else if (type == "tool_result") {
            auto id = p.at("call_id").get<std::string>();
            if (ids.contains(id))
                projected.push_back({{"type", "tool"},
                                     {"call_id", ids.at(id)},
                                     {"content", p.at("content")},
                                     {"status", p.at("status")}});
            ids.erase(id);
            // Messages requires all tool_result blocks before any text in the user message.
            if (ids.empty()) {
                for (auto& note : deferred_notes)
                    projected.push_back(std::move(note));
                deferred_notes.clear();
            }
        }
    }
    for (auto& note : deferred_notes)
        projected.push_back(std::move(note));
    Json req_item = {{"type", "request"},
                     {"available", names},
                     {"protocol", anthropic ? "anthropic" : "responses"},
                     {"model", request.at("model")},
                     {"from", 1},
                     {"omit_before", 0},
                     {"extra", request.at("payload").value("extra", Json::object())},
                     {"wire", req_wire}};
    if (request.at("payload").contains("max_output_tokens"))
        req_item["max_output_tokens"] = request.at("payload").at("max_output_tokens");
    projected.push_back(std::move(req_item));
    return request_body(projected, projected.size() - 1);
}
}
