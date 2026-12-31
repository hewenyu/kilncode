#pragma once
#include "core/common.hpp"
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace kilncode {

enum class SandboxMode { WorkspaceWrite, DangerFullAccess };

struct SandboxSpec {
    SandboxMode mode = SandboxMode::WorkspaceWrite;
    std::filesystem::path workspace_root;
    bool allow_git_write = false;
    bool isolate_network = false;
    std::filesystem::path chdir_path; // optional canonical dir inside workspace_root
};

// Opaque RAII guard keeping any temporary empty mountpoint placeholders alive while
// sandboxed children run and removing them cleanly once the last holder releases.
struct SandboxHold {
    virtual ~SandboxHold() = default;
};

struct SandboxRoMask {
    std::string host_source;
    std::string newroot_target;
    bool use_ro_tmpfs = false;
    bool is_dir = false;
    unsigned long preserve_flags = 0;
};

struct SandboxSubmountRo {
    std::string newroot_target;
    unsigned long preserve_flags = 0;
    bool required = false;
};

// Precomputed async-signal-safe plan built BEFORE fork(), applied in child BEFORE exec().
struct SandboxPlan {
    bool enabled = false;
    bool strict = false;
    bool isolate_network = false;
    SandboxMode mode = SandboxMode::DangerFullAccess;

    // Linux UserNS + MountNS precomputed strings (no heap allocations in child)
    std::string uid_map;
    std::string gid_map;
    std::string stage_dir;
    std::string newroot_dir;
    std::string newroot_stage_dir;
    std::string workspace_root;
    std::string newroot_workspace;
    std::string chdir_path;
    unsigned long root_preserve_flags = 0;

    bool mount_private_tmp = false;
    bool mount_private_var_tmp = false;
    std::string newroot_tmp;
    std::string newroot_var_tmp;
    std::vector<std::string> tmp_mkdir_chain;
    std::vector<std::string> tmp_parent_ro;

    std::vector<SandboxSubmountRo> extra_ro_submounts;
    std::vector<SandboxRoMask> ro_masks;

    // Environment overrides to keep TMPDIR writable inside sandbox (e.g. TMPDIR=/tmp)
    std::vector<std::string> env_overrides;

    // macOS Seatbelt (/usr/bin/sandbox-exec) precomputed policy and -D parameters
    std::string seatbelt_profile;
    std::vector<std::string> seatbelt_params;

    std::shared_ptr<SandboxHold> hold;
};

// Runtime capability probe (cached once per process). Respects KILNCODE_SANDBOX=off.
bool sandbox_available();

// Builds an async-signal-safe plan in the parent process BEFORE fork().
SandboxPlan prepare_sandbox_plan(const SandboxSpec& spec);

// Async-signal-safe on Linux: call in forked child BEFORE exec().
// Returns 0 on success, -2 (with errno) if unshare() was denied/unsupported before any
// namespace change (caller may fall back if !plan.strict), or -1 (with errno) on hard error.
// No-op returning 0 on macOS (where wrap_sandbox_argv() wraps via /usr/bin/sandbox-exec).
int apply_sandbox_in_child(const SandboxPlan& plan) noexcept;

// Wraps argv with `/usr/bin/sandbox-exec -p <profile> [-D...] -- <argv...>` on macOS.
// On Linux or when !plan.enabled, returns argv unchanged.
std::vector<std::string> wrap_sandbox_argv(const SandboxPlan& plan,
                                           const std::vector<std::string>& argv);

} // namespace kilncode
