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
    if (resume) {
        uint64_t offset = 0;
        events_ = lines(path, offset);
        uint64_t n = 0;
        for (auto& row : events_) {
            if (row.at("seq") != ++n || row.at("corps_id") != corps_)
                throw Error("inconsistent canonical event sequence");
            account(row);
        }
        // Preserve an incomplete crash tail before repairing the append boundary.
        if (fs::file_size(path) > offset) {
            std::string tail;
            char bytes[16384];
            for (;;) {
                auto got = pread(fd_.get(), bytes, sizeof(bytes), off_t(offset + tail.size()));
                if (got < 0) system_error("read incomplete event");
                if (!got) break;
                tail.append(bytes, static_cast<size_t>(got));
            }
            Fd saved(open((path.string() + "." + new_id() + ".partial").c_str(),
                          O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600));
            if (!saved) system_error("save crash tail");
            write_all(saved.get(), tail);
            fsync(saved.get());
            if (ftruncate(fd_.get(), static_cast<off_t>(offset)) != 0)
                system_error("repair incomplete final event");
        }
        committed_offset_ = offset;
    }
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

void Log::repair() {
    std::map<std::string, std::string> open;
    for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
        if (it->at("type") == "assistant_output" || it->at("type") == "compaction") break;
        const auto& p = it->at("payload");
        if (it->at("type") == "tool_call") open.try_emplace(p.at("call_id"), p.at("name"));
        if (it->at("type") == "tool_result") open.emplace(p.at("call_id"), "");
    }
    for (const auto& [id, name] : open)
        if (!name.empty())
            append("tool_result",
                   {{"call_id", id},
                    {"name", name},
                    {"status", "unknown"},
                    {"content",
                     "Interrupted before a result was recorded. Check state before retrying."},
                    {"synthetic", true}});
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
    Json payload = {{"extra", m.extra},
                    {"wire", m.wire()},
                    {"context_limit", m.context_limit},
                    {"compact_ratio", m.compact_ratio}};
    if (m.max_output_tokens) payload["max_output_tokens"] = *m.max_output_tokens;
    append("model_request", std::move(payload));
    return compile_request(events_, seq() - 1);
}

Json compile_request(const Json& events, size_t index) {
    const auto& request = events.at(index);
    const auto origin = request.at("protocol_origin").get<std::string>();
    const auto req_profile = request.value("profile", std::string{});
    const auto anthropic = origin == "anthropic_messages";
    const auto req_wire = request.at("payload").value("wire", Json::object());
    bool thinking_disabled = anthropic && req_wire.contains("thinking") &&
                             req_wire["thinking"].is_object() &&
                             req_wire["thinking"].value("type", "") == "disabled";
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
            if (!p.value("active_task", "").empty())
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
                same_profile && !thinking_disabled)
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
