#pragma once
#include "common.hpp"

namespace kiln {
bool valid_name(const std::string& name);
void save_json(const fs::path& path, const Json& data);
Json read_json(const fs::path& path);
Json peers(const fs::path& board, const std::string& name = "");
void show_peers(const Config& config, const std::string& name, bool json);
void show_mail(const Config& config, const std::string& name, bool json);

class Mailbox {
    fs::path board_;
    Fd lock_;
    Json state_;

  public:
    explicit Mailbox(Config& config);
    void update(const Json& fields);
    const Json& state() const { return state_; }
    std::string name() const { return state_.at("name"); }
    const fs::path& board() const { return board_; }
    Json send(const std::string& to, const std::string& text, const std::string& kind = "note",
              const std::string& reply_to = "");
    Json receive(int wait_seconds = 0, bool consume = true, const std::string& reply_to = "");
    bool pending() const;
    Json recent() const;
};
}
