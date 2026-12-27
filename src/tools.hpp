#pragma once
#include "common.hpp"
#include <map>

namespace kiln {
struct Result {
    std::string content;
    std::string status = "ok";
};

class Files {
    const Config& config_;
    std::map<std::string, std::string> snapshots_;
    fs::path checked(std::string_view name) const;
    std::string load(const fs::path& path) const;

  public:
    explicit Files(const Config& config) : config_(config) {}
    std::string instructions() const;
    std::string list(const Json& args) const;
    std::string search(const Json& args) const;
    std::string read(const Json& args);
    std::string change(const Json& args, bool edit);
};

Result shell(const Json& args);

class Tools {
    struct Tool {
        Json schema;
        bool read_only;
        std::function<Result(const Json&)> invoke;
    };
    const Config& config_;
    Files files_;
    std::vector<Tool> tools_;

  public:
    explicit Tools(const Config& config);
    Tools(const Tools&) = delete;
    Tools& operator=(const Tools&) = delete;
    Json definitions() const;
    std::string instructions() const { return files_.instructions(); }
    Result run(const Json& call);
};
}
