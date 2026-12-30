#pragma once
#include "core/types.hpp"
#include "protocol/protocol.hpp"
#include <deque>

namespace kilncode {
using Emitter = std::function<void(const Json&)>;
class Log {
    Settings& cfg_;
    std::string corps_, actor_;
    RoleKind role_ = RoleKind::Commander;
    Fd fd_;
    fs::path path_;
    fs::path created_path_;
    uint64_t committed_offset_ = 0;
    bool poisoned_ = false;
    Json events_ = Json::array();
    Json setup_;
    Json pending_mail_ = Json::array();
    size_t first_event_ = 0, last_anchor_ = 0;
    std::deque<uint64_t> turn_offsets_;
    size_t setup_tokens_ = 0, estimated_tokens_ = 0, reported_tokens_ = 0;
    size_t pending_input_tokens_ = 0;
    void account(const Json& event);
    void discard_compacted();

  public:
    Emitter publish;
    Log(Settings& cfg, std::string corps, std::string actor, const fs::path& path, bool resume,
        RoleKind role = RoleKind::Commander);
    ~Log();
    const Json& events() const { return events_; }
    uint64_t seq() const { return first_event_ + events_.size(); }
    const Json& event(size_t index) const { return events_.at(index - first_event_); }
    Json recent_turns(int count) const;
    void append(std::string type, Json payload, Json opaque = Json(nullptr),
                const ModelProfile* used = nullptr);
    void repair();
    void setup(const std::string& instructions, const Json& tools);
    Json request();
    size_t tokens() const;
    size_t clear_context();
    bool compact(bool manual, bool preparing_request = false);
};

inline bool clears_context(const Json& event) {
    return event.at("type") == "compaction" && event.at("payload").value("trigger", "") == "clear";
}

Json compile_request(const Json& events, size_t index);
std::string encode_wave_report(Json& report);
Json tail_turns(const Json& events, int count);
Json session_files(const Paths& paths);
int history(const Settings& cfg, const Options& opt, const std::function<bool()>& confirm_clean = {});
}
