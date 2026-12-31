#pragma once
#include "core/types.hpp"
#include "harness/apply_patch.hpp"
#include "harness/file_search.hpp"
#include "harness/files.hpp"
#include "harness/pty_exec.hpp"
#include "harness/sandbox.hpp"
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <sys/stat.h>

namespace kilncode {
class Child {
    Fd writer_, reader_, errors_;
    pid_t pid_ = -1;
    int unit_channel_ = -1;
    std::string pending_;
    int status_ = -1;
    bool finished_ = false;
    std::shared_ptr<SandboxHold> sandbox_hold_;
    bool reap();

  public:
    Child(const std::vector<std::string>& args, bool shell, int unit_channel,
          const std::vector<std::string>& extra_env = {},
          const std::optional<SandboxSpec>& sandbox = std::nullopt);
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child();
    bool alive();
    void stop();
    Result communicate(const std::string& input, bool daemon, int timeout, const Pump& pump,
                       const std::function<std::string(std::string)>& clean = {},
                       size_t redact_margin = 0,
                       const std::function<void(std::string_view)>& on_output = {});
    int pid() const { return pid_; }
};
Result execute_shell(const Json& args, const Pump& pump, int unit_channel,
                     const std::function<std::string(std::string)>& clean = {},
                     size_t redact_margin = 0, bool direct_exec = false,
                     const std::function<void(std::string_view)>& on_output = {},
                     const std::optional<SandboxSpec>& sandbox = std::nullopt);
std::string lease_for(const std::string& command);
Fd acquire_lease(const Paths& paths, const std::string& name, const Pump& pump);

struct Version {
    std::string hash, text;
    int64_t mtime = 0;
    int64_t ctime = 0;
    uint64_t ino = 0;
    uint64_t size = 0;
    unsigned mode = 0644;
    bool stored = true;
    bool same(const Version& other) const { return hash == other.hash && mtime == other.mtime; }
    bool present() const { return !hash.empty(); }
};
using Changes = std::map<std::string, Version>;
using Mutation = std::function<void(const Json&)>;
class Harness {
    const Settings& cfg_;
    Files files_;
    std::string actor_;
    mutable std::mutex seen_mu_;
    Changes seen_;
    std::list<std::string> seen_order_;
    std::map<std::string, std::list<std::string>::iterator> seen_pos_;
    size_t seen_text_bytes_ = 0;
    void remember_seen(const std::string& path, Version v);
    void forget_seen(const std::string& path);
    Version snapshot(const std::string& path, bool text_only) const;
    Changes scan(std::map<fs::path, bool>& nonfiles, const Changes* prev = nullptr,
                 int64_t prev_scan_wall_ns = 0) const;
    Json prepare(const std::string& path, const Version& before, const Version& after,
                 const std::string& via) const;
    std::string conflict(const std::string& path, const Version& before,
                         const Version& after) const;
    Result replace(const std::string& path, const Version& before, const Version& after,
                   const std::string& via, Json* committed_row = nullptr,
                   uint64_t rolled_back_turn = 0, const std::string& rolled_back_owner = {});

  public:
    struct ReadCommit {
        std::string path;
        std::optional<Version> version;
    };
    std::string session_id;
    uint64_t turn_id = 0;
    Pump pump;
    Mutation mutation;
    Harness(const Settings& cfg, std::string actor, std::string session = {});
    std::string instructions() const { return files_.instructions(); }
    std::string checked(const std::string& path) const;
    fs::path checked_read_target(const Json& raw, bool allow_skill_read = false) const;
    void forget_reads() {
        std::lock_guard<std::mutex> lock(seen_mu_);
        seen_pos_.clear();
        seen_order_.clear();
        seen_.clear();
        seen_text_bytes_ = 0;
    }
    Result read(const Json& args, ReadCommit* deferred_commit = nullptr);
    void commit_read(ReadCommit commit);
    Result edit(const Json& args);
    PatchPreview preview_patch(std::string_view patch_text) const;
    PatchOutcome apply_patch(std::string_view patch_text,
                             const std::function<bool(std::string_view)>& path_allowed = {});
    std::string search_files(const SearchRequest& req) const;
    Result track(const std::string& name, const std::function<Result()>& invoke);
    Result rollback(const std::string& owner, uint64_t turn = 0);
    std::string territory(const std::string& path) const;
};
void repair_journal(const Paths& paths);
Json journal_view(const Paths& paths, const std::string& owner = {}, size_t limit = 100);
}
