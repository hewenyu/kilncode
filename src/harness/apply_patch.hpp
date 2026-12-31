#pragma once
#include "core/common.hpp"
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kilncode {

struct PatchFileResult {
    char op = 'M'; // 'A' (add), 'M' (modify), 'D' (delete), 'R' (rename/move)
    std::string path;
    std::string moved_from;
    int added = 0;
    int removed = 0;
    std::string diff_preview; // concise unified diff lines (bounded <= 4 KiB) for TUI/approval
};

struct PatchOutcome {
    std::string summary; // "Success. Updated the following files:\nM a.py (+3/-1)\n..."
    std::vector<PatchFileResult> files;
    std::vector<Json> changes; // exact file journal rows committed
};

struct PatchPreview {
    std::vector<std::string> target_paths; // all validated relative paths touched (sources + move destinations)
    std::string diff_summary;              // concise diff preview for approval UI (bounded <= 4 KiB)
    bool has_delete = false;               // true if any hunk deletes a file
    bool has_move = false;                 // true if any hunk moves/renames a file
    std::vector<PatchFileResult> files;    // per-hunk preview metadata
};

struct UpdateFileChunk {
    std::optional<std::string> change_context;
    std::vector<std::string> old_lines;
    std::vector<std::string> new_lines;
    std::vector<std::pair<size_t, size_t>> context_line_indices;
    bool is_end_of_file = false;
};

struct PatchHunk {
    enum class Kind { AddFile, DeleteFile, UpdateFile };
    Kind kind = Kind::UpdateFile;
    std::string path;
    std::string move_path; // non-empty for UpdateFile with "*** Move to: "
    std::string contents;  // AddFile contents
    std::vector<UpdateFileChunk> chunks;
    size_t line_number = 0;
};

struct ParsedPatch {
    std::vector<PatchHunk> hunks;
    std::optional<std::string> environment_id;
};

// Parses exact Codex apply_patch grammar (with lenient heredoc stripping).
// Throws Error with exact Codex diagnostic on malformed patch/hunks.
ParsedPatch parse_codex_patch(std::string_view patch_text);

// Exact 4-pass Codex seek_sequence (exact -> trim_end -> trim -> Unicode punctuation normalized).
std::optional<size_t> seek_sequence(const std::vector<std::string>& lines,
                                    const std::vector<std::string>& pattern, size_t start,
                                    bool eof);

} // namespace kilncode
