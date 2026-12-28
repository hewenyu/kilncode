#pragma once
#include "core/common.hpp"
#include <optional>
#include <sys/types.h>

namespace kilncode {

struct Result {
    std::string content;
    std::string status = "ok";
    bool changed = false;
    Json details = Json::object();
};

bool is_private_name(std::string_view name);

class Files {
    fs::path root_, home_;

  public:
    Files(fs::path root, fs::path home) : root_(std::move(root)), home_(std::move(home)) {}
    std::string load(const fs::path& path) const;
    std::string load_raw(const fs::path& path, size_t cap = 64 * 1024 * 1024) const;
    void remove_checked(const fs::path& path, const std::string& before);
    fs::path checked(std::string_view name) const;
    std::string instructions() const;
    static std::string numbered(const std::string& text, const Json& args);
    // Throw before publication. A returned error concerns only temporary-link cleanup.
    [[nodiscard]] std::error_code write_checked(const fs::path& path, const std::string* expected,
                                                const std::string& after,
                                                std::optional<mode_t> explicit_mode = std::nullopt);
};

}
