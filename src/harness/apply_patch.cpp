#include "harness/apply_patch.hpp"
#include "harness/file_harness_internal.hpp"
#include <algorithm>
#include <cstdint>
#include <set>
#include <sys/file.h>

namespace kilncode {
namespace {

constexpr std::string_view kBeginPatchMarker = "*** Begin Patch";
constexpr std::string_view kEndPatchMarker = "*** End Patch";
constexpr std::string_view kAddFileMarker = "*** Add File: ";
constexpr std::string_view kDeleteFileMarker = "*** Delete File: ";
constexpr std::string_view kUpdateFileMarker = "*** Update File: ";
constexpr std::string_view kMoveToMarker = "*** Move to: ";
constexpr std::string_view kEofMarker = "*** End of File";
constexpr std::string_view kChangeContextMarker = "@@ ";
constexpr std::string_view kEmptyChangeContextMarker = "@@";
constexpr std::string_view kEnvironmentIdMarker = "*** Environment ID:";
constexpr size_t kMaxDiffPreviewBytes = 4096;
constexpr size_t kMaxFileBytes = 1024 * 1024;

// Decode one UTF-8 codepoint at s[pos]; returns {0xFFFFFFFFu, 1} on invalid bytes.
std::pair<uint32_t, size_t> decode_utf8(std::string_view s, size_t pos) {
    const unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) return {b0, 1};
    auto cont = [&](size_t off) { return (static_cast<unsigned char>(s[pos + off]) & 0xC0) == 0x80; };
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size() && cont(1)) {
        uint32_t cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu);
        if (cp >= 0x80) return {cp, 2};
    } else if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size() && cont(1) && cont(2)) {
        uint32_t cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
                      (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
        if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) return {cp, 3};
    } else if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size() && cont(1) && cont(2) && cont(3)) {
        uint32_t cp = ((b0 & 0x07u) << 18) | ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
                      ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) |
                      (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
        if (cp >= 0x10000 && cp <= 0x10FFFF) return {cp, 4};
    }
    return {0xFFFFFFFFu, 1};
}

bool is_unicode_whitespace(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\v' || cp == '\f' ||
           cp == 0x0085 || cp == 0x00A0 || cp == 0x1680 || cp == 0x2028 || cp == 0x2029 ||
           cp == 0x202F || cp == 0x205F || cp == 0x3000 || (cp >= 0x2000 && cp <= 0x200A);
}

std::string_view trim_start_unicode(std::string_view s) {
    size_t pos = 0;
    while (pos < s.size()) {
        auto [cp, len] = decode_utf8(s, pos);
        if (cp == 0xFFFFFFFFu || !is_unicode_whitespace(cp)) break;
        pos += len;
    }
    return s.substr(pos);
}

std::string_view trim_end_unicode(std::string_view s) {
    size_t end = s.size();
    while (end > 0) {
        size_t start = end - 1;
        while (start > 0 && end - start < 4 && (static_cast<unsigned char>(s[start]) & 0xC0) == 0x80)
            --start;
        auto [cp, len] = decode_utf8(s, start);
        if (start + len != end || cp == 0xFFFFFFFFu || !is_unicode_whitespace(cp)) break;
        end = start;
    }
    return s.substr(0, end);
}

std::string_view trim_unicode(std::string_view s) { return trim_end_unicode(trim_start_unicode(s)); }

std::string normalise_unicode(std::string_view s) {
    auto t = trim_unicode(s);
    std::string out;
    out.reserve(t.size());
    for (size_t pos = 0; pos < t.size();) {
        auto [cp, len] = decode_utf8(t, pos);
        if ((cp >= 0x2010 && cp <= 0x2015) || cp == 0x2212)
            out.push_back('-');
        else if (cp >= 0x2018 && cp <= 0x201B)
            out.push_back('\'');
        else if (cp >= 0x201C && cp <= 0x201F)
            out.push_back('"');
        else if (cp == 0x00A0 || (cp >= 0x2002 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F ||
                 cp == 0x3000)
            out.push_back(' ');
        else
            out.append(t.substr(pos, len));
        pos += len;
    }
    return out;
}

std::vector<std::string_view> split_rust_lines(std::string_view s) {
    std::vector<std::string_view> out;
    for (size_t pos = 0; pos < s.size();) {
        auto nl = s.find('\n', pos);
        if (nl == std::string_view::npos) {
            out.push_back(s.substr(pos));
            break;
        }
        size_t end = (nl > pos && s[nl - 1] == '\r') ? nl - 1 : nl;
        out.push_back(s.substr(pos, end - pos));
        pos = nl + 1;
    }
    return out;
}

std::optional<std::string> check_boundaries_strict(const std::vector<std::string_view>& lines,
                                                   size_t begin, size_t end) {
    if (begin >= end) return "The first line of the patch must be '*** Begin Patch'";
    auto first = trim_unicode(lines[begin]);
    auto last = trim_unicode(lines[end - 1]);
    if (first == kBeginPatchMarker && last == kEndPatchMarker && end - begin >= 2)
        return std::nullopt;
    if (first != kBeginPatchMarker) return "The first line of the patch must be '*** Begin Patch'";
    return "The last line of the patch must be '*** End Patch'";
}

std::pair<size_t, size_t> check_boundaries_lenient(const std::vector<std::string_view>& lines) {
    auto strict_err = check_boundaries_strict(lines, 0, lines.size());
    if (!strict_err) return {0, lines.size()};
    if (lines.size() >= 4) {
        auto first = lines.front();
        auto last = lines.back();
        if ((first == "<<EOF" || first == "<<'EOF'" || first == "<<\"EOF\"") &&
            last.ends_with("EOF")) {
            auto inner_err = check_boundaries_strict(lines, 1, lines.size() - 1);
            if (!inner_err) return {1, lines.size() - 1};
            throw Error("Invalid patch: " + *inner_err);
        }
    }
    throw Error("Invalid patch: " + *strict_err);
}

void push_context_line(UpdateFileChunk& chunk, std::string line) {
    chunk.context_line_indices.emplace_back(chunk.old_lines.size(), chunk.new_lines.size());
    chunk.old_lines.push_back(line);
    chunk.new_lines.push_back(std::move(line));
}

[[noreturn]] void throw_hunk_error(size_t line_number, const std::string& msg) {
    throw Error("Invalid patch hunk on line " + std::to_string(line_number) + ": " + msg);
}

[[noreturn]] void throw_unexpected_update_line(size_t line_number, std::string_view text) {
    throw_hunk_error(line_number,
                     "Unexpected line found in update hunk: '" + std::string(text) +
                         "'. Every line should start with ' ' (context line), '+' (added line), "
                         "or '-' (removed line)");
}

enum class ParseMode { NotStarted, StartedPatch, AddFile, DeleteFile, UpdateFile, EndedPatch };
enum class LineEnding { Lf, CrLf, Cr };

std::string_view ending_str(LineEnding e) {
    return e == LineEnding::CrLf ? "\r\n" : (e == LineEnding::Cr ? "\r" : "\n");
}

struct Replacement {
    size_t start_idx = 0;
    size_t old_len = 0;
    std::vector<std::string> new_lines;
};

struct SourceLine {
    std::string text;
    std::optional<LineEnding> ending;
};

struct SourceFile {
    std::vector<SourceLine> lines;
    LineEnding preferred_ending = LineEnding::Lf;

    static SourceFile parse(std::string_view contents) {
        SourceFile out;
        std::optional<LineEnding> preferred;
        size_t line_start = 0;
        for (size_t cursor = 0; cursor < contents.size();) {
            LineEnding ending = LineEnding::Lf;
            size_t ending_len = 0;
            if (contents[cursor] == '\r') {
                bool crlf = (cursor + 1 < contents.size() && contents[cursor + 1] == '\n');
                ending = crlf ? LineEnding::CrLf : LineEnding::Cr;
                ending_len = crlf ? 2 : 1;
            } else if (contents[cursor] == '\n') {
                ending_len = 1;
            } else {
                ++cursor;
                continue;
            }
            if (!preferred) preferred = ending;
            out.lines.push_back(
                {std::string(contents.substr(line_start, cursor - line_start)), ending});
            cursor += ending_len;
            line_start = cursor;
        }
        if (line_start < contents.size())
            out.lines.push_back({std::string(contents.substr(line_start)), std::nullopt});
        out.preferred_ending = preferred.value_or(LineEnding::Lf);
        return out;
    }

    std::vector<std::string> line_texts() const {
        std::vector<std::string> out;
        out.reserve(lines.size());
        for (const auto& l : lines) out.push_back(l.text);
        return out;
    }

    void apply_replacements(const std::vector<Replacement>& replacements) {
        auto old_lines = std::move(lines);
        lines.clear();
        lines.reserve(old_lines.size() + 16);
        size_t src_idx = 0;
        for (const auto& rep : replacements) {
            if (rep.start_idx < src_idx) throw Error("overlapping patch replacements detected");
            for (; src_idx < rep.start_idx && src_idx < old_lines.size(); ++src_idx)
                lines.push_back(std::move(old_lines[src_idx]));
            src_idx = std::min(old_lines.size(), src_idx + rep.old_len);
            for (const auto& text : rep.new_lines) lines.push_back({text, preferred_ending});
        }
        for (; src_idx < old_lines.size(); ++src_idx) lines.push_back(std::move(old_lines[src_idx]));
        for (auto& l : lines)
            if (!l.ending) l.ending = preferred_ending;
    }

    std::string into_contents() const {
        std::string out;
        for (const auto& l : lines) {
            out += l.text;
            if (l.ending) out += ending_str(*l.ending);
        }
        return out;
    }
};

std::vector<Replacement> compute_replacements(const std::vector<std::string>& original_lines,
                                              const std::string& path,
                                              const std::vector<UpdateFileChunk>& chunks) {
    std::vector<Replacement> replacements;
    size_t line_index = 0;

    for (const auto& chunk : chunks) {
        if (chunk.change_context) {
            auto idx = seek_sequence(original_lines, {*chunk.change_context}, line_index, false);
            if (!idx) throw Error("Failed to find context '" + *chunk.change_context + "' in " + path);
            line_index = *idx + 1;
        }
        if (chunk.old_lines.empty()) {
            replacements.push_back({original_lines.size(), 0, chunk.new_lines});
            continue;
        }

        auto pattern = chunk.old_lines;
        auto new_slice = chunk.new_lines;
        auto found = seek_sequence(original_lines, pattern, line_index, chunk.is_end_of_file);
        if (!found && !pattern.empty() && pattern.back().empty()) {
            pattern.pop_back();
            if (!new_slice.empty() && new_slice.back().empty()) new_slice.pop_back();
            found = seek_sequence(original_lines, pattern, line_index, chunk.is_end_of_file);
        }
        if (!found) {
            std::string joined;
            for (size_t i = 0; i < chunk.old_lines.size(); ++i) {
                if (i > 0) joined.push_back('\n');
                joined += chunk.old_lines[i];
            }
            throw Error("Failed to find expected lines in " + path + ":\n" + joined);
        }

        const size_t start_idx = *found;
        size_t old_start = 0, new_start = 0;
        for (const auto& [old_ctx, new_ctx] : chunk.context_line_indices) {
            if (old_ctx >= pattern.size() || new_ctx >= new_slice.size()) break;
            if (old_start != old_ctx || new_start != new_ctx) {
                replacements.push_back(
                    {start_idx + old_start, old_ctx - old_start,
                     std::vector<std::string>(new_slice.begin() + static_cast<std::ptrdiff_t>(new_start),
                                              new_slice.begin() + static_cast<std::ptrdiff_t>(new_ctx))});
            }
            old_start = old_ctx + 1;
            new_start = new_ctx + 1;
        }
        if (old_start != pattern.size() || new_start != new_slice.size()) {
            replacements.push_back(
                {start_idx + old_start, pattern.size() - old_start,
                 std::vector<std::string>(new_slice.begin() + static_cast<std::ptrdiff_t>(new_start),
                                          new_slice.end())});
        }
        line_index = start_idx + pattern.size();
    }

    std::stable_sort(replacements.begin(), replacements.end(),
                     [](const Replacement& a, const Replacement& b) { return a.start_idx < b.start_idx; });
    return replacements;
}

int count_text_lines(std::string_view text) {
    if (text.empty()) return 0;
    int n = static_cast<int>(std::count(text.begin(), text.end(), '\n'));
    return text.back() == '\n' ? n : n + 1;
}

std::string bound_preview(std::string text, const Settings& cfg, size_t limit = kMaxDiffPreviewBytes) {
    text = cfg.clean(std::move(text));
    constexpr std::string_view kSuffix = "\n[truncated]";
    if (text.size() <= limit) return text;
    if (limit <= kSuffix.size()) return text.substr(0, limit);
    size_t cut = limit - kSuffix.size();
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
    return text.substr(0, cut) + std::string(kSuffix);
}

std::string build_full_file_diff(const std::string& path, bool is_add, std::string_view text,
                                 const Settings& cfg) {
    const int n = count_text_lines(text);
    std::string out = is_add
                          ? ("--- /dev/null\n+++ b/" + path + "\n@@ -0,0 +1," + std::to_string(n) + " @@\n")
                          : ("--- a/" + path + "\n+++ /dev/null\n@@ -1," + std::to_string(n) + " +0,0 @@\n");
    const char sign = is_add ? '+' : '-';
    for (auto line : split_rust_lines(text)) {
        if (out.size() >= kMaxDiffPreviewBytes) break;
        out.push_back(sign);
        out.append(line);
        out.push_back('\n');
    }
    return bound_preview(std::move(out), cfg);
}

std::string build_replacements_diff(const std::string& src_path, const std::string& dst_path,
                                    const std::vector<std::string>& original_lines,
                                    const std::vector<Replacement>& replacements,
                                    const Settings& cfg) {
    std::string out = "--- a/" + src_path + "\n+++ b/" + dst_path + "\n";
    int delta_lines = 0;
    for (const auto& rep : replacements) {
        if (out.size() >= kMaxDiffPreviewBytes) break;
        const size_t ctx_before = rep.start_idx > 0 ? 1 : 0;
        const size_t hunk_old_start = rep.start_idx - ctx_before;
        const size_t after_idx = std::min(original_lines.size(), rep.start_idx + rep.old_len);
        const size_t ctx_after = after_idx < original_lines.size() ? 1 : 0;
        const long long new_start =
            static_cast<long long>(hunk_old_start) + 1 + static_cast<long long>(delta_lines);
        out += "@@ -" + std::to_string(hunk_old_start + 1) + "," +
               std::to_string(ctx_before + rep.old_len + ctx_after) + " +" +
               std::to_string(std::max<long long>(1, new_start)) + "," +
               std::to_string(ctx_before + rep.new_lines.size() + ctx_after) + " @@\n";
        if (ctx_before) out += " " + original_lines[hunk_old_start] + "\n";
        for (size_t k = 0; k < rep.old_len && rep.start_idx + k < original_lines.size(); ++k)
            out += "-" + original_lines[rep.start_idx + k] + "\n";
        for (const auto& line : rep.new_lines) out += "+" + line + "\n";
        if (ctx_after) out += " " + original_lines[after_idx] + "\n";
        delta_lines += static_cast<int>(rep.new_lines.size()) - static_cast<int>(rep.old_len);
    }
    return bound_preview(std::move(out), cfg);
}

std::string format_patch_summary(const std::vector<PatchFileResult>& files) {
    std::string out = "Success. Updated the following files:\n";
    for (const auto& r : files) {
        if (r.op == 'R')
            out += "R " + r.moved_from + " -> " + r.path;
        else {
            out.push_back(r.op);
            out.push_back(' ');
            out += r.path;
        }
        out += " (+" + std::to_string(r.added) + "/-" + std::to_string(r.removed) + ")\n";
    }
    return out;
}

std::pair<int, int> estimate_update_chunk_counts(const std::vector<UpdateFileChunk>& chunks) {
    int added = 0, removed = 0;
    for (const auto& chunk : chunks) {
        const int ctx = static_cast<int>(chunk.context_line_indices.size());
        removed += std::max(0, static_cast<int>(chunk.old_lines.size()) - ctx);
        added += std::max(0, static_cast<int>(chunk.new_lines.size()) - ctx);
    }
    return {added, removed};
}

std::string build_hunk_preview_text(const PatchHunk& hunk, const std::string& rel_src,
                                    const std::string& rel_dst, const Settings& cfg) {
    if (hunk.kind == PatchHunk::Kind::AddFile)
        return build_full_file_diff(rel_src, true, hunk.contents, cfg);
    if (hunk.kind == PatchHunk::Kind::DeleteFile)
        return bound_preview("--- a/" + rel_src + "\n+++ /dev/null\n", cfg);
    std::string out = "--- a/" + rel_src + "\n+++ b/" + (rel_dst.empty() ? rel_src : rel_dst) + "\n";
    for (const auto& chunk : hunk.chunks) {
        if (out.size() >= kMaxDiffPreviewBytes) break;
        out += chunk.change_context ? ("@@ " + *chunk.change_context + " @@\n") : "@@\n";
        std::set<size_t> old_ctx, new_ctx;
        for (const auto& [oi, ni] : chunk.context_line_indices) {
            old_ctx.insert(oi);
            new_ctx.insert(ni);
        }
        for (size_t i = 0; i < chunk.old_lines.size() && out.size() < kMaxDiffPreviewBytes; ++i)
            if (!old_ctx.contains(i)) out += "-" + chunk.old_lines[i] + "\n";
        for (size_t i = 0; i < chunk.new_lines.size() && out.size() < kMaxDiffPreviewBytes; ++i)
            if (!new_ctx.contains(i)) out += "+" + chunk.new_lines[i] + "\n";
    }
    return bound_preview(std::move(out), cfg);
}

struct ValidatedHunk {
    const PatchHunk* raw = nullptr;
    std::string src;
    std::string dst;
};

std::vector<ValidatedHunk> validate_patch_targets(
    const Harness& harness, const ParsedPatch& parsed, std::set<std::string>& seen_targets,
    const std::function<bool(std::string_view)>& path_allowed = {}) {
    if (parsed.hunks.empty()) throw Error("No files were modified.");
    std::vector<ValidatedHunk> validated;
    validated.reserve(parsed.hunks.size());
    for (const auto& hunk : parsed.hunks) {
        std::string src = harness.checked(hunk.path);
        std::string dst;
        if (hunk.kind == PatchHunk::Kind::UpdateFile && !hunk.move_path.empty()) {
            dst = harness.checked(hunk.move_path);
            if (dst == src) dst.clear();
        }
        if (seen_targets.contains(src)) throw Error("multiple operations target " + src);
        if (!dst.empty() && seen_targets.contains(dst))
            throw Error("multiple operations target " + dst);
        if (path_allowed && !path_allowed(src))
            throw Error("outside the executor's assigned files: " + src);
        if (!dst.empty() && path_allowed && !path_allowed(dst))
            throw Error("outside the executor's assigned files: " + dst);
        seen_targets.insert(src);
        if (!dst.empty()) seen_targets.insert(dst);
        validated.push_back({&hunk, std::move(src), std::move(dst)});
    }
    return validated;
}

} // namespace

std::optional<size_t> seek_sequence(const std::vector<std::string>& lines,
                                    const std::vector<std::string>& pattern, size_t start,
                                    bool eof) {
    if (pattern.empty()) return start;
    if (pattern.size() > lines.size()) return std::nullopt;
    const size_t max_start = lines.size() - pattern.size();
    const size_t search_start = eof ? std::max(max_start, start) : start;
    if (search_start > max_start) return std::nullopt;

    auto scan_with = [&](auto&& eq) -> std::optional<size_t> {
        for (size_t i = search_start; i <= max_start; ++i) {
            bool ok = true;
            for (size_t k = 0; k < pattern.size(); ++k) {
                if (!eq(lines[i + k], k)) {
                    ok = false;
                    break;
                }
            }
            if (ok) return i;
        }
        return std::nullopt;
    };

    if (auto m = scan_with([&](const std::string& l, size_t k) { return l == pattern[k]; }))
        return m;
    if (auto m = scan_with([&](const std::string& l, size_t k) {
            return trim_end_unicode(l) == trim_end_unicode(pattern[k]);
        }))
        return m;
    if (auto m = scan_with([&](const std::string& l, size_t k) {
            return trim_unicode(l) == trim_unicode(pattern[k]);
        }))
        return m;

    std::vector<std::string> norm_pat;
    norm_pat.reserve(pattern.size());
    for (const auto& p : pattern) norm_pat.push_back(normalise_unicode(p));
    return scan_with(
        [&](const std::string& l, size_t k) { return normalise_unicode(l) == norm_pat[k]; });
}

ParsedPatch parse_codex_patch(std::string_view patch_text) {
    auto all_lines = split_rust_lines(trim_unicode(patch_text));
    auto [slice_begin, slice_end] = check_boundaries_lenient(all_lines);

    ParsedPatch parsed;
    ParseMode mode = ParseMode::NotStarted;
    size_t update_hunk_line = 0;

    auto ensure_update_not_empty = [&](std::string_view marker, size_t line_num) {
        if (parsed.hunks.empty() || parsed.hunks.back().kind != PatchHunk::Kind::UpdateFile) return;
        const auto& h = parsed.hunks.back();
        if (h.chunks.empty() && mode == ParseMode::UpdateFile)
            throw_hunk_error(update_hunk_line, "Update file hunk for path '" + h.path + "' is empty");
        if (!h.chunks.empty() && h.chunks.back().old_lines.empty() &&
            h.chunks.back().new_lines.empty()) {
            if (marker == kEndPatchMarker)
                throw_hunk_error(line_num, "Update hunk does not contain any lines");
            throw_unexpected_update_line(line_num, marker);
        }
    };

    auto push_hunk = [&](PatchHunk::Kind kind, std::string_view path, size_t line_num) {
        PatchHunk h;
        h.kind = kind;
        h.path = std::string(path);
        h.line_number = line_num;
        parsed.hunks.push_back(std::move(h));
    };

    auto handle_headers = [&](std::string_view candidate, size_t line_num) -> bool {
        if (mode == ParseMode::StartedPatch && candidate.starts_with(kEnvironmentIdMarker)) {
            if (parsed.environment_id)
                throw Error("Invalid patch: apply_patch environment_id cannot be specified more than once");
            auto env_id = trim_unicode(candidate.substr(kEnvironmentIdMarker.size()));
            if (env_id.empty()) throw Error("Invalid patch: apply_patch environment_id cannot be empty");
            parsed.environment_id = std::string(env_id);
            return true;
        }
        if (candidate == kEndPatchMarker) {
            ensure_update_not_empty(candidate, line_num);
            mode = ParseMode::EndedPatch;
            return true;
        }
        if (candidate.starts_with(kAddFileMarker)) {
            ensure_update_not_empty(candidate, line_num);
            push_hunk(PatchHunk::Kind::AddFile, candidate.substr(kAddFileMarker.size()), line_num);
            mode = ParseMode::AddFile;
            return true;
        }
        if (candidate.starts_with(kDeleteFileMarker)) {
            ensure_update_not_empty(candidate, line_num);
            push_hunk(PatchHunk::Kind::DeleteFile, candidate.substr(kDeleteFileMarker.size()), line_num);
            mode = ParseMode::DeleteFile;
            return true;
        }
        if (candidate.starts_with(kUpdateFileMarker)) {
            ensure_update_not_empty(candidate, line_num);
            push_hunk(PatchHunk::Kind::UpdateFile, candidate.substr(kUpdateFileMarker.size()), line_num);
            mode = ParseMode::UpdateFile;
            update_hunk_line = line_num;
            return true;
        }
        return false;
    };

    const std::string valid_headers_suffix =
        "' is not a valid hunk header. Valid hunk headers: '*** Add File: {path}', '*** Delete "
        "File: {path}', '*** Update File: {path}'";

    for (size_t idx = slice_begin; idx < slice_end; ++idx) {
        const size_t line_num = (idx - slice_begin) + 1;
        const std::string_view line = all_lines[idx];
        const std::string_view trimmed = trim_unicode(line);

        if (idx + 1 == slice_end && trimmed == kEndPatchMarker && mode != ParseMode::NotStarted &&
            mode != ParseMode::EndedPatch) {
            ensure_update_not_empty(trimmed, line_num);
            mode = ParseMode::EndedPatch;
            continue;
        }

        switch (mode) {
        case ParseMode::NotStarted:
            if (trimmed == kBeginPatchMarker)
                mode = ParseMode::StartedPatch;
            else
                throw Error("Invalid patch: The first line of the patch must be '*** Begin Patch'");
            break;

        case ParseMode::StartedPatch:
            if (!handle_headers(trimmed, line_num))
                throw_hunk_error(line_num, "'" + std::string(trimmed) + valid_headers_suffix);
            break;

        case ParseMode::AddFile:
            if (handle_headers(trimmed, line_num)) break;
            if (!line.empty() && line.front() == '+') {
                parsed.hunks.back().contents.append(line.substr(1));
                parsed.hunks.back().contents.push_back('\n');
                break;
            }
            throw_hunk_error(line_num, "'" + std::string(trimmed) + valid_headers_suffix);

        case ParseMode::DeleteFile:
            if (!handle_headers(trimmed, line_num))
                throw_hunk_error(line_num, "'" + std::string(trimmed) + valid_headers_suffix);
            break;

        case ParseMode::UpdateFile: {
            const std::string_view update_line = trim_end_unicode(line);
            if (handle_headers(update_line, line_num)) break;
            auto& hunk = parsed.hunks.back();
            auto& chunks = hunk.chunks;
            auto cur_chunk = [&]() -> UpdateFileChunk& {
                if (chunks.empty()) chunks.emplace_back();
                return chunks.back();
            };

            if (!chunks.empty() && chunks.back().is_end_of_file) {
                if (update_line.empty()) break;
                if (update_line != kEmptyChangeContextMarker &&
                    !update_line.starts_with(kChangeContextMarker)) {
                    throw_hunk_error(line_num,
                                     "Expected update hunk to start with a @@ context marker, got: '" +
                                         std::string(line) + "'");
                }
            }
            if (chunks.empty() && hunk.move_path.empty() && update_line.starts_with(kMoveToMarker)) {
                hunk.move_path = std::string(update_line.substr(kMoveToMarker.size()));
                break;
            }
            if ((update_line == kEmptyChangeContextMarker ||
                 update_line.starts_with(kChangeContextMarker)) &&
                !chunks.empty() && chunks.back().old_lines.empty() &&
                chunks.back().new_lines.empty()) {
                throw_unexpected_update_line(line_num, line);
            }
            if (update_line == kEmptyChangeContextMarker) {
                chunks.emplace_back();
                break;
            }
            if (update_line.starts_with(kChangeContextMarker)) {
                UpdateFileChunk chunk;
                chunk.change_context = std::string(update_line.substr(kChangeContextMarker.size()));
                chunks.push_back(std::move(chunk));
                break;
            }
            if (update_line == kEofMarker) {
                if (chunks.empty() ||
                    (chunks.back().old_lines.empty() && chunks.back().new_lines.empty()))
                    throw_hunk_error(line_num, "Update hunk does not contain any lines");
                chunks.back().is_end_of_file = true;
                break;
            }
            if (line.empty()) {
                push_context_line(cur_chunk(), {});
                break;
            }
            if (line.front() == ' ') {
                push_context_line(cur_chunk(), std::string(line.substr(1)));
                break;
            }
            if (line.front() == '+') {
                cur_chunk().new_lines.emplace_back(line.substr(1));
                break;
            }
            if (line.front() == '-') {
                cur_chunk().old_lines.emplace_back(line.substr(1));
                break;
            }
            if (!chunks.empty() && (!chunks.back().old_lines.empty() || !chunks.back().new_lines.empty()))
                throw_hunk_error(line_num,
                                 "Expected update hunk to start with a @@ context marker, got: '" +
                                     std::string(line) + "'");
            throw_unexpected_update_line(line_num, line);
        }

        case ParseMode::EndedPatch:
            if (!trimmed.empty())
                throw Error("Invalid patch: The last line of the patch must be '*** End Patch'");
            break;
        }
    }

    if (mode != ParseMode::EndedPatch)
        throw Error("Invalid patch: The last line of the patch must be '*** End Patch'");
    return parsed;
}

PatchPreview Harness::preview_patch(std::string_view patch_text) const {
    auto parsed = parse_codex_patch(patch_text);
    std::set<std::string> seen_targets;
    auto validated = validate_patch_targets(*this, parsed, seen_targets);

    PatchPreview preview;
    std::string combined_diff;
    for (const auto& vh : validated) {
        const auto& hunk = *vh.raw;
        preview.target_paths.push_back(vh.src);
        if (!vh.dst.empty()) preview.target_paths.push_back(vh.dst);

        PatchFileResult item;
        if (hunk.kind == PatchHunk::Kind::AddFile) {
            item.op = 'A';
            item.path = vh.src;
            item.added = count_text_lines(hunk.contents);
        } else if (hunk.kind == PatchHunk::Kind::DeleteFile) {
            item.op = 'D';
            item.path = vh.src;
            preview.has_delete = true;
        } else {
            std::tie(item.added, item.removed) = estimate_update_chunk_counts(hunk.chunks);
            if (!vh.dst.empty()) {
                item.op = 'R';
                item.moved_from = vh.src;
                item.path = vh.dst;
                preview.has_move = true;
            } else {
                item.op = 'M';
                item.path = vh.src;
            }
        }
        item.diff_preview = build_hunk_preview_text(hunk, vh.src, vh.dst, cfg_);
        if (combined_diff.size() < kMaxDiffPreviewBytes) {
            if (!combined_diff.empty()) combined_diff.push_back('\n');
            combined_diff += item.diff_preview;
        }
        preview.files.push_back(std::move(item));
    }

    preview.diff_summary = bound_preview(std::move(combined_diff), cfg_);
    return preview;
}

PatchOutcome Harness::apply_patch(std::string_view patch_text,
                                  const std::function<bool(std::string_view)>& path_allowed) {
    auto parsed = parse_codex_patch(patch_text);
    std::set<std::string> seen_targets;
    auto validated = validate_patch_targets(*this, parsed, seen_targets, path_allowed);

    struct PlannedOp {
        PatchHunk::Kind kind = PatchHunk::Kind::UpdateFile;
        std::string src, dst;
        Version src_before, dst_before, after;
        PatchFileResult file_result;
    };

    PatchOutcome outcome;
    std::vector<Json> committed_rows;
    std::exception_ptr failure;

    {
        // Acquire sorted unique per-file leases first (matches Harness::edit lock order).
        std::vector<Fd> file_locks;
        file_locks.reserve(seen_targets.size());
        for (const auto& path : seen_targets)
            file_locks.push_back(
                lock_file(cfg_.paths.run / "leases" / (sha256(path) + ".lock"), LOCK_EX, pump));

        // Phase 1: CAS read-before-edit checks + compute ALL new contents BEFORE mutating disk.
        auto check_cas = [&](const std::string& path, const Version& before) {
            std::optional<Version> seen_before;
            {
                std::lock_guard<std::mutex> lock(seen_mu_);
                if (auto it = seen_.find(path); it != seen_.end()) seen_before = it->second;
            }
            if (seen_before && !seen_before->same(before))
                throw Error(conflict(path, *seen_before, before));
            if (before.present() && !seen_before)
                throw Error("read_file required before editing " + path);
        };

        std::vector<PlannedOp> plan;
        plan.reserve(validated.size());
        for (const auto& vh : validated) {
            const auto& hunk = *vh.raw;
            PlannedOp op{hunk.kind, vh.src, vh.dst, {}, {}, {}, {}};

            if (hunk.kind == PatchHunk::Kind::AddFile) {
                op.src_before = snapshot(op.src, true);
                check_cas(op.src, op.src_before);
                if (hunk.contents.size() > kMaxFileBytes ||
                    hunk.contents.find('\0') != std::string::npos)
                    throw Error("expected text up to 1 MiB");
                op.after.text = hunk.contents;
                op.after.hash = sha256(op.after.text);
                op.after.size = op.after.text.size();
                op.after.mode = op.src_before.present() ? op.src_before.mode : 0644;
                op.file_result = {'A', op.src, {}, count_text_lines(op.after.text),
                                  op.src_before.present() ? count_text_lines(op.src_before.text) : 0,
                                  build_full_file_diff(op.src, true, op.after.text, cfg_)};
            } else if (hunk.kind == PatchHunk::Kind::DeleteFile) {
                op.src_before = snapshot(op.src, true);
                if (!op.src_before.present())
                    throw Error("Failed to delete file " + op.src + ": file not found");
                check_cas(op.src, op.src_before);
                op.file_result = {'D', op.src, {}, 0, count_text_lines(op.src_before.text),
                                  build_full_file_diff(op.src, false, op.src_before.text, cfg_)};
            } else {
                op.src_before = snapshot(op.src, true);
                if (!op.src_before.present())
                    throw Error("Failed to read file to update " + op.src + ": file not found");
                check_cas(op.src, op.src_before);
                if (!op.dst.empty()) {
                    op.dst_before = snapshot(op.dst, true);
                    check_cas(op.dst, op.dst_before);
                }

                auto source_file = SourceFile::parse(op.src_before.text);
                auto original_lines = source_file.line_texts();
                auto replacements = compute_replacements(original_lines, op.src, hunk.chunks);
                source_file.apply_replacements(replacements);
                std::string new_contents = source_file.into_contents();
                if (new_contents.size() > kMaxFileBytes ||
                    new_contents.find('\0') != std::string::npos)
                    throw Error("expected text up to 1 MiB");

                int added = 0, removed = 0;
                for (const auto& rep : replacements) {
                    removed += static_cast<int>(rep.old_len);
                    added += static_cast<int>(rep.new_lines.size());
                }
                op.after.text = std::move(new_contents);
                op.after.hash = sha256(op.after.text);
                op.after.size = op.after.text.size();
                op.after.mode = (!op.dst.empty() && op.dst_before.present()) ? op.dst_before.mode
                                                                             : op.src_before.mode;
                op.file_result = {
                    op.dst.empty() ? 'M' : 'R', op.dst.empty() ? op.src : op.dst,
                    op.dst.empty() ? std::string{} : op.src, added, removed,
                    build_replacements_diff(op.src, op.dst.empty() ? op.src : op.dst,
                                            original_lines, replacements, cfg_)};
            }
            plan.push_back(std::move(op));
        }

        // Phase 2: Commit every planned mutation via WAL/journal/rollback replace().
        auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
        file_harness_detail::recover_pending(cfg_.paths);
        auto commit_one = [&](const std::string& p, const Version& before, const Version& after) {
            Json row;
            auto res = replace(p, before, after, "apply_patch", &row);
            if (!row.is_null()) committed_rows.push_back(std::move(row));
            if (res.status != "ok") throw Error(res.content);
        };

        for (auto& op : plan) {
            try {
                if (op.kind == PatchHunk::Kind::AddFile) {
                    commit_one(op.src, op.src_before, op.after);
                } else if (op.kind == PatchHunk::Kind::DeleteFile) {
                    commit_one(op.src, op.src_before, {});
                } else if (op.dst.empty()) {
                    commit_one(op.src, op.src_before, op.after);
                } else {
                    // Rename: write destination first, then delete source; rollback restores BOTH.
                    commit_one(op.dst, op.dst_before, op.after);
                    commit_one(op.src, op.src_before, {});
                }
                outcome.files.push_back(std::move(op.file_result));
            } catch (...) {
                failure = std::current_exception();
                break;
            }
        }
    }

    // Publish all committed journal rows AFTER releasing locks.
    if (mutation) {
        for (const auto& row : committed_rows) {
            if (failure) {
                try {
                    mutation(row);
                } catch (...) {
                }
            } else {
                mutation(row);
            }
        }
    }
    if (failure) std::rethrow_exception(failure);

    outcome.changes = std::move(committed_rows);
    outcome.summary = format_patch_summary(outcome.files);
    return outcome;
}

} // namespace kilncode
