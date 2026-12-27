#pragma once
#include "common.hpp"

namespace kiln {
Json request_body(const Events& events, size_t request_index);
Json new_request(const Config& config, const Events& events);
Json complete(const Config& config, const Json& body, const TextSink& output);
void post(const Config& config, const Json& body, const std::function<void(const Json&)>& receive);
}
