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
std::string abstract(const Json& row) {
    auto type = row.at("type").get<std::string>();
    auto& p = row.at("payload");
    if (type == "user_input") return "Goal: " + one_line(p.at("text").get<std::string>(), 1500);
    if (type == "assistant_output" && !p.value("text", "").empty())
        return "Answer: " + one_line(p.value("text", ""), 700);
    if (type == "context_note") return "Context: " + one_line(p.value("text", ""), 400);
    if (type == "tool_call")
        return "Call: " + p.value("name", "") + " " + one_line(dump(p.at("arguments")), 260);
    if (type == "tool_result")
        return p.value("name", "") + " [" + p.value("status", "") +
               "]: " + one_line(p.value("content", ""), 560);
    if (type == "file_mutation") return "Changed: " + p.value("path", "");
    if (type == "compaction") return "Prior: " + one_line(p.value("summary", ""), 650);
    return {};
}
}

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
        if (event.contains("provider_opaque")) cost += estimate(dump(event.at("provider_opaque")));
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
    const auto& profile = cfg_.profiles.at(cfg_.commander);
    const auto consumed = tokens();
    // Reserve the active task and notes not yet submitted to the provider. Reducing
    // the history must never silently cut an instruction out of the next request.
    std::string task;
    Json notes = Json::array();
    size_t setup = 0, protected_from = events_.size(), goal_index = events_.size();
    if (preparing_request) {
        setup = setup_tokens_ + 16;
        bool unsent = true;
        for (size_t i = events_.size(); i-- > 0;) {
            const auto& event = events_[i];
            const auto& type = event.at("type");
            const auto& p = event.at("payload");
            if (type == "user_input" || type == "compaction") {
                task = type == "user_input" ? p.value("text", "") : p.value("active_task", "");
                if (type == "user_input") goal_index = i;
                break;
            }
            if (type == "assistant_output") unsent = false;
            if (unsent && type == "context_note") {
                notes.push_back(p.at("text"));
                protected_from = i;
            }
        }
        std::reverse(notes.begin(), notes.end());
    }
    const auto reserved = setup + estimate(task) + estimate(dump(notes)) + 16;
    if (preparing_request && reserved >= profile.context_limit)
        throw Error("current task and tools exceed context_limit; shorten the task or select a "
                    "larger profile");
    if (!manual && std::max(consumed, reserved) < profile.context_limit * profile.compact_ratio)
        return false;

    // Never split a tool call/result pair. The summary is a byte budget and the
    // reserved input is a token estimate, so the remaining allowance is conservative.
    const size_t available =
        profile.context_limit > reserved ? profile.context_limit - reserved : 0;
    const size_t budget =
        std::min<size_t>({profile.context_limit / 2u, 24000, available > 48 ? available - 48 : 0});
    std::vector<std::string> facts;
    size_t used = 0, first = 0;
    bool fresh = false;
    for (size_t i = events_.size(); i-- > 0;) {
        const auto& entry = events_[i];
        auto type = entry.at("type");
        if (i == goal_index || (type == "context_note" && i >= protected_from)) continue;
        auto line = abstract(entry);
        if (line.empty()) continue;
        if (type == "compaction") {
            if (!fresh && goal_index == events_.size()) return false;
            auto prior_task = entry.at("payload").value("active_task", "");
            if (!prior_task.empty() && prior_task != task)
                line += "\nGoal: " + one_line(prior_task, 700);
        }
        fresh = true;
        first = entry.at("seq").get<size_t>();
        if (used < budget) {
            facts.push_back(clip(line, budget - used));
            used += facts.back().size() + 1;
        }
        if (type == "compaction" || used >= budget) break;
    }
    if (!fresh) return false;
    std::string summary;
    for (auto it = facts.rbegin(); it != facts.rend(); ++it)
        summary += "\n" + *it;
    append("compaction", {{"summary", trim(summary)},
                          {"active_task", task},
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
        Json row = {{"seq", e.at("seq")},
                    {"ts_ms", e.at("ts_ms")},
                    {"task", one_line(e.at("payload").value("text", ""), 400)},
                    {"summary", ""},
                    {"files", Json::array()}};
        for (size_t i = e.at("seq").get<size_t>(); i < events.size(); ++i) {
            auto& x = events[i];
            auto& p = x.at("payload");
            if (x.at("type") == "user_input") break;
            if (x.at("type") == "assistant_output" && !p.value("text", "").empty())
                row["summary"] = one_line(p.value("text", ""), 640);
            auto add = [&](const Json& path) {
                auto& files = row["files"];
                if (std::find(files.begin(), files.end(), path) == files.end())
                    files.push_back(path);
            };
            if (x.at("type") == "file_mutation") add(p.at("path"));
            if (x.at("type") == "subagent_result")
                for (auto& file : p.value("changes", Json::array()))
                    add(file);
            if (x.at("type") == "corps_halted") row["summary"] = one_line(p.value("reason", ""));
        }
        turns.push_back(std::move(row));
        --count;
    }
    std::reverse(turns.begin(), turns.end());
    return turns;
}
}
