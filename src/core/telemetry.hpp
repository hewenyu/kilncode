#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace kilncode {

enum class StreamPhase { Connecting, Thinking, Responding, PreparingTool, Retrying };

// Live mid-stream telemetry emitted by protocol adapters and retry loops.
// For Kind::Usage, input_tokens is normalized to total prompt tokens across both
// Anthropic Messages (input + cache_creation + cache_read) and OpenAI Responses.
struct StreamProgress {
    enum class Kind { Phase, Usage, Delta, RetryWait } kind = Kind::Phase;
    StreamPhase phase = StreamPhase::Connecting;
    std::string tool_name;
    int64_t input_tokens = -1, output_tokens = -1, cached_tokens = -1, cache_creation_tokens = -1;
    size_t delta_bytes = 0, delta_tokens_est = 0;
    bool is_visible_text = false;
    int attempt = 0, max_attempts = 0, remaining_ms = 0;
    std::string reason;
    std::string tool_target;
    std::string reasoning_summary;
    std::int64_t reasoning_tokens = 0;
    bool reasoning_summary_break = false;
};

struct StepTiming {
    int64_t request_sent_ms = 0, first_byte_ms = -1, first_thinking_ms = -1,
            first_visible_text_ms = -1, first_tool_arg_ms = -1, response_done_ms = -1,
            thinking_ms = 0;
};

using ProgressSink = std::function<void(const StreamProgress&)>;

inline const char* stream_phase_name(StreamPhase phase) {
    switch (phase) {
    case StreamPhase::Connecting: return "connecting";
    case StreamPhase::Thinking: return "thinking";
    case StreamPhase::Responding: return "responding";
    case StreamPhase::PreparingTool: return "tool";
    case StreamPhase::Retrying: return "retrying";
    }
    return "connecting";
}

inline std::string truncate_telemetry_target(std::string_view target, size_t max_chars = 36) {
    if (max_chars == 0 || target.empty()) return {};
    std::string out;
    out.reserve(target.size() < max_chars * 4 ? target.size() : max_chars * 4);
    size_t chars = 0;
    size_t i = 0;
    while (i < target.size()) {
        unsigned char c = static_cast<unsigned char>(target[i]);
        size_t next = i + 1;
        if (c >= 0x80) {
            while (next < target.size() &&
                   (static_cast<unsigned char>(target[next]) & 0xc0) == 0x80)
                ++next;
        }
        if (c == ' ' || c == '\r' || c == '\n' || c == '\t') {
            if (out.empty() || out.back() == ' ') {
                i = next;
                continue;
            }
            if (chars == max_chars) {
                while (!out.empty() && out.back() == ' ') out.pop_back();
                out += "…";
                return out;
            }
            out.push_back(' ');
            ++chars;
            i = next;
            continue;
        }
        if (c < 0x20 || c == 0x7f ||
            (next - i == 2 && c == 0xc2 && static_cast<unsigned char>(target[i + 1]) <= 0x9f)) {
            i = next;
            continue;
        }
        if (chars == max_chars) {
            while (!out.empty() && out.back() == ' ') out.pop_back();
            out += "…";
            return out;
        }
        out.append(target.data() + i, next - i);
        ++chars;
        i = next;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

struct TelemetrySnapshot {
    bool active = false;
    StreamPhase phase = StreamPhase::Connecting;
    std::string label;
    int64_t elapsed_ms = 0;
    int64_t output_tokens = 0;
    double tok_s = -1.0;
    int cache_pct = -1;
    int context_pct = -1;
    bool retrying = false;
    int retry_attempt = 0, retry_max = 0, retry_sec = 0;
    std::string retry_reason;
    std::string mode;
    std::string tool_target;
};

struct LiveTelemetry {
    using TimePoint = std::chrono::steady_clock::time_point;
    bool active = false;
    StreamPhase phase = StreamPhase::Connecting;
    std::string tool_name;
    std::string tool_target;
    std::string reasoning_summary;
    int64_t live_output_tokens = 0, step_output_est = 0, step_output_exact = -1;
    int64_t live_input_tokens = -1;
    double tok_s = -1.0;
    int cache_pct = -1;
    int retry_attempt = 0, retry_max = 0, retry_sec = 0;
    std::string retry_reason;
    int64_t thinking_ms = 0;
    StepTiming timing;
    TimePoint turn_started{}, attempt_started{}, thinking_started{}, first_delta_at{},
        last_unit_emit{};
    bool has_delta = false, in_thinking = false, compacting = false;

    void reset_turn() { *this = LiveTelemetry{}; }

    void reset_attempt() {
        phase = StreamPhase::Connecting;
        tool_name.clear();
        tool_target.clear();
        reasoning_summary.clear();
        step_output_est = 0;
        step_output_exact = -1;
        tok_s = -1.0;
        retry_attempt = retry_max = retry_sec = 0;
        retry_reason.clear();
        thinking_ms = 0;
        timing = {};
        attempt_started = std::chrono::steady_clock::now();
        thinking_started = first_delta_at = {};
        has_delta = in_thinking = false;
    }

    int64_t total_thinking_ms() const {
        int64_t total = thinking_ms;
        if (in_thinking && thinking_started != TimePoint{}) {
            auto extra = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - thinking_started)
                             .count();
            if (extra > 0) total += extra;
        }
        return total;
    }

    int64_t total_output_tokens() const {
        return live_output_tokens +
               (step_output_exact >= 0 ? step_output_exact : step_output_est);
    }
    int64_t output_tokens() const { return total_output_tokens(); }

    std::string semantic_label() const {
        if (compacting) return "整理上下文";
        switch (phase) {
        case StreamPhase::Connecting: return "连接中";
        case StreamPhase::Thinking: return "思考中";
        case StreamPhase::Responding: return "整理回复";
        case StreamPhase::PreparingTool: {
            const auto short_target = truncate_telemetry_target(tool_target, 36);
            if (!short_target.empty()) {
                if (tool_name == "read_file") return "准备读取 " + short_target;
                if (tool_name == "edit_file") return "准备编辑 " + short_target;
                if (tool_name == "shell") return "准备运行 " + short_target;
                if (tool_name == "spawn_unit") return "准备派工 " + short_target;
                return tool_name.empty() ? ("准备工具 " + short_target)
                                         : ("准备 " + tool_name + " " + short_target);
            }
            if (tool_name == "read_file") return "准备读取";
            if (tool_name == "edit_file") return "准备编辑";
            if (tool_name == "shell") return "准备运行检查";
            if (tool_name == "spawn_unit") return "准备派工";
            return tool_name.empty() ? "准备工具" : ("准备 " + tool_name);
        }
        case StreamPhase::Retrying:
            return "限流重试 " + std::to_string(retry_attempt) + "/" +
                   std::to_string(retry_max) +
                   (retry_sec > 0 ? " · " + std::to_string(retry_sec) + "s" : "");
        }
        return "连接中";
    }

    TelemetrySnapshot snapshot(int context_pct, std::string mode) const {
        TelemetrySnapshot s;
        s.active = active;
        s.phase = phase;
        s.label = semantic_label();
        if (active && turn_started != TimePoint{}) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - turn_started)
                          .count();
            s.elapsed_ms = ms > 0 ? ms : 0;
        }
        s.output_tokens = output_tokens();
        s.tok_s = tok_s;
        s.cache_pct = cache_pct;
        s.context_pct = context_pct;
        s.retrying = (phase == StreamPhase::Retrying);
        s.retry_attempt = retry_attempt;
        s.retry_max = retry_max;
        s.retry_sec = retry_sec;
        s.retry_reason = retry_reason;
        s.mode = std::move(mode);
        s.tool_target = tool_target;
        return s;
    }
};

} // namespace kilncode
