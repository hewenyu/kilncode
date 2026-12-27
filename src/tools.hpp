#pragma once
#include "common.hpp"
#include <map>

namespace kiln {
class Mailbox;
class Session;

struct Result {
    std::string content;
    std::string status = "ok";
    bool changed = false;
};

class Files {
    const Config& config_;
    std::map<std::string, std::string> snapshots_;
    std::string load(const fs::path& path) const;

  public:
    explicit Files(const Config& config) : config_(config) {}
    fs::path checked(std::string_view name) const;
    std::string instructions() const;
    std::string list(const Json& args) const;
    std::string search(const Json& args) const;
    std::string read(const Json& args);
    Result change(const Json& args, bool edit);
};

Result shell(const Json& args);
std::vector<Fd> workspace_lock(const Config& config);
Result delegate(const Config& config, Mailbox* mailbox, const std::string& parent,
                const Json& tasks);
Json task_schema();

class Tools {
    enum Access { Read, Write, Shell, Peer, Delegate };
    struct Tool {
        Json schema;
        Access access;
        std::function<Result(const Json&)> invoke;
    };
    const Config& config_;
    Files files_;
    Mailbox* mailbox_;
    std::vector<Tool> tools_;
    bool enabled(Access access) const;

  public:
    Tools(const Config& config, Mailbox* mailbox, const Session& session);
    Tools(const Tools&) = delete;
    Tools& operator=(const Tools&) = delete;
    Json definitions() const;
    Json available() const;
    std::string instructions() const { return files_.instructions(); }
    Result run(const Json& call);
};
}
