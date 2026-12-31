#pragma once
#include "core/types.hpp"
#include "plugin/registry.hpp"
#include <string>
#include <vector>

namespace kilncode {

enum class WaveOutcome { Required, Failed, Incomplete, Verified, Succeeded };

struct WorkspaceEnvSnapshot {
    std::string cwd;
    std::string workspace_state;
    std::string shell = "/bin/sh";
    std::string current_date;
    std::string permission_mode;
};

struct PromptContext {
    WorkspaceEnvSnapshot env;
    const Unit& unit;
    std::string actor;
    std::string commander_id;
    bool swarm = false;
    WaveOutcome outcome = WaveOutcome::Required;
    std::vector<std::string> presets;
    const std::vector<SkillSummary>& skills;
    std::string agents_md;
};

WorkspaceEnvSnapshot capture_workspace_env(const fs::path& root, std::string permission_mode);
std::string build_instructions(const PromptContext& ctx);

} // namespace kilncode
