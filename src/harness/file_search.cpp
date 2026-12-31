#include "harness/file_search.hpp"
#include "harness/harness.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <memory>
#include <regex>
#include <sys/stat.h>

namespace kilncode {
namespace {

constexpr size_t kSearchFileLimit = 1024 * 1024;
constexpr size_t kMaxLineClipBytes = 400;
constexpr int kMaxWalkDepth = 64;
constexpr size_t kMaxVisitedFiles = 100000;
constexpr size_t kMaxRegexPatternBytes = 1024;

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return out;
}

bool skip_search_dir(std::string_view name) {
    if (is_private_name(name)) return true;
    const auto lower = lower_ascii(name);
    return lower == "node_modules" || lower == "__pycache__" || lower == ".venv" ||
           lower == "venv" || lower == "build" || lower.starts_with("build-") ||
           lower.starts_with("build_") || lower.starts_with("build.") || lower == "target" ||
           lower == "vendor" || lower == "dist" || lower == "out" || lower == ".next" ||
           lower == ".gradle" || lower == ".cache";
}

bool skip_search_file(std::string_view name) {
    if (is_private_name(name)) return true;
    return lower_ascii(name) == ".ds_store";
}

std::vector<std::string> split_path_segments(std::string_view path) {
    std::vector<std::string> segs;
    size_t pos = 0;
    while (pos < path.size()) {
        auto slash = path.find('/', pos);
        if (slash == std::string_view::npos) {
            if (pos < path.size()) segs.emplace_back(path.substr(pos));
            break;
        }
        if (slash > pos) segs.emplace_back(path.substr(pos, slash - pos));
        pos = slash + 1;
    }
    return segs;
}

// Single-level brace expansion: "*.{cpp,hpp}" -> {"*.cpp", "*.hpp"}.
std::vector<std::string> expand_glob_braces(const std::string& raw) {
    const auto open = raw.find('{');
    if (open == std::string::npos) return {raw};
    const auto close = raw.find('}', open + 1);
    if (close == std::string::npos) return {raw};
    const std::string prefix = raw.substr(0, open);
    const std::string body = raw.substr(open + 1, close - open - 1);
    const std::string suffix = raw.substr(close + 1);
    if (body.find('{') != std::string::npos) return {raw};

    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= body.size()) {
        auto comma = body.find(',', pos);
        auto part = comma == std::string::npos ? body.substr(pos) : body.substr(pos, comma - pos);
        out.push_back(prefix + part + suffix);
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return out.empty() ? std::vector<std::string>{raw} : out;
}

bool match_segments_glob(const std::string& pattern, const std::string& path) {
    auto pat_segs = split_path_segments(pattern);
    auto path_segs = split_path_segments(path);
    const size_t m = pat_segs.size();
    const size_t n = path_segs.size();
    std::vector<std::vector<bool>> dp(m + 1, std::vector<bool>(n + 1, false));
    dp[0][0] = true;
    for (size_t i = 1; i <= m; ++i) {
        if (pat_segs[i - 1] == "**") {
            dp[i][0] = dp[i - 1][0];
            for (size_t j = 1; j <= n; ++j) dp[i][j] = dp[i - 1][j] || dp[i][j - 1];
        } else {
            for (size_t j = 1; j <= n; ++j) {
                if (dp[i - 1][j - 1] &&
                    fnmatch(pat_segs[i - 1].c_str(), path_segs[j - 1].c_str(), FNM_PATHNAME) == 0) {
                    dp[i][j] = true;
                }
            }
        }
    }
    return dp[m][n];
}

struct GlobMatcher {
    struct Pattern {
        std::string text;
        bool has_slash = false;
    };
    std::vector<Pattern> patterns;
    bool case_insensitive = false;

    GlobMatcher(const std::string& raw, bool icase) : case_insensitive(icase) {
        if (raw.empty()) return;
        for (auto expanded : expand_glob_braces(raw)) {
            auto norm = normalize_glob(std::move(expanded));
            if (norm.empty() || norm == ".") continue;
            if (case_insensitive) norm = lower_ascii(norm);
            const bool slash = norm.find('/') != std::string::npos;
            patterns.push_back({std::move(norm), slash});
        }
    }

    bool empty() const { return patterns.empty(); }

    bool matches(const std::string& rel_ws, const std::string& rel_sub,
                 const std::string& filename) const {
        if (patterns.empty()) return true;
        const std::string ws = case_insensitive ? lower_ascii(rel_ws) : rel_ws;
        const std::string sub = case_insensitive ? lower_ascii(rel_sub) : rel_sub;
        const std::string base = case_insensitive ? lower_ascii(filename) : filename;
        for (const auto& pat : patterns) {
            if (!pat.has_slash) {
                if (fnmatch(pat.text.c_str(), base.c_str(), FNM_PATHNAME) == 0 ||
                    fnmatch(pat.text.c_str(), ws.c_str(), FNM_PATHNAME) == 0) {
                    return true;
                }
            } else {
                if (match_segments_glob(pat.text, ws)) return true;
                if (sub != ws && !sub.empty() && match_segments_glob(pat.text, sub)) return true;
            }
        }
        return false;
    }
};

std::string clip_single_line(std::string_view line, size_t max_bytes = kMaxLineClipBytes) {
    if (line.size() <= max_bytes) return std::string(line);
    constexpr std::string_view kEllipsis = "...";
    size_t cut = max_bytes > kEllipsis.size() ? max_bytes - kEllipsis.size() : max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) --cut;
    return std::string(line.substr(0, cut)) + std::string(kEllipsis);
}

// Reads a regular non-binary file <= 1 MiB from an already-validated parent directory fd.
// Returns false if unreadable, non-regular, empty, > 1 MiB, or binary (contains NUL).
bool read_searchable_text(int dir_fd, const char* filename, std::string& out) {
    out.clear();
    Fd fd(openat(dir_fd, filename, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!fd) return false;
    struct stat st{};
    if (fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (st.st_size <= 0 || st.st_size > static_cast<off_t>(kSearchFileLimit)) return false;
    out.reserve(static_cast<size_t>(st.st_size));
    std::array<char, 65536> buf;
    for (;;) {
        const ssize_t n = ::read(fd.get(), buf.data(), buf.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (n == 0) break;
        const size_t got = static_cast<size_t>(n);
        if (out.size() + got > kSearchFileLimit) {
            out.clear();
            return false;
        }
        const std::string_view chunk(buf.data(), got);
        if (chunk.find('\0') != std::string_view::npos) {
            out.clear();
            return false;
        }
        out.append(chunk);
    }
    return !out.empty();
}

struct ContentMatcher {
    bool use_regex = false;
    bool case_insensitive = false;
    bool fallback_used = false;
    std::string fallback_note;
    std::regex regex;
    std::string literal;
    std::string literal_lower;

    ContentMatcher(const std::string& pattern, bool icase)
        : case_insensitive(icase), literal(pattern),
          literal_lower(icase ? lower_ascii(pattern) : std::string{}) {
        if (pattern.empty()) return;
        if (pattern.size() > kMaxRegexPatternBytes) {
            fallback_used = true;
            fallback_note =
                "[note: pattern exceeded regex length limit; fell back to literal substring "
                "search]\n";
            return;
        }
        try {
            auto flags = std::regex::ECMAScript | std::regex::optimize;
            if (icase) flags |= std::regex::icase;
            regex = std::regex(pattern, flags);
            use_regex = true;
        } catch (const std::regex_error&) {
            fallback_used = true;
            fallback_note =
                "[note: invalid regex syntax; fell back to literal substring search]\n";
        }
    }

    bool matches_line(std::string_view line) const {
        if (use_regex) {
            try {
                return std::regex_search(line.data(), line.data() + line.size(), regex);
            } catch (const std::regex_error&) {
                // Fall back to literal match for this line on regex engine complexity errors.
            }
        }
        if (case_insensitive) {
            return lower_ascii(line).find(literal_lower) != std::string::npos;
        }
        return line.find(literal) != std::string_view::npos;
    }
};

struct SearchState {
    const Settings& cfg;
    const GlobMatcher& glob;
    const ContentMatcher& content;
    bool content_mode = false;
    int max_results = 100;
    int count = 0;
    size_t visited_files = 0;
    bool hit_max_results = false;
    bool hit_output_limit = false;
    bool hit_file_limit = false;
    std::string output{};
    size_t byte_budget = output_limit;

    bool stopped() const { return hit_max_results || hit_output_limit || hit_file_limit; }

    void emit_line(std::string line) {
        if (stopped()) return;
        if (count >= max_results) {
            hit_max_results = true;
            return;
        }
        line = cfg.clean(std::move(line));
        if (output.size() + line.size() > byte_budget) {
            hit_output_limit = true;
            return;
        }
        output += line;
        ++count;
    }

    void search_file(int parent_fd, const char* filename, const std::string& rel_ws,
                     const std::string& rel_sub) {
        if (stopped()) return;
        if (++visited_files > kMaxVisitedFiles) {
            hit_file_limit = true;
            return;
        }
        if (!glob.matches(rel_ws, rel_sub, filename)) return;
        if (!content_mode) {
            emit_line(rel_ws + "\n");
            return;
        }
        std::string text;
        if (!read_searchable_text(parent_fd, filename, text)) return;
        size_t pos = 0;
        size_t line_no = 0;
        while (pos < text.size() && !stopped()) {
            ++line_no;
            auto nl = text.find('\n', pos);
            size_t end = nl == std::string::npos ? text.size() : nl;
            size_t line_end = (end > pos && text[end - 1] == '\r') ? end - 1 : end;
            std::string_view line(text.data() + pos, line_end - pos);
            if (content.matches_line(line)) {
                emit_line(rel_ws + ":" + std::to_string(line_no) + ": " + clip_single_line(line) +
                          "\n");
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    }

    void walk_dir(int dir_fd, const fs::path& full_dir, const std::string& rel_ws_prefix,
                  const std::string& rel_sub_prefix, int depth) {
        if (stopped() || depth > kMaxWalkDepth) return;
        const int duped = fcntl(dir_fd, F_DUPFD_CLOEXEC, 3);
        if (duped < 0) return;
        struct DirCloser {
            void operator()(DIR* d) const noexcept { closedir(d); }
        };
        std::unique_ptr<DIR, DirCloser> dp(fdopendir(duped));
        if (!dp) {
            close(duped);
            return;
        }
        struct Entry {
            std::string name;
            std::string sort_key;
            bool is_dir = false;
            bool is_reg = false;
        };
        std::vector<Entry> entries;
        for (;;) {
            errno = 0;
            auto* entry = readdir(dp.get());
            if (!entry) break;
            std::string name(entry->d_name);
            if (name == "." || name == "..") continue;
            const fs::path child_full = full_dir / name;
            if (same_host_path(child_full, cfg.paths.home)) continue;
            struct stat st{};
            if (fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
            if (S_ISLNK(st.st_mode)) continue;
            if (S_ISDIR(st.st_mode)) {
                if (skip_search_dir(name)) continue;
                entries.push_back({name, name + "/", true, false});
            } else if (S_ISREG(st.st_mode)) {
                if (skip_search_file(name)) continue;
                entries.push_back({name, name, false, true});
            }
        }
        dp.reset();
        std::sort(entries.begin(), entries.end(),
                  [](const Entry& a, const Entry& b) { return a.sort_key < b.sort_key; });

        for (const auto& entry : entries) {
            if (stopped()) break;
            const fs::path child_full = full_dir / entry.name;
            const std::string child_ws =
                rel_ws_prefix.empty() ? entry.name : (rel_ws_prefix + "/" + entry.name);
            const std::string child_sub =
                rel_sub_prefix.empty() ? entry.name : (rel_sub_prefix + "/" + entry.name);

            if (entry.is_dir) {
                Fd child_fd(openat(dir_fd, entry.name.c_str(),
                                   O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
                if (!child_fd) continue;
                walk_dir(child_fd.get(), child_full, child_ws, child_sub, depth + 1);
            } else if (entry.is_reg) {
                search_file(dir_fd, entry.name.c_str(), child_ws, child_sub);
            }
        }
    }
};

} // namespace

std::string Harness::search_files(const SearchRequest& req) const {
    const std::string raw_path = req.path.empty() ? "." : req.path;
    if (raw_path.find_first_of("\r\n") != std::string::npos)
        throw Error("expected a relative path");
    const fs::path rel_root = files_.checked(raw_path, /*allow_skill_read=*/false);
    const fs::path full_root = (rel_root == ".") ? cfg_.paths.root : (cfg_.paths.root / rel_root);

    struct stat st{};
    if (lstat(full_root.c_str(), &st) != 0) {
        if (errno == ENOENT) throw Error("path not found: " + rel_root.generic_string());
        system_error("stat " + rel_root.generic_string());
    }
    if (S_ISLNK(st.st_mode)) throw Error("private directory or symbolic link is not allowed");
    if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
        throw Error("expected a directory or regular file");

    const int max_results = std::clamp(req.max_results, 1, 500);
    GlobMatcher glob(req.glob, req.case_insensitive);
    ContentMatcher content(req.pattern, req.case_insensitive);

    constexpr size_t kFooterReserve = 96;
    SearchState state{cfg_, glob, content, !req.pattern.empty(), max_results};
    state.byte_budget = output_limit > kFooterReserve ? output_limit - kFooterReserve : output_limit;
    if (state.content_mode && content.fallback_used) {
        state.output += content.fallback_note;
    }

    if (S_ISREG(st.st_mode)) {
        const auto rel_str = rel_root.generic_string();
        const auto filename = rel_root.filename().string();
        auto parent_fd = files_.open_dir(rel_root.parent_path());
        state.search_file(parent_fd.get(), filename.c_str(), rel_str, filename);
    } else {
        auto root_fd = files_.open_dir(rel_root);
        const std::string ws_prefix = (rel_root == ".") ? std::string{} : rel_root.generic_string();
        state.walk_dir(root_fd.get(), full_root, ws_prefix, {}, 0);
    }

    if (state.count == 0) return "No matches found.";

    if (state.hit_max_results) {
        state.output += "[truncated: reached max_results=" + std::to_string(max_results) + "]\n";
    } else if (state.hit_output_limit) {
        state.output += "[truncated: output limit reached]\n";
    } else if (state.hit_file_limit) {
        state.output += "[truncated: visited file limit reached]\n";
    }
    return state.output;
}

} // namespace kilncode
