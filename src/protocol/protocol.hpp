#pragma once
#include "core/common.hpp"

namespace kilncode {
Json request_body(const Events& events, size_t request_index);
Json complete(const TransportOptions& config, const Json& body, const TextSink& output);
void post(const TransportOptions& config, const Json& body,
          const std::function<void(const Json&)>& receive);
}
