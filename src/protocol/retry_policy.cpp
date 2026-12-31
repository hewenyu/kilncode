#include "core/types.hpp"
#include "protocol/auth.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <chrono>
#include <optional>
#include <poll.h>
#include <random>

namespace kilncode {
namespace {
int jittered_delay(int base_ms, int max_ms) {
    int clamped = std::clamp(base_ms, 0, max_ms);
    if (clamped < 50) return clamped;
    thread_local std::mt19937 rng{std::random_device{}()};
    std::uniform_real_distribution<double> dist(0.8, 1.2);
    return std::clamp(static_cast<int>(clamped * dist(rng)), 0, max_ms);
}

void wait_with_countdown(int wait_ms, int attempt, int max_attempts, const std::string& reason,
                         const Pump& pump, const ProgressSink& progress,
                         const std::function<bool()>& should_preempt = {}) {
    if (wait_ms <= 0) {
        if (pump) pump();
        if (interrupted) throw Cancelled("interrupted");
        if (should_preempt && should_preempt()) throw SteeringPreempted("steering preempted");
        return;
    }
    const auto until = Clock::now() + std::chrono::milliseconds(wait_ms);
    auto last_emit = Clock::time_point{};
    int last_sec = -1;
    for (;;) {
        if (pump) pump();
        if (interrupted) throw Cancelled("interrupted");
        if (should_preempt && should_preempt()) throw SteeringPreempted("steering preempted");
        const auto now = Clock::now();
        if (now >= until) break;
        const int left_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count());
        const int left_sec = (left_ms + 999) / 1000;
        if (progress && (last_emit == Clock::time_point{} || left_sec != last_sec ||
                         now - last_emit >= std::chrono::milliseconds(250))) {
            StreamProgress ev;
            ev.kind = StreamProgress::Kind::RetryWait;
            ev.phase = StreamPhase::Retrying;
            ev.attempt = attempt;
            ev.max_attempts = max_attempts;
            ev.remaining_ms = left_ms;
            ev.reason = reason;
            progress(ev);
            last_emit = now;
            last_sec = left_sec;
        }
        poll(nullptr, 0, std::min(40, std::max(1, left_ms)));
    }
}
} // namespace

Json exchange_model(const Settings& cfg, const ModelProfile& profile, const Json& body,
                    const Pump& pump, const TextSink& delta,
                    const std::function<void(const Json&)>& on_retry,
                    const ProgressSink& progress,
                    const std::function<bool()>& should_preempt,
                    const ToolCallDoneSink& on_tool_call_done) {
    std::optional<TransportOptions> io;
    int delay = std::min(cfg.base_delay, cfg.max_delay);
    for (int attempt = 1;; ++attempt) {
        if (interrupted) throw Cancelled("interrupted");
        if (should_preempt && should_preempt()) throw SteeringPreempted("steering preempted");
        if (progress) {
            StreamProgress ev;
            ev.kind = StreamProgress::Kind::Phase;
            ev.phase = StreamPhase::Connecting;
            ev.attempt = attempt;
            ev.max_attempts = cfg.attempts;
            progress(ev);
        }
        std::string pending;
        auto stream = [&](std::string_view part) {
            pending += part;
            pending = cfg.clean(std::move(pending));
            // A key can straddle two SSE frames. Never render a possible prefix.
            size_t hold = 0;
            for (const auto& secret : cfg.secret_values) {
                if (secret.size() < 2) continue;
                auto n = std::min(secret.size() - 1, pending.size());
                while (n > hold && !pending.ends_with(std::string_view(secret).substr(0, n)))
                    --n;
                hold = std::max(hold, n);
            }
            if (pending.size() > hold)
                delta(std::string_view(pending).substr(0, pending.size() - hold));
            pending.erase(0, pending.size() - hold);
        };
        try {
            // Discovery uses the same retry budget. Reuse a resolved endpoint for later POSTs.
            if (!io) io = wire_transport(cfg, profile, pump);
            auto reply = complete(*io, body, stream, progress, should_preempt, on_tool_call_done);
            cfg.scrub(reply);
            if (!pending.empty()) delta(pending);
            return reply;
        } catch (const TransportError& e) {
            if (interrupted) throw Cancelled("interrupted");
            if (should_preempt && should_preempt()) throw SteeringPreempted("steering preempted");
            auto reason = cfg.clean(e.what());
            const int wait_ms =
                attempt >= cfg.attempts
                    ? 0
                    : (e.retry_after_ms
                           ? std::clamp(*e.retry_after_ms, 0, cfg.retry_after_max_ms)
                           : jittered_delay(delay, cfg.max_delay));
            if (on_retry)
                on_retry({{"attempt", attempt},
                          {"reason", reason},
                          {"profile", profile.name},
                          {"delay_ms", wait_ms}});
            if (attempt >= cfg.attempts)
                throw Halted(std::to_string(cfg.attempts) + " attempts failed on " + profile.name +
                             ": " + reason);
            wait_with_countdown(wait_ms, attempt, cfg.attempts, reason, pump, progress,
                                should_preempt);
            delay = std::min(cfg.max_delay, delay * 2);
        }
    }
}
} // namespace kilncode
