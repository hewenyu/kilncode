#include "core/types.hpp"
#include "protocol/auth.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <optional>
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
} // namespace

Json exchange_model(const Settings& cfg, const ModelProfile& profile, const Json& body,
                    const Pump& pump, const TextSink& delta,
                    const std::function<void(const Json&)>& on_retry) {
    std::optional<TransportOptions> io;
    int delay = std::min(cfg.base_delay, cfg.max_delay);
    for (int attempt = 1;; ++attempt) {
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
            auto reply = complete(*io, body, stream);
            cfg.scrub(reply);
            if (!pending.empty()) delta(pending);
            return reply;
        } catch (const TransportError& e) {
            if (interrupted) throw Cancelled("interrupted");
            auto reason = cfg.clean(e.what());
            const int wait_ms =
                attempt == cfg.attempts
                    ? 0
                    : (e.retry_after_ms > 0 ? std::min(cfg.max_delay, e.retry_after_ms)
                                            : jittered_delay(delay, cfg.max_delay));
            if (on_retry)
                on_retry({{"attempt", attempt},
                          {"reason", reason},
                          {"profile", profile.name},
                          {"delay_ms", wait_ms}});
            if (attempt >= cfg.attempts)
                throw Halted(std::to_string(cfg.attempts) + " attempts failed on " + profile.name +
                             ": " + reason);
            nap(wait_ms, pump);
            delay = std::min(cfg.max_delay, delay * 2);
        }
    }
}
}
