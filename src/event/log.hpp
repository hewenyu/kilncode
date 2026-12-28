#pragma once
#include "core/types.hpp"
#include "protocol/protocol.hpp"

namespace kilncode {
using Emitter = std::function<void(const Json&)>;
class Log {
    Settings& cfg_;
    std::string corps_, actor_;
    RoleKind role_ = RoleKind::Commander;
    Fd fd_;
    fs::path created_path_;
    uint64_t committed_offset_ = 0;
    Json events_ = Json::array();
    size_t setup_tokens_ = 0, estimated_tokens_ = 0, reported_tokens_ = 0;
    void account(const Json& event);

  public:
    Emitter publish;
    Log(Settings& cfg, std::string corps, std::string actor, const fs::path& path, bool resume,
        RoleKind role = RoleKind::Commander);
    ~Log();
    const Json& events() const { return events_; }
    const std::string& actor() const { return actor_; }
    RoleKind role() const { return role_; }
    uint64_t seq() const { return events_.size(); }
    void append(std::string type, Json payload, Json opaque = Json(nullptr),
                const ModelProfile* used = nullptr);
    void repair();
    void setup(const std::string& instructions, const Json& tools);
    Json request();
    size_t tokens() const;
    bool compact(bool manual, bool preparing_request = false);
};

Json compile_request(const Json& events, size_t index);
std::string encode_wave_report(Json& report);
Json tail_turns(const Json& events, int count);
Json session_files(const Paths& paths);
int history(const Settings& cfg, const Options& opt);
}
