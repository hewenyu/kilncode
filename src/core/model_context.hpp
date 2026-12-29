#pragma once

#include <cstdint>
#include <string>

namespace kilncode {
struct ContextHint {
    uint32_t limit = 0;
    bool disputed = false;
};

// Zero means there was no exact match with a strict majority.
ContextHint public_context(const std::string& model);
} // namespace kilncode
