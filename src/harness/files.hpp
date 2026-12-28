#pragma once
#include "core/common.hpp"

namespace kilncode {

struct Result {
    std::string content;
    std::string status = "ok";
    bool changed = false;
    Json details = Json::object();
};

class Files {
    fs::path root_, home_;

  public:
    Files(fs::path root, fs::path home) : root_(std::move(root)), home_(std::move(home)) {}
    std::string load(const fs::path& path) const;
    void remove_checked(const fs::path& path, const std::string& before);
    fs::path checked(std::string_view name) const;
    std::string instructions() const;
    static std::string numbered(const std::string& text, const Json& args);
    // Throw before publication. A returned error concerns only temporary-link cleanup.
    [[nodiscard]] std::error_code write_checked(const fs::path& path, const std::string* expected,
                                                const std::string& after);
};

}
