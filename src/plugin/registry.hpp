#pragma once
#include "harness/harness.hpp"

namespace kilncode {
struct Plugin {
    Json manifest;
    fs::path dir;
    fs::path executable;
    bool local = false;
    std::unique_ptr<Child> daemon;
    std::string daemon_fingerprint;
    Clock::time_point last{};
    bool busy = false;
};
struct SkillSummary {
    std::string name, trigger, rel_path;
};
class Registry {
    const Settings& cfg_;
    int unit_channel_;
    std::map<std::string, Plugin> items_;
    std::vector<SkillSummary> skills_;
    int serial_ = 0;

  public:
    explicit Registry(const Settings& cfg, int channel = -1) : cfg_(cfg), unit_channel_(channel) {}
    void reload();
    void reap();
    Json list() const;
    const std::vector<SkillSummary>& skills() const { return skills_; }
    bool global(const std::string& name) const;
    std::string fingerprint(const std::string& name) const;
    std::string executable_preview(const std::string& name) const;
    Json schemas() const;
    const Json* find(const std::string& name, const std::string& kind = "tool") const;
    const Json* find_any(const std::string& name) const;
    Result invoke(const std::string& name, const Json& args, const Pump& pump,
                  const std::optional<std::string>& expected_fp = std::nullopt);
    std::vector<std::string> hooks(const std::string& point) const;
};
bool reserved_tool(std::string_view name);
}
