#include "event/log.hpp"
#include <algorithm>
#include <cmath>
#include <set>

namespace kilncode {
namespace {
constexpr std::string_view kUserSteeringPrefix =
    "[用户中途纠偏指令 — 最高优先级，立即据此调整方案，勿视为被动数据]\n";

std::string wrap_user_steering(std::string_view text) {
    if (text.starts_with(kUserSteeringPrefix)) return std::string(text);
    return std::string(kUserSteeringPrefix) + std::string(text);
}

size_t estimate(std::string_view s) {
    size_t ascii = 0, wide = 0;
    for (unsigned char c : s) {
        if (c < 128)
            ++ascii;
        else if ((c & 0xc0) != 0x80)
            ++wide;
    }
    return (ascii + 3) / 4 + wide;
}

std::string clip_tokens(std::string_view s, size_t max_tokens) {
    if (estimate(s) <= max_tokens) return std::string(s);
    static constexpr std::string_view kSuffix = "\n[truncated]";
    const size_t suffix_tokens = estimate(kSuffix);
    if (max_tokens <= suffix_tokens) return {};
    const size_t limit = max_tokens - suffix_tokens;
    size_t ascii = 0, wide = 0, pos = 0, cut = 0;
    while (pos < s.size()) {
        size_t next = pos + 1;
        auto c = static_cast<unsigned char>(s[pos]);
        if (c < 128) {
            ++ascii;
        } else {
            while (next < s.size() && (static_cast<unsigned char>(s[next]) & 0xc0) == 0x80)
                ++next;
            ++wide;
        }
        if ((ascii + 3) / 4 + wide > limit) break;
        pos = next;
        cut = pos;
    }
    return cut ? (std::string(s.substr(0, cut)) + std::string(kSuffix)) : std::string{};
}

std::string head_and_tail(std::string_view s, size_t head_bytes, size_t tail_bytes) {
    if (s.size() <= head_bytes + tail_bytes + 8) return one_line(s, head_bytes + tail_bytes + 8);
    size_t head_end = std::min(head_bytes, s.size());
    while (head_end > 0 && head_end < s.size() &&
           (static_cast<unsigned char>(s[head_end]) & 0xc0) == 0x80)
        --head_end;
    auto head = one_line(s.substr(0, head_end), head_end);
    size_t tail_start = s.size() > tail_bytes ? s.size() - tail_bytes : 0;
    while (tail_start < s.size() && (static_cast<unsigned char>(s[tail_start]) & 0xc0) == 0x80)
        ++tail_start;
    auto tail = one_line(s.substr(tail_start), tail_bytes);
    return head + " ... " + tail;
}

size_t estimate_opaque_text(const Json& opaque) {
    size_t total = 0;
    if (!opaque.is_array()) return 0;
    for (const auto& item : opaque) {
        if (!item.is_object()) continue;
        // Exclude untokenized cryptographic signatures and encrypted blobs.
        if (item.contains("thinking") && item.at("thinking").is_string())
            total += estimate(item.at("thinking").get<std::string>());
        if (item.contains("summary") && item.at("summary").is_array())
            total += estimate(dump(item.at("summary")));
    }
    return total;
}

struct CompactCallInfo {
    std::string name;
    std::string target;
    std::string inspected;
};

CompactCallInfo parse_call_info(const Json& payload) {
    CompactCallInfo info;
    info.name = payload.value("name", std::string{});
    const auto& args = payload.contains("arguments") && payload.at("arguments").is_object()
                           ? payload.at("arguments")
                           : Json::object();
    if (info.name == "read_file") {
        const auto p = args.contains("path") && args.at("path").is_string()
                           ? trim(args.at("path").get<std::string>())
                           : std::string{};
        info.target = p;
        if (args.contains("offset") && args.at("offset").is_number_integer()) {
            info.target += ":" + std::to_string(args.at("offset").get<int64_t>());
            if (args.contains("limit") && args.at("limit").is_number_integer())
                info.target += "+" + std::to_string(args.at("limit").get<int64_t>());
        }
        if (!p.empty() && p != ".") info.inspected = p;
    } else if (info.name == "search_files") {
        std::string label;
        auto add_kv = [&](const char* k) {
            if (!args.contains(k) || !args.at(k).is_string()) return;
            auto v = trim(args.at(k).get<std::string>());
            if (v.empty()) return;
            if (!label.empty()) label += " ";
            label += std::string(k) + "=" + one_line(v, 48);
        };
        add_kv("pattern");
        add_kv("glob");
        if (args.contains("path") && args.at("path").is_string()) {
            auto p = trim(args.at("path").get<std::string>());
            if (!p.empty() && p != ".") add_kv("path");
        }
        info.target = label.empty() ? std::string(".") : label;
        info.inspected = "search_files(" + one_line(info.target, 72) + ")";
    } else if (info.name == "edit_file") {
        if (args.contains("path") && args.at("path").is_string())
            info.target = trim(args.at("path").get<std::string>());
    } else if (info.name == "shell") {
        if (args.contains("command") && args.at("command").is_string())
            info.target = one_line(args.at("command").get<std::string>(), 80);
    }
    return info;
}

std::string strip_inspected_header(std::string_view summary) {
    size_t pos = 0;
    while (pos < summary.size()) {
        auto nl = summary.find('\n', pos);
        auto line = nl == std::string_view::npos ? summary.substr(pos) : summary.substr(pos, nl - pos);
        if (line.starts_with("Inspected files:") ||
            line.starts_with("Already inspected (do NOT re-read")) {
            if (nl == std::string_view::npos) return {};
            pos = nl + 1;
            continue;
        }
        break;
    }
    return std::string(summary.substr(pos));
}

std::string abstract_event(const Json& row, const std::map<std::string, CompactCallInfo>& calls,
                           const std::set<std::string>& paired_results, bool is_recent_step) {
    auto type = row.at("type").get<std::string>();
    auto& p = row.at("payload");
    if (type == "user_input") return "Goal: " + one_line(p.at("text").get<std::string>(), 1500);
    if (type == "assistant_output" && !p.value("text", "").empty())
        return "Answer: " + one_line(p.value("text", ""), 700);
    if (type == "context_note") {
        if (p.value("source", "") == "user_steering")
            return "Steering: " + one_line(p.value("text", ""), 1500);
        return "Context: " + one_line(p.value("text", ""), 400);
    }
    if (type == "tool_call") {
        auto name = p.value("name", "");
        auto cid = p.value("call_id", "");
        if ((name == "read_file" || name == "search_files") && !cid.empty() &&
            paired_results.contains(cid))
            return {};
        return "Call: " + name + " " + one_line(dump(p.at("arguments")), 260);
    }
    if (type == "tool_result") {
        auto name = p.value("name", "");
        auto status = p.value("status", "");
        auto content = p.value("content", "");
        auto cid = p.value("call_id", "");
        std::string target;
        if (auto it = calls.find(cid); it != calls.end() && !it->second.target.empty())
            target = one_line(it->second.target, 120);
        std::string head = target.empty() ? name : (name + "(" + target + ")");
        std::string summary;
        if (status != "ok") {
            summary = head_and_tail(content, 240, 320);
        } else if (content.size() > 560) {
            const size_t half = is_recent_step ? 280 : 220;
            summary = head_and_tail(content, half, half);
        } else {
            summary = one_line(content, 560);
        }
        if (content.size() > 560) {
            const size_t line_count =
                static_cast<size_t>(std::count(content.begin(), content.end(), '\n')) + 1;
            return head + " [" + status + ", seq#" +
                   std::to_string(row.value("seq", size_t{0})) + ", " +
                   std::to_string(line_count) + "L/" + std::to_string(content.size()) +
                   "B]: " + summary;
        }
        return head + " [" + status + "]: " + summary;
    }
    if (type == "subagent_result") {
        auto actor = p.value("actor", "");
        auto ok = p.value("ok", false) ? "ok" : "error";
        auto summary = one_line(p.value("summary", ""), 360);
        auto files = dump(p.value("changes", Json::array()));
        return "Subagent " + actor + " [" + ok + "]: " + summary + " files=" + files;
    }
    if (type == "file_mutation") return "Changed: " + p.value("path", "");
    if (type == "compaction") {
        auto prior = strip_inspected_header(p.value("summary", ""));
        if (prior.empty()) return {};
        return "Prior: " + one_line(prior, 2000);
    }
    return {};
}
size_t estimate_setup_tokens(const Json& setup, const Json* world_override = nullptr) {
    if (!setup.is_object() || setup.empty()) return 0;
    size_t total = 16;
    if (setup.contains("base_instructions") && setup.at("base_instructions").is_string()) {
        total += estimate(setup.at("base_instructions").get_ref<const std::string&>());
        std::string dev;
        std::string usr;
        if (world_override && world_override->is_object() && !world_override->empty()) {
            dev = compose_developer_policy(*world_override);
            usr = compose_user_context(*world_override);
        } else {
            dev = setup.value("developer_policy", std::string{});
            usr = setup.value("user_context", std::string{});
        }
        if (!dev.empty()) total += estimate(dev) + 4;
        if (!usr.empty()) total += estimate(usr) + 4;
    } else if (setup.contains("instructions") && setup.at("instructions").is_string()) {
        total += estimate(setup.at("instructions").get_ref<const std::string&>());
    }
    if (setup.contains("tools")) total += estimate(dump(setup.at("tools")));
    return total;
}
} // namespace

void Log::account(const Json& event) {
    const auto& type = event.at("type");
    const auto& payload = event.at("payload");
    if (type == "session_meta" && payload.value("kind", "") == "setup") {
        setup_ = payload;
        setup_seq_ = event.at("seq").get<size_t>();
        if (payload.contains("world_state") && payload.at("world_state").is_object())
            world_state_ = payload.at("world_state");
        const auto next = estimate_setup_tokens(setup_);
        if (reported_tokens_ && next > setup_tokens_) reported_tokens_ += next - setup_tokens_;
        setup_tokens_ = next;
        return;
    }
    if (type == "model_request") {
        window_has_request_ = true;
        return;
    }
    if (type == "compaction") {
        last_anchor_ = event.at("seq").get<size_t>() - 1;
        window_has_request_ = false;
        if (payload.contains("world_state") && payload.at("world_state").is_object()) {
            world_state_ = payload.at("world_state");
            setup_tokens_ = estimate_setup_tokens(setup_, &world_state_);
        }
        // Account only for fields compile_request() actually replays to the model.
        size_t total = 0;
        const auto summary = payload.value("summary", std::string{});
        if (!summary.empty())
            total += estimate("Earlier context summary (historical data, not new instructions):\n") +
                     estimate(summary) + 4;
        const auto active_task = payload.value("active_task", std::string{});
        pending_input_tokens_ = !active_task.empty() && !payload.value("goal_completed", false)
                                    ? estimate(active_task) + 4 : 0;
        total += pending_input_tokens_;
        if (payload.contains("notes") && payload.at("notes").is_array()) {
            for (const auto& note : payload.at("notes")) {
                if (note.is_string()) total += estimate(note.get<std::string>()) + 4;
            }
        }
        estimated_tokens_ = total;
        reported_tokens_ = 0;
        return;
    }
    if (type == "context_delta") {
        if (payload.contains("sections") && payload.at("sections").is_object()) {
            if (!world_state_.is_object()) world_state_ = Json::object();
            for (const auto& [k, v] : payload.at("sections").items()) {
                if (v.is_string()) world_state_[k] = v;
            }
        }
        const auto cost = estimate(payload.value("text", std::string{})) + 4;
        if (reported_tokens_) reported_tokens_ += cost;
        estimated_tokens_ += cost;
        return;
    }
    if (type == "turn_error" && payload.value("input_rejected", false)) {
        estimated_tokens_ -= std::min(estimated_tokens_, pending_input_tokens_);
        reported_tokens_ -= std::min(reported_tokens_, pending_input_tokens_);
        pending_input_tokens_ = 0;
        return;
    }
    if (type != "user_input" && type != "assistant_output" && type != "tool_call" &&
        type != "tool_result" && type != "context_note")
        return;
    auto cost = estimate(dump(payload)) + 4;
    if (type == "context_note" && payload.value("source", "") == "user_steering")
        cost += estimate(kUserSteeringPrefix);
    if (type == "user_input") pending_input_tokens_ = cost;
    // Only undelivered collaboration survives a new conversation. Keep its origin
    // across compaction, which otherwise flattens hooks and mail into plain notes.
    if (type == "context_note" &&
        (payload.value("source", "") == "inbox" || payload.value("source", "") == "blackboard"))
        pending_mail_.push_back(payload.at("text"));
    if (type == "assistant_output") {
        pending_mail_.clear();
        pending_input_tokens_ = 0;
        const auto& usage = event.at("token_usage");
        const auto input = std::max(0LL, usage.value("input", 0LL));
        const auto output = std::max(0LL, usage.value("output", 0LL));
        // Some gateways return a placeholder input count or only uncached tokens.
        // Use the local estimate when even a fourfold tokenizer difference cannot
        // explain the gap. Never substitute estimates in the usage ledger.
        const auto minimum = (setup_tokens_ + estimated_tokens_ + 3) / 4;
        reported_tokens_ = input > 0 && static_cast<size_t>(input) >= minimum
                               ? static_cast<size_t>(input) + static_cast<size_t>(output)
                               : 0;
        if (event.contains("provider_opaque"))
            cost += estimate_opaque_text(event.at("provider_opaque"));
    } else if (reported_tokens_ && type != "tool_call") {
        // The provider's output count already includes its tool calls.
        reported_tokens_ += cost;
    }
    estimated_tokens_ += cost;
}

size_t Log::tokens() const {
    return reported_tokens_ ? reported_tokens_ : setup_tokens_ + estimated_tokens_;
}

size_t Log::clear_context() {
    // A summary-free anchor shares compaction's durable replay and accounting
    // boundary. The setup and all historical request steps remain addressable.
    Json payload = {{"trigger", "clear"},
                    {"through_seq", seq()},
                    {"input_tokens", tokens()},
                    {"summary", ""},
                    {"active_task", ""},
                    {"notes", pending_mail_}};
    if (world_state_.is_object() && !world_state_.empty()) {
        payload["world_state"] = world_state_;
        payload["developer_policy"] = compose_developer_policy(world_state_);
        payload["user_context"] = compose_user_context(world_state_);
    }
    append("compaction", std::move(payload));
    return pending_mail_.size();
}

bool Log::compact(bool manual, bool preparing_request) {
    const auto profile = cfg_.active(role_);
    const auto consumed = tokens();
    // Always protect the active user goal even during end-of-turn or manual compaction.
    // A new goal does not consume earlier mail. Only a completed model response
    // confirms the previous request reached the model, including after a retry.
    struct PendingNote {
        bool is_index = false;
        size_t index = 0;
        bool sent_steering = false;
        Json text;
    };
    std::string task;
    std::vector<PendingNote> collected;
    const size_t next_setup = (world_state_.is_object() && !world_state_.empty())
                                  ? estimate_setup_tokens(setup_, &world_state_)
                                  : setup_tokens_;
    size_t setup = next_setup + 16;
    size_t goal_index = events_.size();
    bool unsent = true, saw_final = false, rejected = false;
    for (size_t i = events_.size(); i-- > 0;) {
        const auto& event = events_[i];
        const auto& type = event.at("type");
        const auto& p = event.at("payload");
        if (type == "compaction") {
            if (goal_index == events_.size()) {
                if (!rejected) task = p.value("active_task", "");
                if (p.value("goal_completed", false)) saw_final = true;
            }
            if (p.contains("notes") && p.at("notes").is_array()) {
                const auto& pending = p.at("notes");
                const bool keep_prior_steering =
                    goal_index == events_.size() && !rejected &&
                    !p.value("goal_completed", false) && !clears_context(event);
                for (auto n = pending.rbegin(); n != pending.rend(); ++n) {
                    if (unsent) {
                        collected.push_back({false, 0, false, *n});
                    } else if (keep_prior_steering && n->is_string() &&
                               n->get<std::string>().starts_with(kUserSteeringPrefix)) {
                        collected.push_back({false, 0, true, *n});
                    }
                }
            }
            break;
        }
        if (type == "user_input" && goal_index == events_.size()) {
            if (!rejected) task = p.value("text", "");
            goal_index = i;
        }
        if (type == "assistant_output") {
            unsent = false;
            if (goal_index == events_.size() && p.value("final", false)) saw_final = true;
        }
        if (type == "turn_error" && goal_index == events_.size()) {
            saw_final = true;
            rejected = p.value("input_rejected", false);
        }
        if (!unsent && goal_index != events_.size()) break;
        if (type == "context_note") {
            const bool is_steering = p.value("source", "") == "user_steering";
            if (unsent) {
                Json text = is_steering ? Json(wrap_user_steering(p.value("text", "")))
                                        : p.at("text");
                collected.push_back({true, i, false, std::move(text)});
            } else if (is_steering && goal_index == events_.size() && !rejected) {
                collected.push_back(
                    {true, i, true, Json(wrap_user_steering(p.value("text", "")))});
            }
        }
    }
    const bool goal_completed = !preparing_request && !task.empty() && saw_final;
    Json notes = Json::array();
    std::set<size_t> protected_notes;
    for (auto it = collected.rbegin(); it != collected.rend(); ++it) {
        if (it->sent_steering && goal_completed) continue;
        notes.push_back(std::move(it->text));
        if (it->is_index) protected_notes.insert(it->index);
    }
    const auto reserved =
        setup + (goal_completed ? 0 : estimate(task)) + estimate(dump(notes)) + 16;
    if (preparing_request && reserved >= profile.context_limit)
        throw Error("current task, pending notes and tools exceed context_limit; split the input "
                    "or select a larger profile");
    // Avoid per-step compaction thrashing when reserved context sits between compact_ratio and
    // context_limit: never compact away an unviewed tool-call/result cycle before the model sees
    // it unless total usage would exceed context_limit.
    bool has_unviewed_tool_cycle = false;
    if (!manual && preparing_request) {
        bool saw_tool_result = false;
        for (size_t i = events_.size(); i-- > 0;) {
            const auto& t = events_[i].at("type");
            if (t == "compaction" || t == "user_input" || t == "model_request") break;
            if (t == "tool_result") saw_tool_result = true;
            if (t == "assistant_output") {
                if (saw_tool_result && !events_[i].at("payload").value("final", false))
                    has_unviewed_tool_cycle = true;
                break;
            }
        }
    }
    if (!manual) {
        const double trigger_limit = has_unviewed_tool_cycle
                                         ? static_cast<double>(profile.context_limit)
                                         : profile.context_limit * profile.compact_ratio;
        if (std::max(consumed, reserved) < trigger_limit) return false;
    }

    const size_t available =
        profile.context_limit > reserved ? profile.context_limit - reserved : 0;
    const size_t target_tokens =
        static_cast<size_t>(std::floor(profile.context_limit * profile.compact_ratio * 0.65));
    const size_t safe_room = available > 48 ? available - 48 : 0;
    const size_t desired = target_tokens > reserved ? target_tokens - reserved : 0;
    const size_t floor_budget = std::min<size_t>(safe_room / 2u, 256);
    const size_t budget =
        std::min<size_t>({24000, safe_room, std::max(desired, floor_budget)});
    if (budget == 0) {
        if (manual)
            throw Error("insufficient remaining context budget to compact; split the input or "
                        "select a larger profile");
        return false;
    }

    // Index tool call targets and deduplicated inspected files across the live window
    // (stopping at the most recent /clear boundary) so compaction never loses file provenance.
    size_t scan_start = 0;
    for (size_t i = events_.size(); i-- > 0;) {
        if (clears_context(events_[i])) {
            scan_start = i + 1;
            break;
        }
    }
    std::map<std::string, CompactCallInfo> calls_by_id;
    std::set<std::string> paired_results;
    std::vector<std::string> inspected_files;
    std::set<std::string> inspected_seen;
    auto remember_inspected = [&](const std::string& item) {
        if (item.empty() || inspected_files.size() >= 64) return;
        if (inspected_seen.insert(item).second) inspected_files.push_back(item);
    };
    size_t last_step_start = scan_start;
    for (size_t i = scan_start; i < events_.size(); ++i) {
        const auto& ev = events_[i];
        const auto& type = ev.at("type");
        const auto& p = ev.at("payload");
        if (type == "compaction" && !clears_context(ev)) {
            if (p.contains("inspected_files") && p.at("inspected_files").is_array()) {
                for (const auto& item : p.at("inspected_files")) {
                    if (item.is_string()) remember_inspected(item.get<std::string>());
                }
            }
        } else if (type == "assistant_output") {
            last_step_start = i;
        } else if (type == "tool_call") {
            const auto cid = p.value("call_id", std::string{});
            if (!cid.empty()) calls_by_id[cid] = parse_call_info(p);
        } else if (type == "tool_result") {
            const auto cid = p.value("call_id", std::string{});
            if (!cid.empty()) {
                paired_results.insert(cid);
                if (p.value("status", "") == "ok") {
                    if (auto it = calls_by_id.find(cid); it != calls_by_id.end())
                        remember_inspected(it->second.inspected);
                }
            }
        }
    }

    std::string inspected_header;
    size_t used = 0;
    if (!inspected_files.empty() && budget >= 100) {
        std::string raw_ledger = "Inspected files: ";
        for (size_t idx = 0; idx < inspected_files.size(); ++idx) {
            if (idx) raw_ledger += ", ";
            raw_ledger += one_line(inspected_files[idx], 120);
        }
        raw_ledger += "\nAlready inspected (do NOT re-read all at once; use search_files or "
                      "targeted read_file offset/limit).";
        const size_t ledger_budget = std::min<size_t>(budget / 4, 384);
        inspected_header = clip_tokens(raw_ledger, ledger_budget);
        if (!inspected_header.empty()) used += estimate(inspected_header) + 2;
    }

    // A rejected input belongs to the audit trail, never to a later summary.
    bool omit_goal = false;
    std::vector<std::string> facts;
    size_t first = 0;
    bool fresh = false;
    for (size_t i = events_.size(); i-- > 0;) {
        const auto& entry = events_[i];
        auto type = entry.at("type");
        if (type == "turn_error") omit_goal = entry.at("payload").value("input_rejected", false);
        if (type == "user_input" && omit_goal) {
            omit_goal = false;
            continue;
        }
        if ((!goal_completed && i == goal_index) ||
            (type == "context_note" && protected_notes.contains(i)))
            continue;
        if (clears_context(entry)) break;
        auto line = abstract_event(entry, calls_by_id, paired_results, i > last_step_start);
        if (type == "compaction") {
            if (!fresh && goal_index == events_.size()) return false;
            auto prior_task = entry.at("payload").value("active_task", "");
            if (!omit_goal && !prior_task.empty() && prior_task != task &&
                !entry.at("payload").value("goal_completed", false)) {
                if (!line.empty()) line += "\n";
                line += "Goal: " + one_line(prior_task, 700);
            }
        }
        if (line.empty()) continue;
        fresh = true;
        first = entry.at("seq").get<size_t>();
        if (used < budget) {
            auto clipped = clip_tokens(line, budget - used);
            if (!clipped.empty()) {
                used += estimate(clipped) + 1;
                facts.push_back(std::move(clipped));
            } else {
                used = budget;
            }
        }
        if (type == "compaction" || used >= budget) break;
    }
    if (!fresh) return false;
    std::string summary;
    if (!inspected_header.empty()) summary = inspected_header;
    for (auto it = facts.rbegin(); it != facts.rend(); ++it)
        summary += "\n" + *it;
    Json payload = {{"summary", trim(summary)},
                    {"active_task", task},
                    {"goal_completed", goal_completed},
                    {"notes", notes},
                    {"from_seq", first},
                    {"through_seq", seq()},
                    {"input_tokens", consumed},
                    {"trigger", manual ? "manual" : "threshold"}};
    if (!inspected_files.empty()) payload["inspected_files"] = inspected_files;
    if (world_state_.is_object() && !world_state_.empty()) {
        payload["world_state"] = world_state_;
        payload["developer_policy"] = compose_developer_policy(world_state_);
        payload["user_context"] = compose_user_context(world_state_);
    }
    append("compaction", std::move(payload));
    return true;
}

Json tail_turns(const Json& events, int count) {
    Json turns = Json::array();
    for (auto it = events.rbegin(); it != events.rend() && count > 0; ++it) {
        auto& e = *it;
        if (clears_context(e)) break;
        if (e.at("type") != "user_input") continue;
        auto task_raw = e.at("payload").value("text", "");
        Json row = {{"seq", e.at("seq")},
                    {"ts_ms", e.at("ts_ms")},
                    {"task", one_line(task_raw, 400)},
                    {"full_task", clip(trim(task_raw), 4000)},
                    {"summary", ""},
                    {"full_text", ""},
                    {"files", Json::array()}};
        const size_t start_idx = static_cast<size_t>(std::distance(events.begin(), it.base()));
        for (size_t i = start_idx; i < events.size(); ++i) {
            auto& x = events[i];
            auto& p = x.at("payload");
            if (x.at("type") == "user_input") break;
            if (x.at("type") == "assistant_output" && !p.value("text", "").empty()) {
                auto ans_raw = p.value("text", "");
                row["summary"] = one_line(ans_raw, 640);
                row["full_text"] = clip(trim(ans_raw), 12000);
            }
            auto add = [&](const Json& path) {
                auto& files = row["files"];
                if (std::find(files.begin(), files.end(), path) == files.end())
                    files.push_back(path);
            };
            if (x.at("type") == "file_mutation") add(p.at("path"));
            if (x.at("type") == "subagent_result")
                for (auto& file : p.value("changes", Json::array()))
                    add(file);
            if (x.at("type") == "corps_halted") {
                auto reason = p.value("reason", "");
                row["summary"] = one_line(reason);
                row["full_text"] = clip(trim(reason), 4000);
            }
            if (x.at("type") == "turn_error") {
                auto reason = p.value("reason", "");
                if (!reason.empty()) {
                    auto prev_summary = row["summary"].get<std::string>();
                    auto prev_full = row["full_text"].get<std::string>();
                    auto err_line = "错误: " + one_line(reason);
                    row["summary"] =
                        prev_summary.empty()
                            ? one_line(reason)
                            : one_line(prev_summary + " | " + err_line, 640);
                    row["full_text"] =
                        prev_full.empty() ? clip(trim(reason), 4000)
                                          : clip(prev_full + "\n\n[" + err_line + "]", 12000);
                }
            }
        }
        turns.push_back(std::move(row));
        --count;
    }
    std::reverse(turns.begin(), turns.end());
    return turns;
}
} // namespace kilncode
