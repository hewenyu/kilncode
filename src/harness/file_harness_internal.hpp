#pragma once
#include "harness/harness.hpp"

namespace kilncode::file_harness_detail {
void keep(const fs::path& dir, const Version& v);
void recover_pending(const Paths& paths);
Version load_archived_version(const Paths& paths, const std::string& hash, unsigned mode);
} // namespace kilncode::file_harness_detail
