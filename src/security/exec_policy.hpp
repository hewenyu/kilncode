#pragma once
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kilncode {

constexpr size_t kMaxDangerWrapperDepth = 8;

struct ShellSegment {
    std::vector<std::string> words;
    bool has_quotes = false;
    bool has_hash = false;
};

struct DangerVerdict {
    bool dangerous = false;
    bool force_human_approval = false;
    std::string code;
    std::string reason;
};

struct PatchSummary {
    std::vector<std::string> targets;
    bool has_delete = false;
    bool has_move = false;
    bool malformed = false;
    std::string target_summary;
};

// Strict allow-path POSIX shell word-only segment splitter (modeled on Codex
// shell-command/src/bash.rs `try_parse_word_only_commands_sequence`).
// Accepts ONLY plain word-only commands/pipelines/lists joined by `&&`, `||`, `;`, `|`.
// Returns std::nullopt on redirections, subshells `(...)`, command substitutions
// `$(...)` / backticks, background `&`, newlines/control chars, control flow keywords,
// variable assignments, globs/expansions/escapes in unsafe positions, unclosed quotes,
// or comments in compound/quoted commands.
// When `allow_single_unquoted_hash` is true, a single simple unquoted command with `#`
// (such as `echo #direct_exec_literal`) is permitted ONLY for direct_exec (no /bin/sh).
std::optional<std::vector<ShellSegment>>
parse_safe_word_segments(std::string_view cmd, bool allow_single_unquoted_hash = true);

// Danger-scan path segment extractor (modeled on Codex `parse_shell_lc_literal_commands`
// + recursive wrapper unwrapping). Walks ALL segments including inside `;`, `&&`, `||`,
// `|`, `\n`, `(...)`, `$(...)`, backticks, control flow, and redirects, and recursively
// unwraps wrappers (`sh`/`bash`/`zsh`/`dash`/`ksh`/`fish -c|-lc`, `sudo`, `env`, `trap`,
// `xargs`, `eval`, `command`, `exec`, `nohup`, `nice`, `timeout`, `find -exec`) up to
// `kMaxDangerWrapperDepth`. Sets `*depth_exceeded = true` if wrapper nesting exceeds
// `kMaxDangerWrapperDepth` (callers MUST fail closed as dangerous).
// MUST ONLY be used for danger detection, NEVER to prove safety!
std::vector<std::vector<std::string>>
extract_all_segments_for_danger_scan(std::string_view cmd, bool* depth_exceeded = nullptr);

// Deterministic dangerous command classifier (modeled on Codex `is_dangerous_command.rs`).
// - `ForcedRm`, `DestructiveGit`, `DestructiveSystem`, `WrapperDepthExceeded`:
//   `dangerous = true`, `force_human_approval = true` (bypass LLM Auditor, disallow whitelist).
// - `OutsideWorkspaceAccess`:
//   `dangerous = true`, `force_human_approval = false` (block whitelist fast-path, warn Auditor).
DangerVerdict classify_shell_danger(std::string_view cmd, std::string_view workspace_root = {});

// Codex `BANNED_PREFIX_SUGGESTIONS` (exact token sequence match, plus basename fallback for paths).
bool is_banned_whitelist_prefix(const std::vector<std::string>& prefix_tokens);
bool is_banned_whitelist_prefix(std::string_view prefix);

// Checks whether a shell command should have `allow_whitelist = false` in approval modals
// because whitelisting it would approve a banned shell/wrapper/interpreter/runner or bare `git`.
bool is_banned_shell_whitelist_command(std::string_view cmd);

// Extracts affected target paths and delete status from a Codex-format `apply_patch` string
// for Auditor context, `target_path` summary, and `allow_whitelist` gating.
PatchSummary summarize_apply_patch(std::string_view patch);

} // namespace kilncode
