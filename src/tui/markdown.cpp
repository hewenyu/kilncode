#include "tui/markdown.hpp"
#include "tui/screen.hpp"
#include <algorithm>
#include <cctype>

namespace kilncode {
namespace {

constexpr size_t kPendingLimit = 512 * 1024 - 64;
constexpr size_t kInlineParseLimit = 8192;

size_t csi_length(std::string_view s, size_t pos) {
    if (pos + 1 >= s.size() || s[pos] != '\033' || s[pos + 1] != '[') return 0;
    size_t i = pos + 2;
    while (i < s.size() && (s[i] < '@' || s[i] > '~')) ++i;
    return i < s.size() ? (i - pos + 1) : (s.size() - pos);
}

size_t next_utf8(std::string_view s, size_t pos) {
    if (pos >= s.size()) return s.size();
    size_t next = pos + 1;
    while (next < s.size() && (static_cast<unsigned char>(s[next]) & 0xc0) == 0x80) ++next;
    return next;
}

int glyph_width(std::string_view g) {
    if (g.size() == 1) {
        unsigned char c = static_cast<unsigned char>(g[0]);
        if (c >= 0x20 && c < 0x7f) return 1;
        return 0;
    }
    return cells(g);
}

std::string sanitize_line(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\033' && i + 1 < raw.size() && raw[i + 1] == '[') {
            i += csi_length(raw, i) - 1;
        } else if (raw[i] == '\t') {
            out += "    ";
        } else if (raw[i] != '\r') {
            out += raw[i];
        }
    }
    return printable(out);
}

std::string_view trim_sv(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

bool is_space_byte(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool parse_fence_open(std::string_view raw, char& ch, size_t& len, std::string& lang) {
    size_t indent = 0;
    while (indent < raw.size() && indent < 4 && raw[indent] == ' ') ++indent;
    if (indent >= 4 || indent >= raw.size()) return false;
    char c = raw[indent];
    if (c != '`' && c != '~') return false;
    size_t n = 0;
    while (indent + n < raw.size() && raw[indent + n] == c) ++n;
    if (n < 3) return false;
    auto info = trim_sv(raw.substr(indent + n));
    if (c == '`' && info.find('`') != std::string_view::npos) return false;
    ch = c;
    len = n;
    auto sp = info.find_first_of(" \t");
    lang = std::string(sp == std::string_view::npos ? info : info.substr(0, sp));
    return true;
}

bool is_fence_close(std::string_view raw, char ch, size_t min_len) {
    size_t indent = 0;
    while (indent < raw.size() && indent < 4 && raw[indent] == ' ') ++indent;
    if (indent >= 4 || indent >= raw.size() || raw[indent] != ch) return false;
    size_t n = 0;
    while (indent + n < raw.size() && raw[indent + n] == ch) ++n;
    if (n < min_len) return false;
    return trim_sv(raw.substr(indent + n)).empty();
}

bool is_horizontal_rule(std::string_view raw) {
    size_t indent = 0;
    while (indent < raw.size() && indent < 4 && raw[indent] == ' ') ++indent;
    if (indent >= 4 || indent >= raw.size()) return false;
    char marker = raw[indent];
    if (marker != '-' && marker != '*' && marker != '_') return false;
    size_t count = 0;
    for (size_t i = indent; i < raw.size(); ++i) {
        if (raw[i] == marker) ++count;
        else if (raw[i] != ' ' && raw[i] != '\t') return false;
    }
    return count >= 3;
}

std::vector<std::string> split_table_cells(std::string_view raw) {
    auto t = trim_sv(raw);
    if (!t.empty() && t.front() == '|') t.remove_prefix(1);
    if (!t.empty() && t.back() == '|' && (t.size() < 2 || t[t.size() - 2] != '\\'))
        t.remove_suffix(1);
    std::vector<std::string> cols;
    std::string cur;
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] == '\\' && i + 1 < t.size() && t[i + 1] == '|') {
            cur.push_back('|');
            ++i;
        } else if (t[i] == '|') {
            cols.push_back(std::string(trim_sv(cur)));
            cur.clear();
        } else {
            cur.push_back(t[i]);
        }
    }
    cols.push_back(std::string(trim_sv(cur)));
    return cols;
}

bool looks_like_table_row(std::string_view raw) {
    auto t = trim_sv(raw);
    if (t.size() < 3) return false;
    auto first = t.find('|');
    if (first == std::string_view::npos) return false;
    if (t.front() == '|') return t.find('|', 1) != std::string_view::npos;
    return first > 0 && first + 1 < t.size();
}

enum class ColAlign { Left, Center, Right };

bool parse_table_delimiter(std::string_view raw, std::vector<ColAlign>& aligns) {
    if (!looks_like_table_row(raw)) return false;
    auto parts = split_table_cells(raw);
    if (parts.empty()) return false;
    aligns.clear();
    aligns.reserve(parts.size());
    for (const auto& cell : parts) {
        auto s = trim_sv(cell);
        if (s.empty()) return false;
        const bool left_colon = s.front() == ':';
        const bool right_colon = s.size() > 1 && s.back() == ':';
        size_t start = left_colon ? 1 : 0;
        size_t end = right_colon ? s.size() - 1 : s.size();
        if (start >= end) return false;
        for (size_t i = start; i < end; ++i)
            if (s[i] != '-') return false;
        if (left_colon && right_colon) aligns.push_back(ColAlign::Center);
        else if (right_colon) aligns.push_back(ColAlign::Right);
        else aligns.push_back(ColAlign::Left);
    }
    return true;
}

std::string repeat_str(std::string_view unit, int count) {
    std::string out;
    if (count <= 0) return out;
    out.reserve(unit.size() * size_t(count));
    for (int i = 0; i < count; ++i) out += unit;
    return out;
}

} // namespace

int ansi_cells(std::string_view s) {
    int total = 0;
    size_t i = 0;
    while (i < s.size()) {
        if (auto skip = csi_length(s, i)) {
            i += skip;
            continue;
        }
        size_t start = i;
        while (i < s.size() && !(s[i] == '\033' && i + 1 < s.size() && s[i + 1] == '[')) ++i;
        total += cells(s.substr(start, i - start));
    }
    return total;
}

std::string strip_ansi(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (auto skip = csi_length(s, i)) {
            i += skip;
            continue;
        }
        out.push_back(s[i++]);
    }
    return out;
}

std::string ansi_clip(std::string_view s, int cols) {
    if (cols <= 0) return {};
    if (ansi_cells(s) <= cols) return std::string(s);
    const int budget = std::max(0, cols - 1);
    std::string out;
    out.reserve(s.size() + 8);
    int used = 0;
    bool has_sgr = false;
    for (size_t i = 0; i < s.size();) {
        if (auto skip = csi_length(s, i)) {
            auto seq = s.substr(i, skip);
            out.append(seq);
            if (seq == "\033[0m" || seq == "\033[m") has_sgr = false;
            else if (seq.back() == 'm') has_sgr = true;
            i += skip;
            continue;
        }
        size_t nxt = next_utf8(s, i);
        auto g = s.substr(i, nxt - i);
        int w = glyph_width(g);
        if (used + w > budget) break;
        out.append(g);
        used += w;
        i = nxt;
    }
    out += "…";
    if (has_sgr) out += "\033[0m";
    return out;
}

std::vector<std::string> ansi_wrap(std::string_view s, int cols) {
    if (cols <= 0) return {};
    std::vector<std::string> out;
    std::string cur;
    std::string active_sgr;
    int col = 0;
    for (size_t i = 0; i < s.size();) {
        if (auto skip = csi_length(s, i)) {
            auto seq = s.substr(i, skip);
            cur.append(seq);
            if (seq == "\033[0m" || seq == "\033[m") {
                active_sgr.clear();
            } else if (seq.back() == 'm') {
                if (active_sgr.size() + seq.size() <= 96) active_sgr.append(seq);
                else active_sgr = std::string(seq);
            }
            i += skip;
            continue;
        }
        size_t nxt = next_utf8(s, i);
        auto g = s.substr(i, nxt - i);
        int w = glyph_width(g);
        if (col > 0 && col + w > cols) {
            if (!active_sgr.empty()) cur += "\033[0m";
            out.push_back(std::move(cur));
            cur = active_sgr;
            col = 0;
        }
        cur.append(g);
        col += w;
        i = nxt;
    }
    if (!active_sgr.empty()) cur += "\033[0m";
    out.push_back(std::move(cur));
    return out;
}

MarkdownRenderer::MarkdownRenderer(bool use_color, bool light_bg)
    : use_color_(use_color), light_(light_bg) {}

void MarkdownRenderer::reset() {
    started_ = false;
    in_fence_ = false;
    fence_char_ = 0;
    fence_len_ = 0;
    fence_lang_.clear();
    table_buf_.clear();
    pending_.clear();
}

std::string MarkdownRenderer::sgr(const char* dark_seq, const char* light_seq) const {
    if (!use_color_) return {};
    return light_ ? light_seq : dark_seq;
}

std::string MarkdownRenderer::reset_sgr() const {
    return use_color_ ? "\033[0m" : "";
}

std::string MarkdownRenderer::render_inline(std::string_view text, bool is_preview,
                                            const std::string& base_sgr) const {
    if (text.empty()) return {};
    if (text.size() > kInlineParseLimit) return std::string(text);

    const std::string rst = reset_sgr();
    const std::string restore = rst + base_sgr;
    const std::string code_sgr = sgr("\033[38;5;222;48;5;236m", "\033[38;5;124;48;5;254m");
    const std::string bold_sgr = use_color_ ? "\033[1m" : "";
    const std::string italic_sgr = use_color_ ? "\033[3m" : "";
    const std::string link_sgr = sgr("\033[4;38;5;81m", "\033[4;38;5;25m");
    const std::string dim_sgr = sgr("\033[38;5;245m", "\033[38;5;242m");

    std::string out;
    out.reserve(text.size() + 32);
    size_t no_bold_before = 0;
    size_t no_italic_before = 0;

    for (size_t i = 0; i < text.size();) {
        const char c = text[i];
        // Backslash escape for ASCII punctuation.
        if (c == '\\' && i + 1 < text.size() &&
            std::ispunct(static_cast<unsigned char>(text[i + 1]))) {
            out.push_back(text[i + 1]);
            i += 2;
            continue;
        }
        // Inline code span: `code` or ``code``.
        if (c == '`') {
            size_t ticks = 0;
            while (i + ticks < text.size() && text[i + ticks] == '`') ++ticks;
            size_t search = i + ticks;
            size_t close = std::string_view::npos;
            while (search < text.size()) {
                auto found = text.find('`', search);
                if (found == std::string_view::npos) break;
                size_t run = 0;
                while (found + run < text.size() && text[found + run] == '`') ++run;
                if (run == ticks) {
                    close = found;
                    break;
                }
                search = found + run;
            }
            if (close != std::string_view::npos) {
                auto inner = text.substr(i + ticks, close - (i + ticks));
                if (inner.size() >= 2 && inner.front() == ' ' && inner.back() == ' ' &&
                    inner.find_first_not_of(' ') != std::string_view::npos) {
                    inner.remove_prefix(1);
                    inner.remove_suffix(1);
                }
                if (use_color_) {
                    out += code_sgr;
                    out.append(inner);
                    out += restore;
                } else {
                    out.append(text.substr(i, close + ticks - i));
                }
                i = close + ticks;
                continue;
            }
            out.append(text.substr(i, ticks));
            i += ticks;
            continue;
        }
        // Markdown link: [label](url), with preview holdback for incomplete "(dest".
        if (c == '[') {
            auto rb = text.find(']', i + 1);
            if (rb != std::string_view::npos && rb > i + 1 && rb + 1 < text.size() &&
                text[rb + 1] == '(') {
                size_t rp = rb + 2;
                int depth = 1;
                while (rp < text.size() && depth > 0) {
                    if (text[rp] == '\\' && rp + 1 < text.size()) {
                        rp += 2;
                        continue;
                    }
                    if (text[rp] == '(') ++depth;
                    else if (text[rp] == ')') --depth;
                    if (depth > 0) ++rp;
                }
                auto label = text.substr(i + 1, rb - (i + 1));
                if (depth == 0) {
                    auto url = text.substr(rb + 2, rp - (rb + 2));
                    if (use_color_) {
                        out += link_sgr;
                        out.append(label);
                        out += restore;
                        if (!url.empty()) {
                            out += " " + dim_sgr + "(";
                            out.append(url);
                            out += ")" + restore;
                        }
                    } else {
                        out.append(label);
                        if (!url.empty()) {
                            out += " (";
                            out.append(url);
                            out += ")";
                        }
                    }
                    i = rp + 1;
                    continue;
                }
                if (is_preview) {
                    // Codex ProsePreview: withhold incomplete link destination tail.
                    out += use_color_ ? (link_sgr + std::string(label) + restore)
                                      : std::string(label);
                    break;
                }
            }
        }
        // Bold: **text** (CommonMark-style non-space flanking).
        if (c == '*' && i + 1 < text.size() && text[i + 1] == '*' && i >= no_bold_before &&
            i + 2 < text.size() && !is_space_byte(text[i + 2])) {
            size_t search = i + 2;
            size_t close = std::string_view::npos;
            while (search + 1 < text.size()) {
                auto found = text.find("**", search);
                if (found == std::string_view::npos) break;
                if (found > i + 2 && !is_space_byte(text[found - 1])) {
                    close = found;
                    break;
                }
                search = found + 1;
            }
            if (close != std::string_view::npos) {
                auto inner = text.substr(i + 2, close - (i + 2));
                if (use_color_) {
                    std::string nested = base_sgr + bold_sgr;
                    out += bold_sgr + render_inline(inner, is_preview, nested) + restore;
                } else {
                    out.append(text.substr(i, close + 2 - i));
                }
                i = close + 2;
                continue;
            }
            no_bold_before = text.size();
        }
        // Italic: *text* (non-space flanking; avoids mangling "2 * 3 * 4").
        if (c == '*' && !(i + 1 < text.size() && text[i + 1] == '*') && i >= no_italic_before &&
            i + 1 < text.size() && !is_space_byte(text[i + 1])) {
            size_t search = i + 1;
            size_t close = std::string_view::npos;
            while (search < text.size()) {
                auto found = text.find('*', search);
                if (found == std::string_view::npos) break;
                if (found > i + 1 && !is_space_byte(text[found - 1]) &&
                    !(found + 1 < text.size() && text[found + 1] == '*')) {
                    close = found;
                    break;
                }
                search = found + 1;
            }
            if (close != std::string_view::npos) {
                auto inner = text.substr(i + 1, close - (i + 1));
                if (use_color_) {
                    std::string nested = base_sgr + italic_sgr;
                    out += italic_sgr + render_inline(inner, is_preview, nested) + restore;
                } else {
                    out.append(text.substr(i, close + 1 - i));
                }
                i = close + 1;
                continue;
            }
            no_italic_before = text.size();
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

void MarkdownRenderer::emit_table(const std::vector<std::string>& rows,
                                  std::vector<MarkdownLine>& out, bool& started_flag) const {
    if (rows.size() < 2) return;
    std::vector<ColAlign> aligns;
    if (!parse_table_delimiter(rows[1], aligns)) return;

    std::vector<std::vector<std::string>> rendered_rows;
    size_t num_cols = aligns.size();
    rendered_rows.reserve(rows.size() - 1);
    for (size_t r = 0; r < rows.size(); ++r) {
        if (r == 1) continue;
        auto raw_cells = split_table_cells(rows[r]);
        num_cols = std::max(num_cols, raw_cells.size());
        std::vector<std::string> formatted;
        formatted.reserve(raw_cells.size());
        const std::string hdr_sgr = (r == 0 && use_color_) ? "\033[1m" : "";
        for (const auto& cell : raw_cells) {
            formatted.push_back(render_inline(cell, false, hdr_sgr));
        }
        rendered_rows.push_back(std::move(formatted));
    }
    if (aligns.size() < num_cols) aligns.resize(num_cols, ColAlign::Left);

    std::vector<int> widths(num_cols, 1);
    for (const auto& row : rendered_rows) {
        for (size_t c = 0; c < row.size(); ++c) {
            widths[c] = std::max(widths[c], ansi_cells(row[c]));
        }
    }

    const std::string border_sgr = sgr("\033[38;5;242m", "\033[38;5;246m");
    const std::string rst = reset_sgr();
    const std::string sep = use_color_ ? (" " + border_sgr + "│" + rst + " ") : " │ ";

    auto pad_cell = [](const std::string& cell, int w, ColAlign a) {
        int cw = ansi_cells(cell);
        int pad = std::max(0, w - cw);
        if (a == ColAlign::Right) return std::string(size_t(pad), ' ') + cell;
        if (a == ColAlign::Center) {
            int left = pad / 2;
            return std::string(size_t(left), ' ') + cell + std::string(size_t(pad - left), ' ');
        }
        return cell + std::string(size_t(pad), ' ');
    };

    for (size_t r = 0; r < rendered_rows.size(); ++r) {
        const bool is_header = (r == 0);
        std::string line_str = "  ";
        for (size_t c = 0; c < num_cols; ++c) {
            if (c > 0) line_str += sep;
            std::string val = c < rendered_rows[r].size() ? rendered_rows[r][c] : "";
            std::string padded = pad_cell(val, widths[c], aligns[c]);
            if (is_header && use_color_) line_str += "\033[1m" + padded + rst;
            else line_str += padded;
        }
        out.push_back({std::move(line_str), use_color_});
        started_flag = true;
        if (is_header) {
            std::string rule_line = "  " + border_sgr;
            for (size_t c = 0; c < num_cols; ++c) {
                if (c > 0) rule_line += "─┼─";
                rule_line += repeat_str("─", widths[c]);
            }
            rule_line += rst;
            out.push_back({std::move(rule_line), use_color_});
        }
    }
}

void MarkdownRenderer::flush_table(std::vector<MarkdownLine>& out) {
    if (table_buf_.empty()) return;
    std::vector<std::string> held;
    held.swap(table_buf_);
    if (held.size() >= 2) {
        emit_table(held, out, started_);
        return;
    }
    // Single buffered pipe line was not followed by a table delimiter; emit directly as prose.
    const std::string lead = !started_ ? "  • " : "  ";
    std::string rendered = render_inline(held.front(), false);
    const bool has_sgr = use_color_ && rendered.find("\033[") != std::string::npos;
    out.push_back({lead + std::move(rendered), has_sgr});
    started_ = true;
}

void MarkdownRenderer::process_line(std::string_view raw_in, std::vector<MarkdownLine>& out) {
    std::string cleaned = sanitize_line(raw_in);
    std::string_view line(cleaned);
    const std::string rst = reset_sgr();
    const std::string bullet_sgr = sgr("\033[38;5;80m", "\033[38;5;30m");
    const std::string dim_sgr = sgr("\033[38;5;245m", "\033[38;5;242m");

    // Inside an open fenced code block: preserve body verbatim until closing fence.
    if (in_fence_) {
        if (is_fence_close(line, fence_char_, fence_len_)) {
            in_fence_ = false;
            fence_char_ = 0;
            fence_len_ = 0;
            fence_lang_.clear();
            const std::string rule_sgr = sgr("\033[38;5;240m", "\033[38;5;248m");
            out.push_back({"  " + rule_sgr + repeat_str("─", 24) + rst, use_color_});
            return;
        }
        const std::string code_body = sgr("\033[38;5;252m", "\033[38;5;236m");
        out.push_back({"    " + code_body + cleaned + rst, use_color_});
        started_ = true;
        return;
    }

    // Table holdback state machine (PendingHeader -> Confirmed -> emit on end).
    if (!table_buf_.empty()) {
        if (table_buf_.size() == 1) {
            std::vector<ColAlign> aligns;
            if (parse_table_delimiter(line, aligns)) {
                table_buf_.push_back(std::move(cleaned));
                return;
            }
            flush_table(out);
        } else {
            if (looks_like_table_row(line)) {
                table_buf_.push_back(std::move(cleaned));
                return;
            }
            flush_table(out);
        }
    }

    // Blank line.
    if (trim_sv(line).empty()) {
        if (started_) out.push_back({"", false});
        return;
    }

    // Opening code fence (```lang or ~~~lang).
    {
        char fc = 0;
        size_t flen = 0;
        std::string lang;
        if (parse_fence_open(line, fc, flen, lang)) {
            in_fence_ = true;
            fence_char_ = fc;
            fence_len_ = flen;
            fence_lang_ = lang;
            const std::string hdr_sgr = sgr("\033[2;38;5;247m", "\033[2;38;5;240m");
            std::string bar = "  " + hdr_sgr + "── ";
            if (!lang.empty()) bar += lang + " ";
            bar += repeat_str("─", std::max(8, 20 - int(lang.size()))) + rst;
            out.push_back({std::move(bar), use_color_});
            started_ = true;
            return;
        }
    }

    // Candidate pipe table header -> hold until delimiter confirms or rejects.
    if (looks_like_table_row(line) && trim_sv(line).front() == '|') {
        table_buf_.push_back(std::move(cleaned));
        return;
    }

    // Horizontal rule (---, ***, ___).
    if (is_horizontal_rule(line)) {
        const std::string hr_sgr = sgr("\033[38;5;240m", "\033[38;5;248m");
        out.push_back({"  " + hr_sgr + repeat_str("─", 28) + rst, use_color_});
        started_ = true;
        return;
    }

    // ATX Headings (#, ##, ### ...).
    {
        size_t ind = 0;
        while (ind < line.size() && ind < 4 && line[ind] == ' ') ++ind;
        if (ind < 4 && ind < line.size() && line[ind] == '#') {
            size_t lvl = 0;
            while (ind + lvl < line.size() && line[ind + lvl] == '#' && lvl <= 6) ++lvl;
            if (lvl >= 1 && lvl <= 6 &&
                (ind + lvl == line.size() || line[ind + lvl] == ' ')) {
                auto body = trim_sv(line.substr(ind + lvl));
                while (!body.empty() && body.back() == '#') body.remove_suffix(1);
                body = trim_sv(body);
                const std::string h_sgr =
                    lvl == 1 ? sgr("\033[1;38;5;80m", "\033[1;38;5;30m")
                    : lvl == 2 ? sgr("\033[1;38;5;215m", "\033[1;38;5;166m")
                               : sgr("\033[1;38;5;117m", "\033[1;38;5;24m");
                const std::string lead = !started_ ? "  • " : "  ";
                out.push_back({lead + h_sgr + render_inline(body, false, h_sgr) + rst, use_color_});
                started_ = true;
                return;
            }
        }
    }

    // Blockquotes (> ...).
    {
        size_t ind = 0;
        while (ind < line.size() && ind < 4 && line[ind] == ' ') ++ind;
        if (ind < 4 && ind < line.size() && line[ind] == '>') {
            auto rest = line.substr(ind + 1);
            if (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
            const std::string bar_sgr = sgr("\033[38;5;242m", "\033[38;5;244m");
            out.push_back({"  " + bar_sgr + "│ " + rst + dim_sgr +
                               render_inline(rest, false, dim_sgr) + rst,
                           use_color_});
            started_ = true;
            return;
        }
    }

    // Bullet lists (- , * , + ).
    {
        size_t ind = 0;
        while (ind < line.size() && line[ind] == ' ') ++ind;
        if (ind + 1 < line.size() &&
            (line[ind] == '-' || line[ind] == '*' || line[ind] == '+') && line[ind + 1] == ' ') {
            auto rest = line.substr(ind + 2);
            std::string pad(ind, ' ');
            out.push_back({"  " + pad + bullet_sgr + "• " + rst + render_inline(rest, false),
                           use_color_});
            started_ = true;
            return;
        }
        // Ordered lists (1. , 2. ).
        size_t d = ind;
        while (d < line.size() && std::isdigit(static_cast<unsigned char>(line[d]))) ++d;
        if (d > ind && d - ind <= 4 && d + 1 < line.size() &&
            (line[d] == '.' || line[d] == ')') && line[d + 1] == ' ') {
            auto num = line.substr(ind, d - ind + 1);
            auto rest = line.substr(d + 2);
            std::string pad(ind, ' ');
            out.push_back({"  " + pad + bullet_sgr + std::string(num) + " " + rst +
                               render_inline(rest, false),
                           use_color_});
            started_ = true;
            return;
        }
    }

    // Regular paragraph prose line.
    const std::string lead = !started_ ? "  • " : "  ";
    std::string rendered = render_inline(line, false);
    const bool has_sgr = use_color_ && rendered.find("\033[") != std::string::npos;
    out.push_back({lead + std::move(rendered), has_sgr});
    started_ = true;
}

std::vector<MarkdownLine> MarkdownRenderer::feed(std::string_view chunk) {
    std::vector<MarkdownLine> out;
    if (chunk.empty()) return out;
    while (!chunk.empty()) {
        auto nl = chunk.find('\n');
        pending_.append(chunk.substr(0, nl));
        if (pending_.size() > kPendingLimit) {
            size_t drop = pending_.size() - kPendingLimit;
            while (drop < pending_.size() &&
                   (static_cast<unsigned char>(pending_[drop]) & 0xc0) == 0x80)
                ++drop;
            pending_.erase(0, drop);
        }
        if (nl == std::string_view::npos) break;
        std::string finished = std::move(pending_);
        pending_.clear();
        if (!finished.empty() && finished.back() == '\r') finished.pop_back();
        process_line(finished, out);
        chunk.remove_prefix(nl + 1);
    }
    return out;
}

std::vector<MarkdownLine> MarkdownRenderer::flush() {
    std::vector<MarkdownLine> out;
    if (!pending_.empty()) {
        std::string tail = std::move(pending_);
        pending_.clear();
        if (!tail.empty() && tail.back() == '\r') tail.pop_back();
        process_line(tail, out);
    }
    flush_table(out);
    in_fence_ = false;
    fence_char_ = 0;
    fence_len_ = 0;
    fence_lang_.clear();
    started_ = false;
    return out;
}

std::vector<MarkdownLine> MarkdownRenderer::preview_lines(int /*cols*/) const {
    std::vector<MarkdownLine> out;
    bool sim_started = started_;
    if (!table_buf_.empty()) {
        if (table_buf_.size() >= 2) {
            std::vector<std::string> preview_rows = table_buf_;
            if (!pending_.empty() && looks_like_table_row(pending_))
                preview_rows.push_back(sanitize_line(pending_));
            emit_table(preview_rows, out, sim_started);
            if (!pending_.empty() && looks_like_table_row(pending_)) return out;
        } else {
            const std::string lead = !sim_started ? "  • " : "  ";
            std::string rendered = render_inline(table_buf_.front(), true);
            const bool has_sgr = use_color_ && rendered.find("\033[") != std::string::npos;
            out.push_back({lead + std::move(rendered), has_sgr});
            sim_started = true;
        }
    }
    if (pending_.empty()) return out;

    const std::string cleaned = sanitize_line(pending_);
    const std::string rst = reset_sgr();
    if (in_fence_) {
        const std::string code_body = sgr("\033[38;5;252m", "\033[38;5;236m");
        out.push_back({"    " + code_body + cleaned + rst, use_color_});
        return out;
    }
    if (cleaned.size() > kInlineParseLimit) {
        const std::string lead = !sim_started ? "  • " : "  ";
        out.push_back({lead + cleaned, false});
        return out;
    }
    const std::string lead = !sim_started ? "  • " : "  ";
    // Disposable ProsePreview: skip markdown decoration on partial fence/pipe/quote prefixes.
    auto trimmed = trim_sv(cleaned);
    if (trimmed.starts_with("```") || trimmed.starts_with("~~~") || trimmed.starts_with('|') ||
        trimmed.starts_with('>')) {
        out.push_back({lead + cleaned, false});
        return out;
    }
    std::string rendered = render_inline(cleaned, true);
    const bool has_sgr = use_color_ && rendered.find("\033[") != std::string::npos;
    out.push_back({lead + std::move(rendered), has_sgr});
    return out;
}

std::vector<MarkdownLine> format_diff_preview(const Json& result, int cols, bool use_color,
                                              bool light, size_t max_lines) {
    std::vector<MarkdownLine> out;
    if (!result.is_object() || cols < 16) return out;

    const std::string rst = use_color ? "\033[0m" : "";
    const std::string add_sgr = use_color ? (light ? "\033[38;5;22;48;5;194m"
                                                   : "\033[38;5;157;48;5;22m")
                                          : "";
    const std::string del_sgr = use_color ? (light ? "\033[38;5;124;48;5;224m"
                                                   : "\033[38;5;217;48;5;52m")
                                          : "";
    const std::string dim_sgr = use_color ? (light ? "\033[38;5;242m" : "\033[38;5;245m") : "";
    const std::string file_sgr = use_color ? (light ? "\033[38;5;30m" : "\033[38;5;80m") : "";
    const int body_room = std::max(14, cols - 6);

    size_t shown = 0;
    size_t overflow = 0;
    auto push_diff_text = [&](std::string_view diff_text) {
        size_t pos = 0;
        bool seen_hunk = false;
        while (pos < diff_text.size()) {
            auto nl = diff_text.find('\n', pos);
            auto raw_line = diff_text.substr(
                pos, nl == std::string_view::npos ? diff_text.size() - pos : nl - pos);
            if (!raw_line.empty() && raw_line.back() == '\r') raw_line.remove_suffix(1);
            pos = (nl == std::string_view::npos) ? diff_text.size() : nl + 1;
            if (raw_line.empty()) continue;
            if (raw_line.starts_with("--- ") || raw_line.starts_with("+++ ")) continue;
            if (raw_line.starts_with("@@")) {
                if (seen_hunk && shown < max_lines) {
                    out.push_back({"      " + dim_sgr + "⋮ " + line(raw_line, body_room - 2) + rst,
                                   use_color});
                }
                seen_hunk = true;
                continue;
            }
            const bool is_add = raw_line.front() == '+';
            const bool is_del = raw_line.front() == '-';
            if (!is_add && !is_del) continue;
            if (shown >= max_lines) {
                ++overflow;
                continue;
            }
            ++shown;
            auto clipped = line(raw_line, body_room);
            out.push_back({"      " + (is_add ? add_sgr : del_sgr) + clipped + rst, use_color});
        }
    };

    bool used_files = false;
    if (result.contains("files") && result.at("files").is_array() && !result.at("files").empty()) {
        const auto& files = result.at("files");
        const bool multi = files.size() > 1;
        for (const auto& f : files) {
            if (!f.is_object()) continue;
            if (multi) {
                std::string op = f.value("op", "M");
                std::string p = f.value("path", "");
                std::string moved = f.value("moved_from", "");
                int added = f.value("added", 0);
                int removed = f.value("removed", 0);
                std::string hdr = (op == "R" && !moved.empty()) ? (moved + " -> " + p) : p;
                hdr = op + " " + hdr + " (+" + std::to_string(added) + " -" +
                      std::to_string(removed) + ")";
                out.push_back({"    " + dim_sgr + "└ " + rst + file_sgr +
                                   line(hdr, std::max(14, cols - 6)) + rst,
                               use_color});
            }
            if (f.contains("diff_preview") && f.at("diff_preview").is_string() &&
                !f.at("diff_preview").get_ref<const std::string&>().empty()) {
                push_diff_text(f.at("diff_preview").get_ref<const std::string&>());
                used_files = true;
            }
        }
    }
    if (!used_files && result.contains("diff_preview") && result.at("diff_preview").is_string() &&
        !result.at("diff_preview").get_ref<const std::string&>().empty()) {
        push_diff_text(result.at("diff_preview").get_ref<const std::string&>());
    }
    if (overflow > 0) {
        out.push_back({"      " + dim_sgr + "… +" + std::to_string(overflow) + " more lines" + rst,
                       use_color});
    }
    return out;
}

std::string extract_plain_diff_detail(const Json& result) {
    if (!result.is_object()) return {};
    if (result.contains("diff_preview") && result.at("diff_preview").is_string() &&
        !result.at("diff_preview").get_ref<const std::string&>().empty()) {
        return printable(clip(result.at("diff_preview").get_ref<const std::string&>(), 4096));
    }
    if (result.contains("files") && result.at("files").is_array()) {
        std::string combined;
        for (const auto& f : result.at("files")) {
            if (!f.is_object() || !f.contains("diff_preview") || !f.at("diff_preview").is_string())
                continue;
            const auto& dp = f.at("diff_preview").get_ref<const std::string&>();
            if (dp.empty()) continue;
            if (!combined.empty()) combined += "\n";
            combined += dp;
            if (combined.size() >= 4096) break;
        }
        if (!combined.empty()) return printable(clip(combined, 4096));
    }
    return {};
}

} // namespace kilncode
