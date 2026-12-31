#pragma once
#include "core/auth_spec.hpp"
#include "core/common.hpp"
#include "core/telemetry.hpp"
#include <map>

namespace kilncode {
struct AuthenticationError : Error {
    using Error::Error;
};
struct SteeringPreempted : Error {
    using Error::Error;
};
struct Settings;
struct ModelProfile;
std::vector<std::string> discover_models(const std::string& url, const std::string& key,
                                         const std::function<void()>& tick,
                                         std::map<std::string, uint32_t>& advertised,
                                         ProtocolKind protocol = ProtocolKind::OpenAIResponses,
                                         std::string_view key_env = {});
Json request_body(const Events& events, size_t request_index);
Json complete(const TransportOptions& config, const Json& body, const TextSink& output,
              const ProgressSink& progress = {},
              const std::function<bool()>& should_preempt = {});
void post(const TransportOptions& config, const Json& body,
          const std::function<void(const Json&, const std::string&)>& receive,
          const std::function<bool()>& done = {},
          const std::function<bool()>& should_preempt = {});
Json http_get_json(const std::string& url,
                   const std::vector<std::pair<std::string, std::string>>& headers,
                   bool allow_internal_http, const std::vector<std::string>& secret_values,
                   const std::function<void()>& pump);
Json exchange_model(const Settings& cfg, const ModelProfile& profile, const Json& body,
                    const std::function<void()>& pump, const TextSink& delta,
                    const std::function<void(const Json&)>& on_retry,
                    const ProgressSink& progress = {},
                    const std::function<bool()>& should_preempt = {});
} // namespace kilncode
