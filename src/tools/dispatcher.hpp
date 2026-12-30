#pragma once
#include "core/types.hpp"
#include "harness/files.hpp"

namespace kilncode {
class Log;
class Registry;
class Harness;
class WaveScheduler;

enum class WaveOutcome { Required, Failed, Incomplete, Verified, Succeeded };

struct ToolHost {
    virtual ~ToolHost() = default;
    virtual const Settings& settings() const = 0;
    virtual const Options& options() const = 0;
    virtual const Unit& unit() const = 0;
    virtual const std::string& actor() const = 0;
    virtual const Log& log() const = 0;
    virtual WaveOutcome outcome() const = 0;
    virtual void check() = 0;
    virtual Json authorize(const std::string& name, const Json& args) = 0;
    virtual void hook_note(const std::string& text) = 0;
    virtual Result send_tool(const Json& args) = 0;
    virtual void post_board(const std::string& text, const std::string& type = "notice") = 0;
    virtual void shell_output(std::string_view) {}
};

class ToolDispatcher {
    ToolHost& host_;
    Harness& files_;
    Registry& plugins_;
    WaveScheduler& scheduler_;
    uint64_t unit_mail_ = 0;
    Result invoke(const std::string& name, const Json& args);

  public:
    ToolDispatcher(ToolHost& host, Harness& files, Registry& plugins, WaveScheduler& scheduler)
        : host_(host), files_(files), plugins_(plugins), scheduler_(scheduler) {}
    Json schemas() const;
    std::string instructions() const;
    std::string hooks(const std::string& point, Json data);
    Result dispatch(const Json& call, const Json& table, std::vector<std::string> spawn_ids = {});
    static void validate(const Json& schema, const Json& data, const std::string& at = "arguments",
                         bool enforce_max_items = true);
};
} // namespace kilncode
