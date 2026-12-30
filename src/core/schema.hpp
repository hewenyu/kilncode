#pragma once
#include "core/common.hpp"
#include <string>

namespace kilncode {
void validate_json_schema(const Json& schema, const Json& value, const std::string& path = "",
                          bool enforce_max_items = true);
} // namespace kilncode
