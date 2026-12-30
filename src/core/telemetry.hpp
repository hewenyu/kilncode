#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace kilncode {

enum class StreamPhase {
    Connecting,
    Thinking,
    Responding,
    PreparingTool,
    Retrying,
};

// Live mid-stream telemetry emitted by protocol adapters and retry loops.
// For Kind::Usage, input_tokens is normalized to total prompt tokens across both
// Anthropic Messages (input + cache_creation + cache_read) and OpenAI Responses.
struct StreamProgress {
    enum class Kind { Phase, Usage, Delta, RetryWait } kind = Kind::Phase;
    StreamPhase phase = StreamPhase::Connecting;
    std::string tool_name;
    int64_t input_tokens = -1;
    int64_t output_tokens = -1;
    int64_t cached_tokens = -1;
    int64_t cache_creation_tokens = -1;
    size_t delta_bytes = 0;
    size_t delta_tokens_est = 0;
    bool is_visible_text = false;
    int attempt = 0;
    int max_attempts = 0;
    int remaining_ms = 0;
    std::string reason;
};

using ProgressSink = std::function<void(const StreamProgress&)>;

inline const char* stream_phase_name(StreamPhase phase) {
    switch (phase) {
    case StreamPhase::Connecting:
        return "connecting";
    case StreamPhase::Thinking:
        return "thinking";
    case StreamPhase::Responding:
        return "responding";
    case StreamPhase::PreparingTool:
        return "tool";
    case StreamPhase::Retrying:
        return "retrying";
    }
    return "connecting";
}

} // namespace kilncode
