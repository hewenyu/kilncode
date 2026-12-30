#pragma once

#include "core/types.hpp"

namespace kilncode {
int web(Settings cfg, Options options, const fs::path& binary);
int web_overview(Settings cfg, Options options);
} // namespace kilncode
