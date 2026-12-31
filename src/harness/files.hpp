#pragma once
#include "core/common.hpp"
#include <optional>
#include <sys/stat.h>
#include <sys/types.h>

namespace kilncode {

struct Result {
    std::string content;
    std::string status = "ok";
    bool changed = false;
    Json details = Json::object();
};

bool is_private_name(std::string_view name);
bool is_workspace_skill_relpath(std::string_view rel);
bool same_host_path(const fs::path& a, const fs::path& b);
std::string normalize_glob(std::string glob);
bool match_path_glob(const std::string& glob, const std::string& path);

class Files {
    fs::path root_, home_;

  public:
    Files(fs::path root, fs::path home) : root_(std::move(root)), home_(std::move(home)) {}
    Fd open_dir(const fs::path& relative, bool create = false) const;
    std::string load(const fs::path& path, struct stat* out_stat = nullptr) const;
    void read_chunks(const fs::path& path, size_t cap, const TextSink& consume,
                     struct stat* out_stat) const;
    // Throw before unlink. A returned error concerns only post-unlink directory sync.
    [[nodiscard]] std::error_code remove_checked(const fs::path& path, const std::string& before);
    fs::path checked(std::string_view name, bool allow_skill_read = false) const;
    std::string instructions() const;
    static std::string numbered(const std::string& text, const Json& args);
    // Throw before publication. A returned error concerns only post-publication sync/cleanup.
    [[nodiscard]] std::error_code write_checked(const fs::path& path, const std::string* expected,
                                                const std::string& after,
                                                std::optional<mode_t> explicit_mode = std::nullopt);
};

}
