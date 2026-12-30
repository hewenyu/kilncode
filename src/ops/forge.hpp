#pragma once
#include "core/types.hpp"
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace kilncode {

struct ShellTemplate {
    std::string tmpl;
    std::vector<std::string> literals;
    std::vector<std::string> slot_raws;
    std::vector<std::string> slot_vals;
};

struct CandidateBundle {
    Json all_candidates = Json::array();
    Json repeated_shell = Json::array();
    Json repeated_steering = Json::array();
    Json forgeable = Json::object();
};

// Parse and normalize a single-line shell command into a parameterizable template.
// Returns std::nullopt when the command has newlines, unclosed quotes, existing
// placeholder braces ("{{" / "}}"), unsupported subshells, or no variable slots.
std::optional<ShellTemplate> normalize_shell_template(std::string_view command);

// Collect exact shell repeats, parameterized shell templates, repeated edit_file
// scripts, and repeated user_steering context notes across session logs.
class CandidateCollector {
    struct ExactGroup {
        std::string code;
        std::string example;
        std::string task;
        std::string ok_task;
        int step = 0;
        int count = 0;
        std::map<std::string, int64_t> statuses;
    };

    struct TemplateGroup {
        std::vector<std::string> literals;
        std::vector<std::string> first_raws;
        std::vector<std::vector<std::string>> vals;
        std::vector<std::set<std::string>> val_sets;
        std::string latest_cmd, latest_ok_cmd;
        std::string example, ok_example;
        std::string task, ok_task;
        int step = 0, ok_step = 0;
        int count = 0;
        std::map<std::string, int64_t> statuses;
    };

    struct ScriptGroup {
        std::string path;
        std::string code;
        std::string example;
        std::string task;
        std::string ok_task;
        int step = 0;
        int count = 0;
        std::map<std::string, int64_t> statuses;
    };

    struct SteeringGroup {
        std::string text;
        int count = 0;
    };

    std::map<std::string, ExactGroup> exact_groups_;
    std::map<std::string, TemplateGroup> template_groups_;
    std::map<std::string, ScriptGroup> script_groups_;
    std::map<std::string, SteeringGroup> steering_groups_;

  public:
    void observe_shell(const std::string& command, const std::string& status,
                       const std::string& actor, int step, const std::string& task);
    void observe_script(const std::string& path, const std::string& code, const std::string& status,
                        const std::string& actor, int step, const std::string& task);
    void observe_steering(const std::string& text);
    CandidateBundle finalize() const;
};

void forge_plugin(const Settings& cfg, const std::string& name, const Json& candidate);
void forge_skill(const Settings& cfg, const std::string& name, const Json& candidate);
void list_workspace_skills(const Settings& cfg, bool json);

} // namespace kilncode
