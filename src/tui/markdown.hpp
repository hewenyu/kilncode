#pragma once

#include "core/common.hpp"
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace kilncode {

struct MarkdownLine {
    std::string text;
    bool styled = false; // true iff text contains ANSI SGR escapes (always false when !use_color)
};

// Display-cell width and wrapping utilities that ignore CSI SGR escape sequences
// and carry active SGR styling across soft-wrapped rows.
int ansi_cells(std::string_view s);
std::string strip_ansi(std::string_view s);
std::string ansi_clip(std::string_view s, int cols);
std::vector<std::string> ansi_wrap(std::string_view s, int cols);

// Stateful line-oriented incremental Markdown -> ANSI renderer for interactive
// assistant output. Respects use_color (NO_COLOR => zero ANSI SGR escapes) and
// holds back pipe tables until complete or flush() so columns align cleanly.
class MarkdownRenderer {
    bool use_color_ = false;
    bool light_ = false;
    bool started_ = false;
    bool in_fence_ = false;
    char fence_char_ = 0;
    size_t fence_len_ = 0;
    std::string fence_lang_;
    std::vector<std::string> table_buf_;
    std::string pending_;

    std::string sgr(const char* dark_seq, const char* light_seq) const;
    std::string reset_sgr() const;
    std::string render_inline(std::string_view text, bool is_preview,
                              const std::string& base_sgr = {}) const;
    void emit_table(const std::vector<std::string>& rows, std::vector<MarkdownLine>& out,
                    bool& started_flag) const;
    void process_line(std::string_view raw, std::vector<MarkdownLine>& out);
    void flush_table(std::vector<MarkdownLine>& out);

  public:
    MarkdownRenderer(bool use_color, bool light_bg);

    void reset();
    std::vector<MarkdownLine> feed(std::string_view chunk);
    std::vector<MarkdownLine> flush();
    std::vector<MarkdownLine> preview_lines(int cols) const;
    bool has_pending() const { return !pending_.empty() || !table_buf_.empty(); }
};

// Formats a concise inline colored unified diff preview (up to max_lines +/- lines)
// from edit_file / apply_patch tool result details["diff_preview"] or details["files"].
std::vector<MarkdownLine> format_diff_preview(const Json& result, int cols, bool use_color,
                                              bool light, size_t max_lines = 10);

// Extracts plain diff text (for Ctrl+O full detail view) from tool result details.
std::string extract_plain_diff_detail(const Json& result);

} // namespace kilncode
