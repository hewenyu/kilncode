#pragma once
#include "core/common.hpp"

namespace kilncode {
struct AuthenticationError : Error {
    using Error::Error;
};
struct Settings;
struct ModelProfile;
struct AuthSpec;
std::string api_key_endpoint(const std::string& url, ProtocolKind protocol, const AuthSpec& auth);
void validate_base_url(const std::string& url);
Json request_body(const Events& events, size_t request_index);
Json complete(const TransportOptions& config, const Json& body, const TextSink& output);
void post(const TransportOptions& config, const Json& body,
          const std::function<void(const Json&, const std::string&)>& receive,
          const std::function<bool()>& done = {});
Json http_get_json(const std::string& url,
                   const std::vector<std::pair<std::string, std::string>>& headers,
                   bool allow_internal_http, const std::vector<std::string>& secret_values,
                   const std::function<void()>& pump);
Json exchange_model(const Settings& cfg, const ModelProfile& profile, const Json& body,
                    const std::function<void()>& pump, const TextSink& delta,
                    const std::function<void(const Json&)>& on_retry);
}
