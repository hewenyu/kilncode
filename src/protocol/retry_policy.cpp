#include "event/log.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <optional>

namespace kilncode {
Json exchange_model(const Settings& cfg, const ModelProfile& profile, const Json& body,
                    const Pump& pump, const TextSink& delta, const Emitter& on_retry) {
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
            if (!io) io = cfg.wire(profile, pump);
            auto reply = complete(*io, body, stream);
            cfg.scrub(reply);
            if (!pending.empty()) delta(pending);
            return reply;
        } catch (const TransportError& e) {
            if (interrupted) throw Cancelled("interrupted");
            auto reason = cfg.clean(e.what());
            if (on_retry)
                on_retry({{"attempt", attempt},
                          {"reason", reason},
                          {"profile", profile.name},
                          {"delay_ms", attempt == cfg.attempts ? 0 : delay}});
            if (attempt >= cfg.attempts)
                throw Halted("5 attempts failed on " + profile.name + ": " + reason);
            nap(delay, pump);
            delay = std::min(cfg.max_delay, delay * 2);
        }
    }
}
}
