#pragma once
#include "core/types.hpp"

namespace kilncode {
class Corps;
class Registry;
class Harness;
class WaveScheduler;
class ToolDispatcher {
    Corps& corps_;
    Harness& files_;
    Registry& plugins_;
    WaveScheduler& scheduler_;
    uint64_t unit_mail_ = 0;
    Result invoke(const std::string& name, const Json& args);

  public:
    ToolDispatcher(Corps& corps, Harness& files, Registry& plugins, WaveScheduler& scheduler)
        : corps_(corps), files_(files), plugins_(plugins), scheduler_(scheduler) {}
    Json schemas() const;
    std::string instructions() const;
    std::string hooks(const std::string& point, Json data);
    Result dispatch(const Json& call, const Json& table, std::vector<std::string> spawn_ids = {});
    static void validate(const Json& schema, const Json& data, const std::string& at = "arguments",
                         bool enforce_max_items = true);
};
} // namespace kilncode
