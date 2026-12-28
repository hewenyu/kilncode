#include "event/log.hpp"
#include <algorithm>
#include <cmath>

namespace kilncode {
namespace {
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

size_t utf8_codepoints(std::string_view s) {
    size_t n = 0;
    for (unsigned char c : s)
        if ((c & 0xc0) != 0x80) ++n;
    return n;
}

std::string clip_codepoints(std::string_view s, size_t max_points) {
    if (utf8_codepoints(s) <= max_points) return std::string(s);
    size_t count = 0, pos = 0;
    while (pos < s.size() && count < max_points) {
        if ((static_cast<unsigned char>(s[pos]) & 0xc0) != 0x80) ++count;
        if (count > max_points) break;
        ++pos;
    }
    while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xc0) == 0x80)
        ++pos;
    return std::string(s.substr(0, pos)) + "\n[truncated]";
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

std::string abstract(const Json& row) {
    auto type = row.at("type").get<std::string>();
    auto& p = row.at("payload");
    if (type == "user_input") return "Goal: " + one_line(p.at("text").get<std::string>(), 1500);
    if (type == "assistant_output" && !p.value("text", "").empty())
        return "Answer: " + one_line(p.value("text", ""), 700);
    if (type == "context_note") return "Context: " + one_line(p.value("text", ""), 400);
    if (type == "tool_call")
        return "Call: " + p.value("name", "") + " " + one_line(dump(p.at("arguments")), 260);
    if (type == "tool_result") {
        auto status = p.value("status", "");
        auto content = p.value("content", "");
        auto summary = status != "ok" ? head_and_tail(content, 240, 320) : one_line(content, 560);
        return p.value("name", "") + " [" + status + "]: " + summary;
    }
    if (type == "subagent_result") {
        auto actor = p.value("actor", "");
        auto ok = p.value("ok", false) ? "ok" : "error";
        auto summary = one_line(p.value("summary", ""), 360);
        auto files = dump(p.value("changes", Json::array()));
        return "Subagent " + actor + " [" + ok + "]: " + summary + " files=" + files;
    }
    if (type == "file_mutation") return "Changed: " + p.value("path", "");
    if (type == "compaction") return "Prior: " + one_line(p.value("summary", ""), 2400);
    return {};
}
} // namespace

void Log::account(const Json& event) {
    const auto& type = event.at("type");
    const auto& payload = event.at("payload");
    if (type == "session_meta" && payload.value("kind", "") == "setup") {
        const auto next = estimate(dump(payload));
        if (reported_tokens_ && next > setup_tokens_) reported_tokens_ += next - setup_tokens_;
        setup_tokens_ = next;
        return;
    }
    if (type == "compaction") {
        estimated_tokens_ = estimate(dump(payload)) + 4;
        reported_tokens_ = 0;
        return;
    }
    if (type != "user_input" && type != "assistant_output" && type != "tool_call" &&
        type != "tool_result" && type != "context_note")
        return;
    auto cost = estimate(dump(payload)) + 4;
    if (type == "assistant_output") {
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

bool Log::compact(bool manual, bool preparing_request) {
    const auto profile = cfg_.active(role_);
    const auto consumed = tokens();
    // Always protect the active user goal even during end-of-turn or manual compaction.
    // A new goal does not consume earlier mail. Only a completed model response
    // confirms the previous request reached the model, including after a retry.
    std::string task;
    Json notes = Json::array();
    size_t setup = setup_tokens_ + 16;
    size_t protected_from = events_.size(), goal_index = events_.size();
    bool unsent = true, saw_final = false;
    for (size_t i = events_.size(); i-- > 0;) {
        const auto& event = events_[i];
        const auto& type = event.at("type");
        const auto& p = event.at("payload");
        if (type == "compaction") {
            if (goal_index == events_.size()) {
                task = p.value("active_task", "");
                if (p.value("goal_completed", false)) saw_final = true;
            }
            if (unsent && p.contains("notes")) {
                const auto& pending = p.at("notes");
                for (auto n = pending.rbegin(); n != pending.rend(); ++n) notes.push_back(*n);
            }
            break;
        }
        if (type == "user_input" && goal_index == events_.size()) {
            task = p.value("text", "");
            goal_index = i;
        }
        if (type == "assistant_output") {
            unsent = false;
            if (goal_index == events_.size() && p.value("final", false)) saw_final = true;
        }
        if (!unsent && goal_index != events_.size()) break;
        if (unsent && type == "context_note") {
            notes.push_back(p.at("text"));
            protected_from = i;
        }
    }
    const bool goal_completed = !preparing_request && !task.empty() && saw_final;
    std::reverse(notes.begin(), notes.end());
    const auto reserved =
        setup + (goal_completed ? 0 : estimate(task)) + estimate(dump(notes)) + 16;
    if (preparing_request && reserved >= profile.context_limit)
        throw Error("current task, pending notes and tools exceed context_limit; split the input "
                    "or select a larger profile");
    if (!manual && std::max(consumed, reserved) < profile.context_limit * profile.compact_ratio)
        return false;

    const size_t available =
        profile.context_limit > reserved ? profile.context_limit - reserved : 0;
    const size_t target_tokens =
        static_cast<size_t>(std::floor(profile.context_limit * profile.compact_ratio * 0.65));
    const size_t safe_room = available > 48 ? available - 48 : available;
    const size_t desired = target_tokens > reserved ? target_tokens - reserved : 0;
    const size_t floor_budget = std::min<size_t>(safe_room / 2u, 256);
    const size_t budget =
        std::min<size_t>({24000, safe_room, std::max(desired, floor_budget)});
    std::vector<std::string> facts;
    size_t used = 0, first = 0;
    bool fresh = false;
    for (size_t i = events_.size(); i-- > 0;) {
        const auto& entry = events_[i];
        auto type = entry.at("type");
        if ((!goal_completed && i == goal_index) ||
            (type == "context_note" && i >= protected_from))
            continue;
        auto line = abstract(entry);
        if (line.empty()) continue;
        if (type == "compaction") {
            if (!fresh && goal_index == events_.size()) return false;
            auto prior_task = entry.at("payload").value("active_task", "");
            if (!prior_task.empty() && prior_task != task &&
                !entry.at("payload").value("goal_completed", false))
                line += "\nGoal: " + one_line(prior_task, 700);
        }
        fresh = true;
        first = entry.at("seq").get<size_t>();
        if (used < budget) {
            facts.push_back(clip_codepoints(line, budget - used));
            used += utf8_codepoints(facts.back()) + 1;
        }
        if (type == "compaction" || used >= budget) break;
    }
    if (!fresh) return false;
    std::string summary;
    for (auto it = facts.rbegin(); it != facts.rend(); ++it)
        summary += "\n" + *it;
    append("compaction", {{"summary", trim(summary)},
                          {"active_task", task},
                          {"goal_completed", goal_completed},
                          {"notes", notes},
                          {"from_seq", first},
                          {"through_seq", seq()},
                          {"input_tokens", consumed},
                          {"trigger", manual ? "manual" : "threshold"}});
    return true;
}

Json tail_turns(const Json& events, int count) {
    Json turns = Json::array();
    for (auto it = events.rbegin(); it != events.rend() && count > 0; ++it) {
        auto& e = *it;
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
            if (x.at("type") == "turn_error" && row["summary"].get<std::string>().empty()) {
                auto reason = p.value("reason", "");
                row["summary"] = one_line(reason);
                row["full_text"] = clip(trim(reason), 4000);
            }
        }
        turns.push_back(std::move(row));
        --count;
    }
    std::reverse(turns.begin(), turns.end());
    return turns;
}
} // namespace kilncode
