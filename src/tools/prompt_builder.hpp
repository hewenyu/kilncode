#pragma once
#include "core/types.hpp"
#include "plugin/registry.hpp"
#include <string>
#include <vector>

namespace kilncode {

enum class WaveOutcome { None, Required, Failed, Incomplete, Verified, Succeeded };

struct WorkspaceEnvSnapshot {
    std::string cwd;
    std::string workspace_state;
    std::string shell = "/bin/sh";
    std::string current_date;
    std::string permission_mode;
};

struct PromptLayers {
    // input[0] (developer, permanently immutable across the session)
    std::string base_instructions;
    // Granular WorldState sections for initial input[1] (developer) & input[2] (user)
    // AND for append-only tail diffs (context_delta) without mutating prefix.
    std::string permissions_section;   // developer: <permissions instructions>...</permissions instructions>
    std::string role_section;          // developer: commander ID / worker role / presets / peers
    std::string swarm_section;         // developer: /swarm wave outcome cues (empty when inactive)
    std::string skills_section;        // developer: <skills_instructions>...</skills_instructions>
    std::string environment_section;   // user: <environment_context>...</environment_context>
    std::string agents_md_section;     // user: # AGENTS.md instructions\n\n<INSTRUCTIONS>\n...\n</INSTRUCTIONS>

    std::string developer_policy() const;
    std::string user_context() const;
    std::string flat() const;
    Json to_json() const;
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
PromptLayers build_prompt_layers(const PromptContext& ctx);
std::string build_instructions(const PromptContext& ctx);

} // namespace kilncode
