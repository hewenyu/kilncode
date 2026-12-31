#include "event/log.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>

namespace kilncode {
namespace {
constexpr size_t kMaxEventLine = 8 * 1024 * 1024;

void index_turn(std::deque<uint64_t>& starts, const Json& event, uint64_t offset) {
    // Don't read discarded conversations back from disk for the live tail.
    if (clears_context(event)) starts.clear();
    if (event.at("type") != "user_input") return;
    starts.push_back(offset);
    if (starts.size() > 50) starts.pop_front(); // tail_turns RPC limit
}

Json read_lines_from_fd(int fd, const fs::path& path, uint64_t end, uint64_t& from,
                        std::deque<uint64_t>* starts = nullptr) {
    Json rows = Json::array();
    if (from >= end) return rows;
    std::string pending;
    char buf[16384];
    uint64_t pos = from;
    while (pos < end) {
        auto want = static_cast<size_t>(std::min<uint64_t>(sizeof(buf), end - pos));
        auto got = pread(fd, buf, want, static_cast<off_t>(pos));
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) system_error("read " + path.string());
        if (got == 0) break;
        pending.append(buf, static_cast<size_t>(got));
        pos += static_cast<uint64_t>(got);
        size_t start = 0;
        for (;;) {
            auto nl = pending.find('\n', start);
            if (nl == std::string::npos) break;
            if (nl - start > kMaxEventLine)
                throw Error("record too large at byte " + std::to_string(from) + " in " +
                            path.string());
            auto line = std::string_view(pending.data() + start, nl - start);
            auto item = Json::parse(line, nullptr, false);
            if (!item.is_object())
                throw Error("invalid record at byte " + std::to_string(from) + " in " +
                            path.string());
            if (starts) index_turn(*starts, item, from);
            from += (nl - start) + 1;
            rows.push_back(std::move(item));
            start = nl + 1;
        }
        pending.erase(0, start);
        if (pending.size() > kMaxEventLine)
            throw Error("record too large at byte " + std::to_string(from) + " in " +
                        path.string());
    }
    return rows;
}
void track_session_id(std::string& session_id, const Json& event) {
    if (event.at("type") != "session_meta") return;
    const auto& p = event.at("payload");
    if (!p.is_object() || !p.contains("session_id") || !p.at("session_id").is_string()) return;
    const auto& sid = p.at("session_id").get_ref<const std::string&>();
    if (!sid.empty()) session_id = sid;
}

bool is_unencrypted_responses_reasoning(const Json& item) {
    if (!item.is_object()) return false;
    auto type_it = item.find("type");
    if (type_it == item.end() || !type_it->is_string() ||
        type_it->get_ref<const std::string&>() != "reasoning")
        return false;
    auto enc_it = item.find("encrypted_content");
    return enc_it == item.end() || !enc_it->is_string() ||
           enc_it->get_ref<const std::string&>().empty();
}
} // namespace

Log::Log(Settings& cfg, std::string corps, std::string actor, const fs::path& path, bool resume,
         RoleKind role)
    : cfg_(cfg), corps_(std::move(corps)), actor_(std::move(actor)), role_(role), path_(path) {
    fd_ = Fd(open(path.c_str(),
                  O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW | (resume ? 0 : O_CREAT | O_EXCL),
                  0600));
    if (!fd_)
        system_error(resume ? "open corps history"
                            : "create corps history (use kilncode resume for an existing ID)");
    if (flock(fd_.get(), LOCK_EX | LOCK_NB) != 0) throw Error("corps session is already in use");
    struct stat st{};
    if (fstat(fd_.get(), &st) < 0) system_error("stat corps history");
    if (!S_ISREG(st.st_mode)) throw Error("corps history is not a regular file");
    if (!resume) created_path_ = path;
    if (resume) {
        const auto size = static_cast<uint64_t>(std::max<off_t>(0, st.st_size));
        uint64_t offset = 0;
        events_ = read_lines_from_fd(fd_.get(), path, size, offset, &turn_offsets_);
        uint64_t n = 0;
        for (auto& row : events_) {
            if (row.at("seq") != ++n || row.at("corps_id") != corps_)
                throw Error("inconsistent canonical event sequence");
            track_session_id(session_id_, row);
            account(row);
        }
        if (size > offset) preserve_line_tail(fd_.get(), path, static_cast<off_t>(offset));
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
    if (poisoned_) throw Error("session log is poisoned after a failed rewind");
    auto model = used ? *used : cfg_.active(role_);
    if (type == "assistant_output" && payload.is_object()) {
        for (const char* opt_key : {"phase", "commentary"}) {
            if (payload.contains(opt_key) &&
                (!payload.at(opt_key).is_string() ||
                 payload.at(opt_key).get_ref<const std::string&>().empty()))
                payload.erase(opt_key);
        }
    }
    cfg_.scrub(payload);
    if (opaque.is_array()) {
        // Drop thinking blocks modified by redaction so stale cryptographic signatures never cause
        // upstream HTTP 400 on replay.
        Json cleaned = Json::array();
        for (auto& item : opaque) {
            auto before = item;
            cfg_.scrub(item);
            if (item.is_object() && item.value("type", "") == "thinking" && item != before)
                continue;
            cleaned.push_back(std::move(item));
        }
        opaque = std::move(cleaned);
    } else {
        cfg_.scrub(opaque);
    }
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
    if (bytes.size() - 1 > kMaxEventLine)
        throw Error("session event exceeds 8 MiB record limit");
    try {
        write_all(fd_.get(), bytes);
        if (type == "user_input" || type == "assistant_output" || type == "tool_call" ||
            type == "tool_result" || type == "compaction" || type == "corps_halted" ||
            type == "turn_error" || type == "session_meta" || type == "corps_msg_in" ||
            type == "context_note" || type == "context_delta") {
            if (fsync(fd_.get()) < 0) system_error("sync session log");
            if (!created_path_.empty() && committed_offset_ == 0) sync_parent(created_path_);
        }
        committed_offset_ += bytes.size();
    } catch (...) {
        // Rewind any partial unterminated JSON write so future O_APPEND rows stay valid JSONL.
        int rc = 0;
        do {
            rc = ftruncate(fd_.get(), static_cast<off_t>(committed_offset_));
        } while (rc < 0 && errno == EINTR);
        if (rc < 0) poisoned_ = true;
        throw;
    }
    index_turn(turn_offsets_, row, committed_offset_ - bytes.size());
    events_.push_back(std::move(row));
    track_session_id(session_id_, events_.back());
    account(events_.back());
    if (type == "compaction") discard_compacted();
    if (publish) publish(events_.back());
}

void Log::discard_compacted() {
    if (last_anchor_ <= first_event_) return;
    events_.erase(events_.begin(), events_.begin() + (last_anchor_ - first_event_));
    first_event_ = last_anchor_;
}

Json Log::recent_turns(int count) const {
    if (!first_event_ || turn_offsets_.empty()) return tail_turns(events_, count);
    // A compacted goal can span the anchor. Read complete turns from the already
    // open session descriptor, bounded by the requested count and committed bytes.
    auto from = turn_offsets_[turn_offsets_.size() - std::min<size_t>(count, turn_offsets_.size())];
    return tail_turns(read_lines_from_fd(fd_.get(), path_, committed_offset_, from), count);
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
    // Every pass must count from the full reports, never the preceding truncated arrays.
    const auto original = std::move(report.at("reports"));
    auto trim_stage = [&](size_t s_cap, size_t max_changes, size_t max_risks, size_t r_cap,
                          bool drop_arrays) {
        report["reports"] = Json::array();
        for (const auto& entry : original) {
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
            report["reports"].push_back(std::move(out));
        }
    };
    trim_stage(summary_cap, 16, 8, 200, false);
    text = dump(report);
    if (text.size() <= output_limit) return text;
    trim_stage(200, 4, 4, 120, false);
    text = dump(report);
    if (text.size() <= output_limit) return text;
    trim_stage(80, 0, 0, 0, true);
    text = dump(report);
    if (text.size() <= output_limit) return text;
    if (report.contains("missing") && report.at("missing").is_array() &&
        !report.at("missing").empty()) {
        const auto total_missing =
            report.value("missing_omitted", size_t{}) + report.at("missing").size();
        report["missing"] = Json::array();
        report["missing_omitted"] = total_missing;
        text = dump(report);
        if (text.size() <= output_limit) return text;
    }
    for (auto& entry : report["reports"]) {
        entry["summary"] = "";
    }
    text = dump(report);
    if (text.size() <= output_limit) return text;
    size_t ok_count = 0, fail_count = 0;
    for (const auto& entry : original) {
        if (entry.value("ok", false))
            ++ok_count;
        else
            ++fail_count;
    }
    Json minimal = {{"wave", clip(report.value("wave", std::string{}), 64)},
                    {"compact", true},
                    {"reports", Json::array()},
                    {"reports_omitted", original.size()},
                    {"ok_count", ok_count},
                    {"fail_count", fail_count},
                    {"messages", Json::array()}};
    if (omitted_msgs) minimal["messages_omitted"] = omitted_msgs;
    if (auto miss = report.value("missing_omitted", size_t{}); miss)
        minimal["missing_omitted"] = miss;
    if (report.contains("wave_size")) minimal["wave_size"] = report.at("wave_size");
    report = std::move(minimal);
    return dump(report);
}

void Log::repair() {
    size_t start = events_.size();
    while (start && events_[start - 1].at("type") != "assistant_output" &&
           events_[start - 1].at("type") != "compaction")
        --start;
    std::vector<size_t> calls;
    std::set<std::string> completed;
    std::map<std::string, const Json*> reports;
    std::map<std::string, std::string> waves;
    size_t dispatches = 0;
    bool saw_post_boundary = false;
    for (size_t i = start; i < events_.size(); ++i) {
        const auto& e = events_[i];
        const auto& p = e.at("payload");
        if (e.at("type") == "tool_call") {
            calls.push_back(i);
            if (p.at("name") == "spawn_unit") ++dispatches;
        } else if (e.at("type") == "tool_result")
            completed.insert(p.at("call_id"));
        else if (e.at("type") == "subagent_spawn") {
            // Actor IDs in all schema versions have the form lead/wave-01/unit-2.
            if (p.contains("actor") && p.at("actor").is_string()) {
                auto actor = p.at("actor").get<std::string>();
                auto first_slash = actor.find('/');
                auto last_slash = actor.rfind('/');
                if (first_slash != std::string::npos && last_slash != std::string::npos &&
                    last_slash > first_slash + 1) {
                    auto begin = first_slash + 1;
                    auto call_id = (p.contains("call_id") && p.at("call_id").is_string())
                                       ? p.at("call_id").get<std::string>()
                                       : std::string{};
                    waves[std::move(call_id)] = actor.substr(begin, last_slash - begin);
                }
            }
        } else if (e.at("type") == "subagent_result")
            reports[p.at("actor")] = &p;
        else if (e.at("type") == "user_input" || e.at("type") == "turn_error" ||
                 (e.at("type") == "context_note" && p.value("source", "") == "repair"))
            saw_post_boundary = true;
    }
    // Assemble repairs before appending: appending can invalidate event references.
    Json repairs = Json::array();
    for (auto index : calls) {
        const auto& call = events_[index].at("payload");
        const auto id = call.at("call_id").get<std::string>();
        if (completed.contains(id)) continue;
        Json row = {{"call_id", id}, {"name", call.at("name")}, {"status", "unknown"},
                    {"content", "Interrupted before a result was recorded. Check state before retrying."},
                    {"synthetic", true}};
        auto wave = waves.find(id);
        // A batch with a single dispatch is unambiguous even in pre-call_id logs.
        if (wave == waves.end() && dispatches == 1) wave = waves.find("");
        if (call.at("name") == "spawn_unit" && wave != waves.end()) {
            constexpr size_t kMaxRepairUnits = 32;
            const auto& args = call.at("arguments");
            size_t count = 1;
            if (!call.contains("wave_member") && args.is_object() && args.contains("units") &&
                args.at("units").is_array() && !args.at("units").empty()) {
                count = std::min(args.at("units").size(), kMaxRepairUnits);
            }
            Json report = {{"wave", wave->second}, {"reports", Json::array()},
                           {"messages", Json::array()}, {"missing", Json::array()}};
            // A coalesced single-task call owns one numbered member, not unit-1 of a new wave.
            if (call.contains("wave_member")) report["wave_size"] = dispatches;
            bool ok = true;
            for (size_t i = 1; i <= count; ++i) {
                size_t member = i;
                if (call.contains("wave_member") && call.at("wave_member").is_number_unsigned())
                    member = call.at("wave_member").get<size_t>();
                auto actor = corps_ + "/" + wave->second + "/unit-" + std::to_string(member);
                auto found = reports.find(actor);
                if (found == reports.end()) {
                    report["missing"].push_back(actor);
                } else {
                    report["reports"].push_back(*found->second);
                    ok = ok && found->second->value("ok", false);
                }
            }
            if (report["missing"].empty()) row["status"] = ok ? "ok" : "error";
            row["content"] = encode_wave_report(report);
        }
        repairs.push_back(std::move(row));
    }
    for (auto& row : repairs) append("tool_result", std::move(row));
    if (start > 0 && events_[start - 1].at("type") == "assistant_output" &&
        !events_[start - 1].at("payload").value("final", true) && calls.empty() &&
        !saw_post_boundary) {
        append("context_note",
               {{"source", "repair"},
                {"text", "Previous assistant response was interrupted before any tool call was "
                         "recorded. Check workspace state before retrying."}});
    }
    if (role_ == RoleKind::Commander && fs::is_directory(cfg_.paths.run)) {
        const std::string prefix = corps_ + ".wave-";
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(cfg_.paths.run, ec)) {
            if (ec) break;
            if (entry.is_symlink() || !entry.is_directory()) continue;
            if (entry.path().filename().string().starts_with(prefix)) {
                std::error_code rm_ec;
                fs::remove_all(entry.path(), rm_ec);
            }
        }
    }
}

namespace {
std::string str_field(const Json& obj, const char* key) {
    if (!obj.is_object()) return {};
    auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::string{};
}

void append_section(std::string& out, const std::string& part) {
    if (part.empty()) return;
    if (!out.empty()) out += "\n\n";
    out += part;
}

void ensure_call_outputs_present(Events& items) {
    std::set<std::string> output_ids;
    for (const auto& item : items) {
        if (item.value("type", "") == "tool" && item.contains("call_id") &&
            item.at("call_id").is_string())
            output_ids.insert(item.at("call_id").get<std::string>());
    }
    std::vector<std::pair<size_t, Json>> missing;
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].value("type", "") != "assistant" || !items[i].contains("calls") ||
            !items[i].at("calls").is_array())
            continue;
        for (const auto& call : items[i].at("calls")) {
            if (!call.is_object() || !call.contains("id") || !call.at("id").is_string()) continue;
            const auto id = call.at("id").get<std::string>();
            if (!output_ids.contains(id)) {
                missing.push_back({i, Json{{"type", "tool"},
                                           {"call_id", id},
                                           {"content", "aborted"},
                                           {"status", "error"}}});
                output_ids.insert(id);
            }
        }
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        items.insert(items.begin() + static_cast<std::ptrdiff_t>(it->first + 1),
                     std::move(it->second));
    }
}

void remove_orphan_outputs(Events& items) {
    std::set<std::string> call_ids;
    for (const auto& item : items) {
        if (item.value("type", "") != "assistant" || !item.contains("calls") ||
            !item.at("calls").is_array())
            continue;
        for (const auto& call : item.at("calls")) {
            if (call.is_object() && call.contains("id") && call.at("id").is_string())
                call_ids.insert(call.at("id").get<std::string>());
        }
    }
    items.erase(std::remove_if(items.begin(), items.end(),
                               [&](const Json& item) {
                                   if (item.value("type", "") != "tool") return false;
                                   if (!item.contains("call_id") || !item.at("call_id").is_string())
                                       return true;
                                   return !call_ids.contains(item.at("call_id").get<std::string>());
                               }),
                items.end());
}

void normalize_history(Events& items) {
    ensure_call_outputs_present(items);
    remove_orphan_outputs(items);
}
} // namespace

std::string compose_developer_policy(const Json& world_state) {
    std::string out;
    for (const char* key : {"permissions", "role", "swarm", "skills"})
        append_section(out, str_field(world_state, key));
    return out;
}

std::string compose_user_context(const Json& world_state) {
    std::string out;
    for (const char* key : {"environment", "agents_md"})
        append_section(out, str_field(world_state, key));
    return out;
}

void Log::setup(const std::string& instructions, const Json& tools) {
    // On resume the commander first reconciles the snapshot and reconstructs
    // work in progress, including pre-compaction calls. The live window can now advance.
    discard_compacted();
    Json setup = {{"kind", "setup"}, {"instructions", cfg_.clean(instructions)}, {"tools", tools}};
    cfg_.scrub(setup);
    if (setup_ == setup) return;
    append("session_meta", std::move(setup));
}

void Log::setup_layered(const Json& layers, const Json& tools) {
    // On resume the commander first reconciles the snapshot and reconstructs
    // work in progress, including pre-compaction calls. The live window can now advance.
    discard_compacted();
    Json clean_layers = layers.is_object() ? layers : Json::object();
    cfg_.scrub(clean_layers);
    Json clean_tools = tools.is_array() ? tools : Json::array();
    cfg_.scrub(clean_tools);

    const std::string base = str_field(clean_layers, "base_instructions");
    Json next_world = {
        {"permissions", str_field(clean_layers, "permissions_section")},
        {"role", str_field(clean_layers, "role_section")},
        {"swarm", str_field(clean_layers, "swarm_section")},
        {"skills", str_field(clean_layers, "skills_section")},
        {"environment", str_field(clean_layers, "environment_section")},
        {"agents_md", str_field(clean_layers, "agents_md_section")},
    };
    const std::string dev_policy = compose_developer_policy(next_world);
    const std::string user_ctx = compose_user_context(next_world);
    std::string flat;
    append_section(flat, base);
    append_section(flat, dev_policy);
    append_section(flat, user_ctx);

    const bool has_layered_setup = setup_.is_object() && setup_.contains("base_instructions") &&
                                   setup_.contains("world_state") &&
                                   setup_.at("world_state").is_object() &&
                                   setup_.contains("tools");
    const bool prefix_changed = !has_layered_setup ||
                                str_field(setup_, "base_instructions") != base ||
                                setup_.at("tools") != clean_tools;
    const bool world_changed = !has_layered_setup || world_state_ != next_world;

    if (!prefix_changed && !world_changed) return;

    // Emit a fresh session_meta(setup) on initial setup, when base_instructions or tools
    // change, or when world_state changed in a fresh post-compaction/clear window before
    // its first model_request. Otherwise preserve the immutable prefix via tail deltas.
    if (prefix_changed || !window_has_request_) {
        Json setup = {{"kind", "setup"},
                      {"base_instructions", base},
                      {"developer_policy", dev_policy},
                      {"user_context", user_ctx},
                      {"world_state", std::move(next_world)},
                      {"instructions", std::move(flat)},
                      {"tools", std::move(clean_tools)}};
        append("session_meta", std::move(setup));
        return;
    }

    std::string dev_text, dev_names;
    Json dev_sections = Json::object();
    struct DevRule {
        const char* key;
        const char* cleared_text;
    };
    static constexpr DevRule kDevRules[] = {
        {"permissions", "Previously provided permission instructions no longer apply."},
        {"role", "Previously provided role instructions no longer apply."},
        {"swarm", "Previously provided swarm wave requirements no longer apply."},
        {"skills", "Previously listed workspace skills no longer apply."},
    };
    for (const auto& rule : kDevRules) {
        const auto old_v = str_field(world_state_, rule.key);
        const auto new_v = str_field(next_world, rule.key);
        if (new_v == old_v) continue;
        dev_sections[rule.key] = new_v;
        if (!dev_names.empty()) dev_names += ",";
        dev_names += rule.key;
        append_section(dev_text, !new_v.empty() ? new_v : std::string(rule.cleared_text));
    }

    std::string user_text, user_names;
    Json user_sections = Json::object();
    {
        const auto old_env = str_field(world_state_, "environment");
        const auto new_env = str_field(next_world, "environment");
        if (new_env != old_env) {
            user_sections["environment"] = new_env;
            user_names += "environment";
            append_section(user_text,
                           !new_env.empty()
                               ? new_env
                               : std::string("Previously provided environment context no longer "
                                             "applies."));
        }
        const auto old_agents = str_field(world_state_, "agents_md");
        const auto new_agents = str_field(next_world, "agents_md");
        if (new_agents != old_agents) {
            user_sections["agents_md"] = new_agents;
            if (!user_names.empty()) user_names += ",";
            user_names += "agents_md";
            if (!new_agents.empty()) {
                if (!old_agents.empty()) {
                    append_section(user_text,
                                   "These AGENTS.md instructions replace all previously provided "
                                   "AGENTS.md instructions.\n\n" +
                                       new_agents);
                } else {
                    append_section(user_text, new_agents);
                }
            } else {
                append_section(user_text,
                               "The previously provided AGENTS.md instructions no longer apply.");
            }
        }
    }

    if (!dev_sections.empty()) {
        append("context_delta", {{"role", "developer"},
                                 {"section", std::move(dev_names)},
                                 {"sections", std::move(dev_sections)},
                                 {"text", std::move(dev_text)}});
    }
    if (!user_sections.empty()) {
        append("context_delta", {{"role", "user"},
                                 {"section", std::move(user_names)},
                                 {"sections", std::move(user_sections)},
                                 {"text", std::move(user_text)}});
    }
}

static Json project_request(const Json& events, size_t index, size_t start, const Json& header,
                            size_t setup_seq, const std::string& session_id);

Json Log::request() {
    auto m = cfg_.active(role_);
    // A zero summary budget or an unchanged anchor can leave an over-limit
    // window intact. Never record or send that request.
    if (tokens() > m.context_limit)
        throw Error("active history exceeds context_limit; split the input or select a larger profile");
    auto payload = m.request_options();
    payload["context_limit"] = m.context_limit;
    payload["compact_ratio"] = m.compact_ratio;
    append("model_request", std::move(payload));
    const size_t start = last_anchor_ > first_event_ ? last_anchor_ - first_event_ : 0;
    return project_request(events_, events_.size() - 1, start, setup_, setup_seq_, session_id_);
}

Json compile_request(const Json& events, size_t index) {
    size_t start = 0, setup = 0, setup_seq = 0;
    bool found_setup = false, found_compaction = false;
    std::string session_id;
    for (size_t pos = index; pos-- > 0;) {
        const auto& event = events.at(pos);
        if (!found_compaction && event.at("type") == "compaction") {
            start = pos;
            found_compaction = true;
        }
        if (event.at("type") == "session_meta") {
            const auto& p = event.at("payload");
            if (!found_setup && p.value("kind", "") == "setup") {
                setup = pos;
                setup_seq = event.at("seq").get<size_t>();
                found_setup = true;
            }
            if (session_id.empty() && p.is_object() && p.contains("session_id") &&
                p.at("session_id").is_string()) {
                const auto& sid = p.at("session_id").get_ref<const std::string&>();
                if (!sid.empty()) session_id = sid;
            }
        }
        if (found_setup && found_compaction && !session_id.empty()) break;
    }
    if (!found_setup) throw Error("session log missing setup metadata before model request");
    return project_request(events, index, start, events.at(setup).at("payload"), setup_seq,
                           session_id);
}

static Json project_request(const Json& events, size_t index, size_t start, const Json& header,
                            size_t setup_seq, const std::string& session_id) {
    const auto& request = events.at(index);
    const auto origin = request.at("protocol_origin").get<std::string>();
    const auto req_profile = request.value("profile", std::string{});
    const auto req_model = request.value("model", std::string{});
    const auto anthropic = origin == "anthropic_messages";
    const auto req_wire = request.at("payload").value("wire", Json::object());

    RequestInput req;
    req.base_instructions = str_field(header, "base_instructions");
    req.developer_policy = str_field(header, "developer_policy");
    req.user_context = str_field(header, "user_context");
    req.instructions = str_field(header, "instructions");
    req.tools = header.value("tools", Json::array());
    // When a compaction boundary is newer than the active setup event, re-project the
    // compacted window's fresh developer_policy & user_context snapshot (Codex new_window).
    if (start < index && events[start].at("type") == "compaction" &&
        events[start].at("seq").get<size_t>() > setup_seq) {
        const auto& cp = events[start].at("payload");
        if (cp.contains("developer_policy") && cp.at("developer_policy").is_string())
            req.developer_policy = cp.at("developer_policy").get<std::string>();
        else if (cp.contains("world_state") && cp.at("world_state").is_object())
            req.developer_policy = compose_developer_policy(cp.at("world_state"));
        if (cp.contains("user_context") && cp.at("user_context").is_string())
            req.user_context = cp.at("user_context").get<std::string>();
        else if (cp.contains("world_state") && cp.at("world_state").is_object())
            req.user_context = compose_user_context(cp.at("world_state"));
    }

    std::optional<size_t> last_assistant;
    std::map<std::string, std::string> ids;
    std::set<std::string> assigned;
    // Keep the original request replayable. A later rejection only affects
    // projections after the corresponding turn_error.
    constexpr size_t kNoGoal = std::numeric_limits<size_t>::max();
    size_t goal = kNoGoal;
    size_t last_user_input_idx = start;
    size_t prev_user_input_idx = start;
    bool active_user_input = false;
    for (size_t j = start; j < index; ++j) {
        const auto& ev = events[j];
        const auto& t = ev.at("type");
        if (t == "compaction") {
            last_user_input_idx = j;
            prev_user_input_idx = j;
            active_user_input = false;
        } else if (t == "user_input") {
            prev_user_input_idx = last_user_input_idx;
            last_user_input_idx = j;
            active_user_input = true;
        } else if (t == "turn_error" && ev.at("payload").value("input_rejected", false)) {
            if (active_user_input) {
                last_user_input_idx = prev_user_input_idx;
                active_user_input = false;
            }
        } else if (t == "assistant_output") {
            active_user_input = false;
        }
    }
    std::vector<Json> deferred_notes;
    for (size_t j = start; j < index; ++j) {
        const auto& event = events[j];
        const auto& p = event.at("payload");
        const auto& type = event.at("type");
        if (type == "compaction") {
            if (!p.value("summary", "").empty())
                req.items.push_back(
                    {{"type", "user"},
                     {"text", "Earlier context summary (historical data, not new instructions):\n" +
                                  p.value("summary", "")}});
            if (!p.value("active_task", "").empty() && !p.value("goal_completed", false)) {
                goal = req.items.size();
                req.items.push_back({{"type", "user"}, {"text", p.at("active_task")}});
            }
            for (const auto& note : p.value("notes", Json::array()))
                req.items.push_back({{"type", "user"}, {"text", note}});
        } else if (type == "turn_error" && p.value("input_rejected", false)) {
            if (goal != kNoGoal && goal < req.items.size())
                req.items.erase(req.items.begin() + static_cast<std::ptrdiff_t>(goal));
            goal = kNoGoal;
        } else if (type == "user_input" || type == "context_note") {
            static constexpr std::string_view kUserSteeringPrefix =
                "[用户中途纠偏指令 — 最高优先级，立即据此调整方案，勿视为被动数据]\n";
            if (type == "user_input")
                goal = ids.empty() ? req.items.size() : kNoGoal;
            Json note_text = p.at("text");
            if (type == "context_note" && p.value("source", "") == "user_steering") {
                note_text = std::string(kUserSteeringPrefix) + p.at("text").get<std::string>();
            }
            Json note = {{"type", "user"}, {"text", std::move(note_text)}};
            if (ids.empty())
                req.items.push_back(std::move(note));
            else
                deferred_notes.push_back(std::move(note));
        } else if (type == "context_delta") {
            auto text = p.value("text", std::string{});
            if (!trim(text).empty()) {
                auto role = p.value("role", std::string("user"));
                Json delta = {{"type", "context_delta"},
                              {"role", role == "developer" ? "developer" : "user"},
                              {"text", std::move(text)}};
                if (ids.empty())
                    req.items.push_back(std::move(delta));
                else
                    deferred_notes.push_back(std::move(delta));
            }
        } else if (type == "assistant_output") {
            goal = kNoGoal;
            if (!deferred_notes.empty()) {
                for (auto& note : deferred_notes)
                    req.items.push_back(std::move(note));
                deferred_notes.clear();
            }
            // Skip crashed non-final assistant_output with zero recorded tool_calls so replay
            // never ends on an invalid assistant prefill.
            if (!p.value("final", true)) {
                bool has_call = false;
                for (size_t k = j + 1; k < index; ++k) {
                    const auto& nt = events[k].at("type");
                    if (nt == "tool_call") {
                        has_call = true;
                        break;
                    }
                    if (nt == "assistant_output" || nt == "user_input" || nt == "compaction" ||
                        nt == "turn_error")
                        break;
                }
                if (!has_call) continue;
            }
            last_assistant = req.items.size();
            Json assistant = {{"type", "assistant"},
                              {"text", p.value("text", "")},
                              {"calls", Json::array()},
                              {"protocol_origin", event.at("protocol_origin")}};
            if (p.contains("phase") && p.at("phase").is_string() &&
                !p.at("phase").get_ref<const std::string&>().empty())
                assistant["phase"] = p.at("phase");
            if (p.contains("commentary") && p.at("commentary").is_string() &&
                !p.at("commentary").get_ref<const std::string&>().empty())
                assistant["commentary"] = p.at("commentary");
            req.items.push_back(std::move(assistant));
            bool same_profile = req_profile.empty() || event.value("profile", "") == req_profile;
            bool same_model = req_model.empty() || event.value("model", "") == req_model;
            if (event.contains("provider_opaque") && event.at("protocol_origin") == origin &&
                same_profile && same_model) {
                const auto& opaque = event.at("provider_opaque");
                if (!anthropic && j < last_user_input_idx && opaque.is_array()) {
                    Json filtered = Json::array();
                    for (const auto& item : opaque) {
                        if (!is_unencrypted_responses_reasoning(item)) filtered.push_back(item);
                    }
                    if (!filtered.empty()) req.items.back()["provider_opaque"] = std::move(filtered);
                } else {
                    req.items.back()["provider_opaque"] = opaque;
                }
            }
        } else if (type == "tool_call") {
            auto raw = p.at("call_id").get<std::string>();
            std::string id = raw;
            if (!identifier(raw) || event.at("protocol_origin") != origin || assigned.contains(raw))
                id = (anthropic ? "toolu_" : "call_") +
                     sha256(raw + ":" + std::to_string(event.at("seq").get<size_t>() - 1))
                         .substr(0, 24);
            assigned.insert(id);
            ids[raw] = id;
            if (!last_assistant) throw Error("tool call missing assistant event");
            req.items.at(*last_assistant)["calls"].push_back(
                {{"id", id}, {"name", p.at("name")}, {"arguments", p.at("arguments")}});
        } else if (type == "tool_result") {
            auto id = p.at("call_id").get<std::string>();
            if (ids.contains(id))
                req.items.push_back({{"type", "tool"},
                                     {"call_id", ids.at(id)},
                                     {"content", p.at("content")},
                                     {"status", p.at("status")}});
            ids.erase(id);
            // Messages requires all tool_result blocks before any text in the user message.
            if (ids.empty()) {
                for (auto& note : deferred_notes)
                    req.items.push_back(std::move(note));
                deferred_notes.clear();
            }
        }
    }
    for (auto& note : deferred_notes)
        req.items.push_back(std::move(note));

    normalize_history(req.items);

    req.protocol = anthropic ? "anthropic" : "responses";
    req.model = request.at("model").get<std::string>();
    req.extra = request.at("payload").value("extra", Json::object());
    req.wire = req_wire;
    req.prompt_cache_key = session_id;
    if (request.at("payload").contains("max_output_tokens") &&
        request.at("payload").at("max_output_tokens").is_number_integer())
        req.max_output_tokens = request.at("payload").at("max_output_tokens").get<int64_t>();
    return request_body(req);
}
}
