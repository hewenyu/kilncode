#pragma once
#include "core/types.hpp"

namespace kilncode {
class Corps;
class ToolDispatcher {
    Corps& corps_;

  public:
    explicit ToolDispatcher(Corps& corps) : corps_(corps) {}
    Json schemas() const;
    std::string instructions() const;
    std::string hooks(const std::string& point, Json data);
    Result invoke(const std::string& name, const Json& args, const std::string& call_id);
    Result dispatch(const Json& call);
    static void validate(const Json& schema, const Json& data, const std::string& at = "arguments",
                         bool enforce_max_items = true);
};
} // namespace kilncode
