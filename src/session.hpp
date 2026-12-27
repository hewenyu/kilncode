#pragma once
#include "common.hpp"

namespace kiln {
struct Recording {
    std::string id;
    fs::path file;
    fs::file_time_type updated;
    std::string role, agent;
};

std::vector<Recording> recordings(const Config& config);
Recording find_session(const Config& config, const std::string& id);
Events read_events(const Recording& recording, bool strict = true);

class Session {
    const Config& config_;
    Fd log_;
    Events events_;

  public:
    explicit Session(const Config& config) : config_(config) {}
    void start(const std::string& instructions, const Json& tools);
    void resume(const std::string& id);
    void reset();
    void refresh(const std::string& instructions, const Json& tools);
    void append(Json event);
    const Events& events() const { return events_; }
    std::string id() const { return events_.front().at("id"); }
};

void inspect(const Config& config, const std::string& command, const std::string& id, bool json,
             std::string_view step = {});
void show(const Events& events, bool json);
void context(const Events& events, std::string_view step = {});
int run_agent(Config config, const std::string& resume, std::string prompt);
}
