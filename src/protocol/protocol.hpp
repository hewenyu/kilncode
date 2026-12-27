#pragma once
#include "core/common.hpp"

namespace kilncode {
Json request_body(const Events& events, size_t request_index);
Json complete(const TransportOptions& config, const Json& body, const TextSink& output);
void post(const TransportOptions& config, const Json& body,
          const std::function<void(const Json&)>& receive);
Json http_get_json(const std::string& url,
                   const std::vector<std::pair<std::string, std::string>>& headers,
                   bool allow_internal_http, const std::vector<std::string>& secret_values,
                   const std::function<void()>& pump);
}
