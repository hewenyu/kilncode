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
struct RequestInput {
    std::string base_instructions;
    std::string developer_policy;
    std::string user_context;
    std::string instructions; // Fallback for single-string / legacy callers (e.g. Auditor)
    Json tools = Json::array();
    Events items; // Projected conversation items: user, context_delta, assistant, tool
    std::string protocol = "responses"; // "responses" or "anthropic"
    std::string model;
    Json extra = Json::object();
    Json wire = Json::object();
    std::string prompt_cache_key;
    std::optional<int64_t> max_output_tokens;
};
using ToolCallDoneSink = std::function<void(const Json& call)>;
Json request_body(const RequestInput& req);
Json request_body(const Events& events, size_t request_index);
Json complete(const TransportOptions& config, const Json& body, const TextSink& output,
              const ProgressSink& progress = {},
              const std::function<bool()>& should_preempt = {},
              const ToolCallDoneSink& on_tool_call_done = {});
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
                    const std::function<bool()>& should_preempt = {},
                    const ToolCallDoneSink& on_tool_call_done = {});
} // namespace kilncode
