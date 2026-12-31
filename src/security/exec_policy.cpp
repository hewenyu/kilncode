#include "security/exec_policy.hpp"
#include "harness/apply_patch.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <initializer_list>
#include <set>

namespace kilncode {
namespace {
namespace fs = std::filesystem;

constexpr std::string_view kWs = " \t\r\n";

std::string_view executable_basename(std::string_view raw) {
    auto slash = raw.rfind('/');
    return slash == std::string_view::npos ? raw : raw.substr(slash + 1);
}
bool is_ident_start(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}
bool is_ident_char(char c) { return is_ident_start(c) || (c >= '0' && c <= '9'); }
bool is_env_assignment(std::string_view word) {
    auto eq = word.find('=');
    if (eq == std::string_view::npos || eq == 0 || !is_ident_start(word[0])) return false;
    for (size_t i = 1; i < eq; ++i)
        if (!is_ident_char(word[i])) return false;
    return true;
}
bool in_list(std::string_view val, std::initializer_list<std::string_view> items) {
    for (auto item : items)
        if (val == item) return true;
    return false;
}
bool is_shell_reserved_keyword(std::string_view w) {
    return in_list(w, {"if",     "then",   "elif",  "else",   "fi",       "for",    "in",
                       "while",  "until",  "do",    "done",   "case",     "esac",   "select",
                       "function", "time", "coproc", "[[",    "]]",       "{",      "}",
                       "!"});
}
bool is_posix_shell_bin(std::string_view bin) {
    return in_list(bin, {"sh", "bash", "zsh", "dash", "ksh", "fish"});
}
bool short_flag_contains(std::string_view arg, char flag) {
    return arg.size() >= 2 && arg[0] == '-' && arg[1] != '-' &&
           arg.find(flag, 1) != std::string_view::npos;
}
bool contains_home_var(std::string_view text) {
    for (size_t pos = 0; (pos = text.find('$', pos)) != std::string_view::npos; ++pos) {
        if (text.substr(pos + 1, 4) == "HOME" &&
            (pos + 5 >= text.size() || !is_ident_char(text[pos + 5])))
            return true;
        if (text.substr(pos + 1, 5) == "{HOME" && pos + 6 < text.size() &&
            std::string_view("}:/-+?").find(text[pos + 6]) != std::string_view::npos)
            return true;
    }
    return false;
}
size_t skip_wrapper_opts(const std::vector<std::string>& words, size_t i,
                         std::initializer_list<std::string_view> val_opts, bool skip_env) {
    while (i < words.size()) {
        const std::string_view arg = words[i];
        if (arg == "--") return i + 1;
        if (in_list(arg, val_opts))
            i += 2;
        else if (arg.starts_with('-') || (skip_env && is_env_assignment(arg)))
            ++i;
        else
            break;
    }
    return i;
}

struct ScannedCommand {
    std::vector<std::string> words;
    std::vector<std::string> write_redirects;
    std::vector<std::string> read_redirects;
    bool saw_home_var = false;
};

void scan_shell_script(std::string_view script, size_t depth, std::vector<ScannedCommand>& out,
                       bool& depth_exceeded);
void unwrap_command_wrappers(const std::vector<std::string>& words, size_t depth,
                             std::vector<ScannedCommand>& out, bool& depth_exceeded);

void unwrap_command_slice(const std::vector<std::string>& words, size_t start_idx, size_t depth,
                          std::vector<ScannedCommand>& out, bool& depth_exceeded) {
    if (start_idx >= words.size()) return;
    if (depth + 1 > kMaxDangerWrapperDepth) {
        depth_exceeded = true;
        return;
    }
    std::vector<std::string> inner(words.begin() + static_cast<std::ptrdiff_t>(start_idx),
                                   words.end());
    out.push_back(ScannedCommand{inner, {}, {}, false});
    unwrap_command_wrappers(inner, depth + 1, out, depth_exceeded);
}

void unwrap_command_wrappers(const std::vector<std::string>& words, size_t depth,
                             std::vector<ScannedCommand>& out, bool& depth_exceeded) {
    if (words.empty()) return;
    const auto bin = executable_basename(words[0]);
    if (bin.empty()) return;

    if (is_posix_shell_bin(bin)) {
        bool has_c = false;
        size_t i = 1;
        for (; i < words.size(); ++i) {
            const std::string_view a = words[i];
            if (a == "--") { ++i; break; }
            if (a == "-o" || a == "+o") { ++i; continue; }
            if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
                if (a.find('c', 1) != std::string_view::npos) has_c = true;
            } else if (a.starts_with("--") || a.starts_with('+')) {
                if (a == "--command") has_c = true;
            } else {
                break;
            }
        }
        if (has_c && i < words.size()) scan_shell_script(words[i], depth + 1, out, depth_exceeded);
        return;
    }
    if (bin == "sudo") {
        unwrap_command_slice(words,
                             skip_wrapper_opts(words, 1,
                                               {"-u", "-g", "-C", "-D", "-h", "-p", "-r", "-t",
                                                "-T", "-U", "-R", "--user", "--group", "--chdir",
                                                "--host", "--prompt", "--role", "--type"},
                                               true),
                             depth, out, depth_exceeded);
        return;
    }
    if (bin == "env") {
        size_t i = 1;
        while (i < words.size()) {
            const std::string_view a = words[i];
            if (a == "--") { ++i; break; }
            if (a == "-S" || a == "--split-string") {
                if (i + 1 < words.size())
                    scan_shell_script(words[i + 1], depth + 1, out, depth_exceeded);
                i += 2;
            } else if (a.starts_with("--split-string=")) {
                scan_shell_script(a.substr(15), depth + 1, out, depth_exceeded);
                ++i;
            } else if (a.size() > 2 && a.starts_with("-S")) {
                scan_shell_script(a.substr(2), depth + 1, out, depth_exceeded);
                ++i;
            } else if (in_list(a, {"-u", "-C", "--unset", "--chdir"})) {
                i += 2;
            } else if (a.starts_with('-') || is_env_assignment(a)) {
                ++i;
            } else {
                break;
            }
        }
        unwrap_command_slice(words, i, depth, out, depth_exceeded);
        return;
    }
    if (bin == "trap") {
        const size_t i = (words.size() > 1 && words[1] == "--") ? 2 : 1;
        if (i < words.size() && !words[i].empty() && words[i] != "-" && !words[i].starts_with('-'))
            scan_shell_script(words[i], depth + 1, out, depth_exceeded);
        return;
    }
    if (bin == "xargs") {
        unwrap_command_slice(words,
                             skip_wrapper_opts(words, 1,
                                               {"-I", "-L", "-l", "-n", "-P", "-s", "-E", "-e",
                                                "-d", "-a", "-R", "--replace", "--max-lines",
                                                "--max-args", "--max-procs", "--max-chars", "--eof",
                                                "--delimiter", "--arg-file", "--process-slot-var"},
                                               false),
                             depth, out, depth_exceeded);
        return;
    }
    if (bin == "eval") {
        const size_t i = (words.size() > 1 && words[1] == "--") ? 2 : 1;
        if (i < words.size()) {
            std::string joined;
            for (size_t j = i; j < words.size(); ++j) {
                if (j > i) joined.push_back(' ');
                joined += words[j];
            }
            scan_shell_script(joined, depth + 1, out, depth_exceeded);
        }
        return;
    }
    if (bin == "command") {
        size_t i = 1;
        for (; i < words.size() && words[i].starts_with('-'); ++i) {
            if (words[i] == "--") { ++i; break; }
            if (short_flag_contains(words[i], 'v') || short_flag_contains(words[i], 'V')) return;
        }
        unwrap_command_slice(words, i, depth, out, depth_exceeded);
        return;
    }
    if (bin == "exec") {
        unwrap_command_slice(words, skip_wrapper_opts(words, 1, {"-a"}, false), depth, out,
                             depth_exceeded);
    } else if (bin == "nohup" || bin == "setsid") {
        unwrap_command_slice(words, skip_wrapper_opts(words, 1, {}, false), depth, out,
                             depth_exceeded);
    } else if (bin == "nice") {
        unwrap_command_slice(words, skip_wrapper_opts(words, 1, {"-n", "--adjustment"}, false),
                             depth, out, depth_exceeded);
    } else if (bin == "timeout") {
        size_t i = skip_wrapper_opts(words, 1, {"-k", "-s", "--kill-after", "--signal"}, false);
        if (i < words.size()) ++i; // duration operand
        unwrap_command_slice(words, i, depth, out, depth_exceeded);
    } else if (bin == "find") {
        for (size_t i = 1; i < words.size(); ++i) {
            if (!in_list(words[i], {"-exec", "-execdir", "-ok", "-okdir"})) continue;
            size_t j = i + 1;
            std::vector<std::string> inner;
            while (j < words.size() && words[j] != ";" && words[j] != "+")
                inner.push_back(words[j++]);
            if (!inner.empty()) unwrap_command_slice(inner, 0, depth, out, depth_exceeded);
            i = j;
        }
    }
}

std::string_view extract_paren_body(std::string_view s, size_t& i) {
    const size_t body_start = ++i;
    int nesting = 1;
    bool in_sq = false, in_dq = false;
    while (i < s.size() && nesting > 0) {
        char c = s[i];
        if (in_sq) { if (c == '\'') in_sq = false; ++i; continue; }
        if (c == '\\' && i + 1 < s.size()) { i += 2; continue; }
        if (in_dq) {
            if (c == '"') { in_dq = false; ++i; }
            else if (c == '$' && i + 1 < s.size() && s[i + 1] == '(') { ++nesting; i += 2; }
            else ++i;
            continue;
        }
        if (c == '\'') in_sq = true;
        else if (c == '"') in_dq = true;
        else if (c == '(') ++nesting;
        else if (c == ')' && --nesting == 0) {
            auto body = s.substr(body_start, i++ - body_start);
            return body;
        }
        ++i;
    }
    return s.substr(body_start, i - body_start);
}

std::string extract_backtick_body(std::string_view s, size_t& i, bool in_dq) {
    ++i;
    std::string body;
    while (i < s.size()) {
        char c = s[i];
        if (c == '\\' && i + 1 < s.size() &&
            (s[i + 1] == '`' || s[i + 1] == '$' || s[i + 1] == '\\' || (in_dq && s[i + 1] == '"'))) {
            body.push_back(s[i + 1]);
            i += 2;
            continue;
        }
        if (c == '`') { ++i; return body; }
        body.push_back(c);
        ++i;
    }
    return body;
}

struct PendingHeredoc {
    std::string delim;
    bool strip_tabs = false;
    bool is_shell = false;
};

void scan_shell_script(std::string_view script, size_t depth, std::vector<ScannedCommand>& out,
                       bool& depth_exceeded) {
    if (depth > kMaxDangerWrapperDepth) {
        depth_exceeded = true;
        return;
    }
    ScannedCommand current;
    std::vector<PendingHeredoc> heredocs;
    bool current_is_shell = false;

    auto flush_command = [&]() {
        size_t start = 0;
        while (start < current.words.size()) {
            const std::string_view w = current.words[start];
            if (in_list(w, {"for", "select", "case", "function"})) {
                start = current.words.size();
                break;
            }
            if (in_list(w, {"if", "then", "elif", "else", "do", "while", "until", "time", "coproc",
                            "!", "{", "fi", "done", "esac", "}"}))
                ++start;
            else
                break;
        }
        while (start < current.words.size() && is_env_assignment(current.words[start])) ++start;
        if (start > 0)
            current.words.erase(current.words.begin(),
                                current.words.begin() + static_cast<std::ptrdiff_t>(start));
        if (!current.words.empty() || !current.write_redirects.empty() ||
            !current.read_redirects.empty()) {
            auto words_copy = current.words;
            out.push_back(std::move(current));
            unwrap_command_wrappers(words_copy, depth, out, depth_exceeded);
        }
        current = ScannedCommand{};
        current_is_shell = false;
    };

    auto try_consume_subst = [&](size_t& i, bool in_dq, std::string& word, bool& saw_home) {
        if (script[i] == '$' && i + 1 < script.size() && script[i + 1] == '(') {
            ++i;
            auto body = extract_paren_body(script, i);
            if (contains_home_var(body)) saw_home = true;
            scan_shell_script(body, depth + 1, out, depth_exceeded);
            word += "$()";
            return true;
        }
        if (script[i] == '`') {
            scan_shell_script(extract_backtick_body(script, i, in_dq), depth + 1, out,
                              depth_exceeded);
            word += "``";
            return true;
        }
        if (script[i] == '$' && contains_home_var(script.substr(i, 8))) saw_home = true;
        return false;
    };

    auto read_word = [&](size_t& i, bool& saw_home, bool& produced) -> std::string {
        std::string word;
        produced = false;
        while (i < script.size() &&
               std::string_view(" \t\r\n;&|<>()").find(script[i]) == std::string_view::npos) {
            char c = script[i];
            produced = true;
            if (c == '\'') {
                const size_t start = ++i;
                while (i < script.size() && script[i] != '\'') ++i;
                word.append(script.substr(start, i - start));
                if (i < script.size()) ++i;
            } else if (c == '"') {
                ++i;
                while (i < script.size() && script[i] != '"') {
                    if (script[i] == '\\' && i + 1 < script.size() &&
                        std::string_view("$`\"\\\n").find(script[i + 1]) != std::string_view::npos) {
                        if (script[i + 1] != '\n') word.push_back(script[i + 1]);
                        i += 2;
                    } else if (!try_consume_subst(i, true, word, saw_home)) {
                        word.push_back(script[i++]);
                    }
                }
                if (i < script.size()) ++i;
            } else if (c == '\\' && i + 1 < script.size()) {
                if (script[i + 1] != '\n') word.push_back(script[i + 1]);
                i += 2;
            } else if (!try_consume_subst(i, false, word, saw_home)) {
                word.push_back(script[i++]);
            }
        }
        return word;
    };

    size_t i = 0;
    while (i < script.size() && !depth_exceeded) {
        char c = script[i];
        if (c == ' ' || c == '\t' || c == '\r') { ++i; continue; }
        if (c == '\n') {
            flush_command();
            ++i;
            for (const auto& hd : heredocs) {
                std::string body;
                while (i < script.size()) {
                    const size_t nl = script.find('\n', i);
                    const size_t end = nl == std::string_view::npos ? script.size() : nl;
                    std::string_view line = script.substr(i, end - i);
                    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                    std::string_view cmp = line;
                    if (hd.strip_tabs)
                        while (!cmp.empty() && cmp.front() == '\t') cmp.remove_prefix(1);
                    i = (nl == std::string_view::npos) ? script.size() : nl + 1;
                    if (cmp == hd.delim) break;
                    body.append(line);
                    body.push_back('\n');
                }
                if (hd.is_shell && !body.empty())
                    scan_shell_script(body, depth + 1, out, depth_exceeded);
            }
            heredocs.clear();
            continue;
        }
        if (c == '#') { while (i < script.size() && script[i] != '\n') ++i; continue; }
        if ((c == '<' || c == '>') && i + 1 < script.size() && script[i + 1] == '(') {
            ++i;
            scan_shell_script(extract_paren_body(script, i), depth + 1, out, depth_exceeded);
            continue;
        }
        if (c == ';' || c == '|' || c == '(' || c == ')') {
            flush_command();
            const bool dbl = i + 1 < script.size() &&
                             ((c == ';' && (script[i + 1] == ';' || script[i + 1] == '&')) ||
                              (c == '|' && (script[i + 1] == '|' || script[i + 1] == '&')));
            i += dbl ? 2 : 1;
            continue;
        }
        if (c == '&') {
            if (i + 1 < script.size() && script[i + 1] == '>') {
                i += (i + 2 < script.size() && script[i + 2] == '>') ? 3 : 2;
                while (i < script.size() && (script[i] == ' ' || script[i] == '\t')) ++i;
                bool saw_h = false, prod = false;
                auto target = read_word(i, saw_h, prod);
                if (saw_h) current.saw_home_var = true;
                if (!target.empty()) current.write_redirects.push_back(std::move(target));
                continue;
            }
            flush_command();
            i += (i + 1 < script.size() && script[i + 1] == '&') ? 2 : 1;
            continue;
        }
        if (c == '<' || c == '>') {
            const bool is_out = (c == '>');
            ++i;
            bool is_heredoc = false, is_herestring = false, strip_tabs = false, is_fd_dup = false;
            if (!is_out && i < script.size() && script[i] == '<') {
                ++i;
                if (i < script.size() && script[i] == '<') { ++i; is_herestring = true; }
                else {
                    is_heredoc = true;
                    if (i < script.size() && script[i] == '-') { strip_tabs = true; ++i; }
                }
            } else if (i < script.size() && (script[i] == '>' || script[i] == '|')) {
                ++i;
            } else if (i < script.size() && script[i] == '&') {
                ++i;
                is_fd_dup = true;
            }
            while (i < script.size() && (script[i] == ' ' || script[i] == '\t')) ++i;
            bool saw_h = false, prod = false;
            auto target = read_word(i, saw_h, prod);
            if (saw_h) current.saw_home_var = true;
            if (is_heredoc && !target.empty())
                heredocs.push_back({std::move(target), strip_tabs, current_is_shell});
            else if (is_herestring && current_is_shell && !target.empty())
                scan_shell_script(target, depth + 1, out, depth_exceeded);
            else if (!is_heredoc && !is_herestring && !is_fd_dup && !target.empty())
                (is_out ? current.write_redirects : current.read_redirects).push_back(std::move(target));
            continue;
        }
        size_t j = i;
        while (j < script.size() && std::isdigit(static_cast<unsigned char>(script[j]))) ++j;
        if (j > i && j < script.size() && (script[j] == '<' || script[j] == '>')) {
            i = j;
            continue;
        }
        bool saw_h = false, prod = false;
        auto word = read_word(i, saw_h, prod);
        if (saw_h) current.saw_home_var = true;
        if (!prod) continue;
        if (!current_is_shell && !word.empty() && !is_shell_reserved_keyword(word) &&
            !is_env_assignment(word)) {
            const bool had_cmd = std::any_of(current.words.begin(), current.words.end(),
                                             [](const std::string& w) {
                                                 return !w.empty() && !is_shell_reserved_keyword(w) &&
                                                        !is_env_assignment(w);
                                             });
            if (!had_cmd && is_posix_shell_bin(executable_basename(word))) current_is_shell = true;
        }
        current.words.push_back(std::move(word));
    }
    flush_command();
}

// ── Dangerous Command Classifiers ─────────────────────────────────────────────

bool is_benign_dev_target(std::string_view p) {
    return in_list(p, {"/dev/null", "/dev/stdout", "/dev/stderr", "/dev/tty"}) ||
           p.starts_with("/dev/fd/");
}

std::optional<DangerVerdict> classify_forced_rm(const ScannedCommand& cmd) {
    if (cmd.words.empty()) return std::nullopt;
    const auto bin = executable_basename(cmd.words[0]);
    if (bin == "rm") {
        bool has_force = false, has_recursive = false;
        for (size_t i = 1; i < cmd.words.size() && cmd.words[i] != "--"; ++i) {
            const std::string_view a = cmd.words[i];
            if (a == "--force" || short_flag_contains(a, 'f')) has_force = true;
            if (a == "--recursive" || short_flag_contains(a, 'r') || short_flag_contains(a, 'R'))
                has_recursive = true;
        }
        if (has_force)
            return DangerVerdict{true, true, "ForcedRm",
                                 "forced file deletion (rm -f / rm --force) requires human approval"};
        if (has_recursive)
            return DangerVerdict{true, true, "ForcedRm",
                                 "recursive file deletion (rm -r / rm --recursive) requires human approval"};
    }
    if (bin == "find" &&
        std::find(cmd.words.begin() + 1, cmd.words.end(), "-delete") != cmd.words.end()) {
        return DangerVerdict{true, true, "ForcedRm",
                             "recursive file deletion (find -delete) requires human approval"};
    }
    return std::nullopt;
}

std::optional<DangerVerdict> classify_destructive_git(const ScannedCommand& cmd) {
    if (cmd.words.empty() || executable_basename(cmd.words[0]) != "git") return std::nullopt;
    size_t i = skip_wrapper_opts(cmd.words, 1,
                                 {"-C", "-c", "--git-dir", "--work-tree", "--namespace",
                                  "--super-prefix", "--config-env", "--exec-path"},
                                 false);
    if (i >= cmd.words.size()) return std::nullopt;
    const std::string_view sub = cmd.words[i++];

    if (sub == "reset") {
        for (size_t j = i; j < cmd.words.size() && cmd.words[j] != "--"; ++j)
            if (cmd.words[j] == "--hard" || cmd.words[j] == "--merge")
                return DangerVerdict{true, true, "DestructiveGit",
                                     "destructive git reset --hard discards uncommitted work"};
    } else if (sub == "clean") {
        for (size_t j = i; j < cmd.words.size() && cmd.words[j] != "--"; ++j)
            if (cmd.words[j] == "--force" || short_flag_contains(cmd.words[j], 'f'))
                return DangerVerdict{true, true, "DestructiveGit",
                                     "destructive git clean -f permanently deletes untracked files"};
    } else if (sub == "push") {
        for (size_t j = i; j < cmd.words.size() && cmd.words[j] != "--"; ++j)
            if (in_list(cmd.words[j], {"--force", "--force-with-lease", "--force-if-includes",
                                       "--mirror"}) ||
                short_flag_contains(cmd.words[j], 'f'))
                return DangerVerdict{true, true, "DestructiveGit",
                                     "destructive git push --force rewrites remote branch history"};
    } else if (sub == "checkout") {
        bool after_dd = false;
        for (size_t j = i; j < cmd.words.size(); ++j) {
            const std::string_view a = cmd.words[j];
            if (!after_dd && a == "--") { after_dd = true; continue; }
            if (!after_dd && (a == "--force" || short_flag_contains(a, 'f')))
                return DangerVerdict{true, true, "DestructiveGit",
                                     "destructive git checkout --force discards local modifications"};
            if (in_list(a, {".", "./", ":/"}))
                return DangerVerdict{true, true, "DestructiveGit",
                                     "destructive git checkout -- . discards local working-tree modifications"};
        }
    } else if (sub == "restore") {
        for (size_t j = i; j < cmd.words.size(); ++j)
            if (in_list(cmd.words[j], {".", "./", ":/"}))
                return DangerVerdict{true, true, "DestructiveGit",
                                     "destructive git restore . discards local working-tree modifications"};
    } else if (sub == "branch") {
        bool has_d = false, has_f = false;
        for (size_t j = i; j < cmd.words.size() && cmd.words[j] != "--"; ++j) {
            const std::string_view a = cmd.words[j];
            if (short_flag_contains(a, 'D'))
                return DangerVerdict{true, true, "DestructiveGit",
                                     "destructive git branch -D force-deletes a git branch"};
            if (a == "--delete" || short_flag_contains(a, 'd')) has_d = true;
            if (a == "--force" || short_flag_contains(a, 'f')) has_f = true;
        }
        if (has_d && has_f)
            return DangerVerdict{true, true, "DestructiveGit",
                                 "destructive git branch -D force-deletes a git branch"};
    }
    return std::nullopt;
}

std::optional<DangerVerdict> classify_destructive_system(const ScannedCommand& cmd) {
    for (const auto& r : cmd.write_redirects)
        if (r.starts_with("/dev/") && !is_benign_dev_target(r))
            return DangerVerdict{true, true, "DestructiveSystem",
                                 "direct write redirection to system device (" + r + ")"};
    if (cmd.words.empty()) return std::nullopt;
    const auto bin = executable_basename(cmd.words[0]);

    if (bin == "mkfs" || bin.starts_with("mkfs.") || in_list(bin, {"mke2fs", "newfs", "wipefs"}))
        return DangerVerdict{true, true, "DestructiveSystem",
                             "filesystem formatting command (" + std::string(bin) + ") requires human approval"};
    if (bin == "dd") {
        for (size_t i = 1; i < cmd.words.size(); ++i)
            if (cmd.words[i].starts_with("of=/dev/") &&
                !is_benign_dev_target(std::string_view(cmd.words[i]).substr(3)))
                return DangerVerdict{true, true, "DestructiveSystem",
                                     "raw device write via dd (" + cmd.words[i] + ") requires human approval"};
    }
    if (in_list(bin, {"chmod", "chown", "chgrp"})) {
        for (size_t i = 1; i < cmd.words.size() && cmd.words[i] != "--"; ++i)
            if (cmd.words[i] == "--recursive" || short_flag_contains(cmd.words[i], 'R'))
                return DangerVerdict{true, true, "DestructiveSystem",
                                     "recursive permission/ownership change (" + std::string(bin) +
                                         " -R) requires human approval"};
    }
    if (bin == "kill") {
        bool has_sigkill = false, after_dd = false;
        for (size_t i = 1; i < cmd.words.size(); ++i) {
            const std::string_view a = cmd.words[i];
            if (!after_dd && a == "--") { after_dd = true; }
            else if (!after_dd && !has_sigkill) {
                if (in_list(a, {"-9", "-KILL", "-SIGKILL", "--signal=9", "--signal=KILL",
                                "--signal=SIGKILL"}))
                    has_sigkill = true;
                else if ((a == "-s" || a == "--signal") && i + 1 < cmd.words.size())
                    has_sigkill = in_list(cmd.words[++i], {"9", "KILL", "SIGKILL"});
            } else if (has_sigkill && a == "-1") {
                return DangerVerdict{true, true, "DestructiveSystem",
                                     "kill -9 -1 terminates all user processes and requires human approval"};
            }
        }
    }
    if (in_list(bin, {"shutdown", "reboot", "poweroff", "halt"}))
        return DangerVerdict{true, true, "DestructiveSystem",
                             "system power control command (" + std::string(bin) + ") requires human approval"};
    if (bin == "systemctl" && cmd.words.size() >= 2 &&
        in_list(cmd.words[1], {"poweroff", "reboot", "halt"}))
        return DangerVerdict{true, true, "DestructiveSystem",
                             "system power control command (systemctl " + cmd.words[1] + ") requires human approval"};
    if ((bin == "init" || bin == "telinit") && cmd.words.size() >= 2 &&
        (cmd.words[1] == "0" || cmd.words[1] == "6"))
        return DangerVerdict{true, true, "DestructiveSystem",
                             "system runlevel transition (" + std::string(bin) + " " + cmd.words[1] +
                                 ") requires human approval"};
    return std::nullopt;
}

bool has_parent_escape_component(std::string_view p) {
    return p == ".." || p.starts_with("../") || p.ends_with("/..") ||
           p.find("/../") != std::string_view::npos;
}
bool is_inside_workspace_root(std::string_view abs_path, std::string_view workspace_root) {
    if (workspace_root.empty() || !abs_path.starts_with('/')) return false;
    auto norm_root = fs::path(workspace_root).lexically_normal().generic_string();
    while (norm_root.size() > 1 && norm_root.ends_with('/')) norm_root.pop_back();
    auto norm_path = fs::path(abs_path).lexically_normal().generic_string();
    return norm_path == norm_root ||
           (norm_root != "/" && norm_path.size() > norm_root.size() &&
            norm_path.starts_with(norm_root) && norm_path[norm_root.size()] == '/');
}
bool is_sensitive_abs_root(std::string_view p) {
    if (p == "/") return true;
    for (std::string_view r : {"/etc", "/var", "/usr", "/root", "/boot", "/sbin", "/sys"})
        if (p == r || (p.size() > r.size() && p.starts_with(r) && p[r.size()] == '/')) return true;
    return false;
}
bool is_tmp_path(std::string_view p) { return p == "/tmp" || p.starts_with("/tmp/"); }
bool is_tmp_writing_command(std::string_view bin) {
    return in_list(bin, {"cp",     "mv",       "rm",     "tee",   "touch", "mkdir", "rmdir", "ln",
                         "install","dd",       "truncate","chmod","chown", "tar",   "unzip", "curl",
                         "wget",   "sort",     "sed",    "git",   "sh",    "bash"});
}

std::optional<std::string> check_path_piece_outside(std::string_view piece,
                                                    std::string_view workspace_root,
                                                    bool treat_tmp_as_write) {
    if (piece.empty()) return std::nullopt;
    if (has_parent_escape_component(piece) || piece.front() == '~' || contains_home_var(piece))
        return std::string(piece);
    if (piece.front() == '/') {
        if (is_benign_dev_target(piece) || is_inside_workspace_root(piece, workspace_root))
            return std::nullopt;
        if (is_sensitive_abs_root(piece) || (treat_tmp_as_write && is_tmp_path(piece)))
            return std::string(piece);
    }
    return std::nullopt;
}

std::optional<std::string> check_arg_outside(std::string_view arg, std::string_view workspace_root,
                                             bool treat_tmp_as_write) {
    if (arg.empty()) return std::nullopt;
    if (auto hit = check_path_piece_outside(arg, workspace_root, treat_tmp_as_write)) return hit;
    if (auto eq = arg.find('='); eq != std::string_view::npos && eq + 1 < arg.size()) {
        const bool opt_w = treat_tmp_as_write ||
                           in_list(arg.substr(0, eq), {"of", "--output", "--out", "--upload-pack",
                                                       "--receive-pack", "--git-dir", "--work-tree"});
        if (auto hit = check_path_piece_outside(arg.substr(eq + 1), workspace_root, opt_w))
            return hit;
    } else if (arg.size() > 2 && arg[0] == '-' && arg[1] != '-') {
        const auto attached = arg.substr(2);
        if (attached.find('/') != std::string_view::npos || attached.starts_with('.') ||
            attached.starts_with('~') || contains_home_var(attached)) {
            if (auto hit = check_path_piece_outside(
                    attached, workspace_root, treat_tmp_as_write || arg[1] == 'o' || arg[1] == 'C'))
                return hit;
        }
    }
    if (arg.find(':') != std::string_view::npos) {
        for (size_t start = 0; start <= arg.size();) {
            auto next = arg.find(':', start);
            auto piece = next == std::string_view::npos ? arg.substr(start)
                                                        : arg.substr(start, next - start);
            if (piece.starts_with("//")) piece.remove_prefix(2);
            if (auto hit = check_path_piece_outside(piece, workspace_root, treat_tmp_as_write))
                return hit;
            if (next == std::string_view::npos) break;
            start = next + 1;
        }
    }
    return std::nullopt;
}

std::optional<DangerVerdict> classify_outside_workspace(const ScannedCommand& cmd,
                                                        std::string_view workspace_root) {
    for (const auto& r : cmd.write_redirects)
        if (auto hit = check_path_piece_outside(r, workspace_root, true))
            return DangerVerdict{true, false, "OutsideWorkspaceAccess",
                                 "command writes to path outside workspace_root (" + *hit + ")"};
    for (const auto& r : cmd.read_redirects)
        if (auto hit = check_path_piece_outside(r, workspace_root, false))
            return DangerVerdict{true, false, "OutsideWorkspaceAccess",
                                 "command reads path outside workspace_root (" + *hit + ")"};
    if (!cmd.words.empty()) {
        const bool tmp_w = is_tmp_writing_command(executable_basename(cmd.words[0]));
        for (size_t i = 1; i < cmd.words.size(); ++i)
            if (auto hit = check_arg_outside(cmd.words[i], workspace_root, tmp_w))
                return DangerVerdict{true, false, "OutsideWorkspaceAccess",
                                     "command references path outside workspace_root (" + *hit + ")"};
    }
    if (cmd.saw_home_var)
        return DangerVerdict{true, false, "OutsideWorkspaceAccess",
                             "command references $HOME outside workspace_root"};
    return std::nullopt;
}

// ── Codex BANNED_PREFIX_SUGGESTIONS (exact entries from core/src/exec_policy.rs:64-153) ──

struct BannedPrefix { std::string_view first, second; };
constexpr BannedPrefix kBannedPrefixes[] = {
    {"/bin/bash", ""}, {"/bin/bash", "-c"}, {"/bin/bash", "-lc"},
    {"/bin/sh", ""}, {"/bin/sh", "-c"}, {"/bin/sh", "-lc"},
    {"/bin/zsh", ""}, {"/bin/zsh", "-c"}, {"/bin/zsh", "-lc"},
    {"Rscript", ""}, {"bash", ""}, {"bash", "-c"}, {"bash", "-lc"},
    {"bun", ""}, {"bun", "-e"}, {"bun", "run"},
    {"cmd", ""}, {"cmd", "/c"}, {"cmd", "/k"},
    {"cmd.exe", ""}, {"cmd.exe", "/c"}, {"cmd.exe", "/k"},
    {"dash", ""}, {"dash", "-c"}, {"deno", ""}, {"deno", "eval"},
    {"env", ""}, {"fish", ""}, {"fish", "-c"}, {"git", ""},
    {"julia", ""}, {"julia", "-e"}, {"ksh", ""}, {"ksh", "-c"},
    {"lua", ""}, {"lua", "-e"}, {"node", ""}, {"node", "-e"},
    {"nodejs", ""}, {"nodejs", "-e"}, {"npm", "run"}, {"osascript", ""},
    {"perl", ""}, {"perl", "-e"}, {"php", ""}, {"php", "-r"}, {"pnpm", "run"},
    {"powershell", ""}, {"powershell", "-Command"}, {"powershell", "-EncodedCommand"},
    {"powershell", "-File"}, {"powershell", "-c"},
    {"powershell.exe", ""}, {"powershell.exe", "-Command"}, {"powershell.exe", "-EncodedCommand"},
    {"powershell.exe", "-File"}, {"powershell.exe", "-c"},
    {"pwsh", ""}, {"pwsh", "-Command"}, {"pwsh", "-EncodedCommand"},
    {"pwsh", "-File"}, {"pwsh", "-c"}, {"pwsh", "-e"}, {"pwsh", "-ec"}, {"pwsh", "-f"},
    {"py", ""}, {"py", "-3"}, {"pypy", ""}, {"pypy3", ""},
    {"python", ""}, {"python", "-"}, {"python", "-c"},
    {"python3", ""}, {"python3", "-"}, {"python3", "-c"},
    {"pythonw", ""}, {"pyw", ""}, {"rm", ""}, {"ruby", ""}, {"ruby", "-e"},
    {"sh", ""}, {"sh", "-c"}, {"sh", "-lc"}, {"sudo", ""},
    {"yarn", "run"}, {"zsh", ""}, {"zsh", "-c"}, {"zsh", "-lc"},
};

bool matches_banned_pair(std::string_view first, std::string_view second, size_t len) {
    auto check_one = [&](std::string_view cand) {
        for (const auto& e : kBannedPrefixes) {
            const size_t elen = e.second.empty() ? 1 : 2;
            if (elen == len && e.first == cand && (len == 1 || e.second == second)) return true;
        }
        return false;
    };
    if (check_one(first)) return true;
    const auto base = executable_basename(first);
    return base != first && !base.empty() && check_one(base);
}
} // namespace

// ── Public API ────────────────────────────────────────────────────────────────

std::optional<std::vector<ShellSegment>>
parse_safe_word_segments(std::string_view cmd, bool allow_single_unquoted_hash) {
    if (cmd.empty() || cmd.size() > 16384) return std::nullopt;
    for (unsigned char c : cmd)
        if (c < 0x20 || c == 0x7f) return std::nullopt;

    std::vector<ShellSegment> segments;
    ShellSegment current;
    bool expect_command = true;
    for (size_t i = 0; i < cmd.size();) {
        while (i < cmd.size() && cmd[i] == ' ') ++i;
        if (i >= cmd.size()) break;
        if (cmd[i] == '&' || cmd[i] == '|' || cmd[i] == ';') {
            if (expect_command || current.words.empty()) return std::nullopt;
            if (cmd[i] == '&') {
                if (i + 1 < cmd.size() && cmd[i + 1] == '&') i += 2;
                else return std::nullopt;
            } else if (cmd[i] == '|') {
                if (i + 1 < cmd.size() && cmd[i + 1] == '&') return std::nullopt;
                i += (i + 1 < cmd.size() && cmd[i + 1] == '|') ? 2 : 1;
            } else {
                if (i + 1 < cmd.size() && (cmd[i + 1] == ';' || cmd[i + 1] == '&'))
                    return std::nullopt;
                ++i;
            }
            segments.push_back(std::move(current));
            current = ShellSegment{};
            expect_command = true;
            continue;
        }
        std::string word;
        bool word_has_quotes = false, word_has_unquoted = false, word_has_hash = false;
        const bool is_cmd_name = current.words.empty();
        while (i < cmd.size() && std::string_view(" &|;").find(cmd[i]) == std::string_view::npos) {
            char c = cmd[i];
            if (c == '\'') {
                word_has_quotes = true;
                const size_t start = ++i;
                while (i < cmd.size() && cmd[i] != '\'') ++i;
                if (i >= cmd.size()) return std::nullopt;
                word.append(cmd.substr(start, i++ - start));
            } else if (c == '"') {
                word_has_quotes = true;
                ++i;
                while (i < cmd.size() && cmd[i] != '"') {
                    char dc = cmd[i];
                    if (dc == '$' || dc == '`') return std::nullopt;
                    if (dc == '\\' && i + 1 < cmd.size() &&
                        std::string_view("$`\"\\\n").find(cmd[i + 1]) != std::string_view::npos)
                        return std::nullopt;
                    word.push_back(dc);
                    ++i;
                }
                if (i >= cmd.size()) return std::nullopt;
                ++i;
            } else {
                if (std::string_view("<>(){}*?[]\\~^$`").find(c) != std::string_view::npos)
                    return std::nullopt;
                if (c == '#') word_has_hash = true;
                if (!word_has_unquoted && !word_has_quotes && c == '=') return std::nullopt;
                word_has_unquoted = true;
                word.push_back(c);
                ++i;
            }
        }
        if (is_cmd_name && (word_has_quotes || word.empty() || is_shell_reserved_keyword(word) ||
                            word.find('=') != std::string::npos))
            return std::nullopt;
        if (word_has_quotes) current.has_quotes = true;
        if (word_has_hash) current.has_hash = true;
        current.words.push_back(std::move(word));
        expect_command = false;
    }
    if (expect_command || current.words.empty()) return std::nullopt;
    segments.push_back(std::move(current));
    const bool any_hash = std::any_of(segments.begin(), segments.end(),
                                      [](const ShellSegment& s) { return s.has_hash; });
    if (any_hash &&
        !(allow_single_unquoted_hash && segments.size() == 1 && !segments[0].has_quotes))
        return std::nullopt;
    return segments;
}

std::vector<std::vector<std::string>>
extract_all_segments_for_danger_scan(std::string_view cmd, bool* depth_exceeded) {
    bool exceeded = false;
    std::vector<ScannedCommand> scanned;
    scan_shell_script(cmd, 0, scanned, exceeded);
    if (depth_exceeded) *depth_exceeded = exceeded;
    std::vector<std::vector<std::string>> out;
    out.reserve(scanned.size());
    for (auto& s : scanned)
        if (!s.words.empty()) out.push_back(std::move(s.words));
    return out;
}

DangerVerdict classify_shell_danger(std::string_view cmd, std::string_view workspace_root) {
    bool exceeded = false;
    std::vector<ScannedCommand> scanned;
    scan_shell_script(cmd, 0, scanned, exceeded);
    for (const auto& seg : scanned) {
        if (auto v = classify_forced_rm(seg)) return *v;
        if (auto v = classify_destructive_git(seg)) return *v;
        if (auto v = classify_destructive_system(seg)) return *v;
    }
    if (exceeded)
        return DangerVerdict{true, true, "WrapperDepthExceeded",
                             "shell wrapper nesting exceeds safe analysis depth (fail-closed)"};
    for (const auto& seg : scanned)
        if (auto v = classify_outside_workspace(seg, workspace_root)) return *v;
    return DangerVerdict{};
}

bool is_banned_whitelist_prefix(const std::vector<std::string>& prefix_tokens) {
    if (prefix_tokens.empty() || prefix_tokens.size() > 2) return false;
    return matches_banned_pair(
        prefix_tokens[0], prefix_tokens.size() == 2 ? std::string_view(prefix_tokens[1]) : "",
        prefix_tokens.size());
}

bool is_banned_whitelist_prefix(std::string_view prefix) {
    std::vector<std::string> tokens;
    for (size_t i = 0; i < prefix.size();) {
        while (i < prefix.size() && kWs.find(prefix[i]) != std::string_view::npos) ++i;
        if (i >= prefix.size()) break;
        const size_t start = i;
        while (i < prefix.size() && kWs.find(prefix[i]) == std::string_view::npos) ++i;
        tokens.emplace_back(prefix.substr(start, i - start));
        if (tokens.size() > 2) return false;
    }
    return is_banned_whitelist_prefix(tokens);
}

bool is_banned_shell_whitelist_command(std::string_view cmd) {
    bool exceeded = false;
    auto segments = extract_all_segments_for_danger_scan(cmd, &exceeded);
    if (exceeded) return true;
    for (const auto& words : segments) {
        if (words.empty()) continue;
        if (is_banned_whitelist_prefix(words)) return true;
        if (words.size() >= 2 && matches_banned_pair(words[0], words[1], 2)) return true;
        if (executable_basename(words[0]) != "git" && matches_banned_pair(words[0], {}, 1))
            return true;
    }
    return false;
}

PatchSummary summarize_apply_patch(std::string_view patch) {
    PatchSummary summary;
    ParsedPatch parsed;
    try {
        parsed = parse_codex_patch(patch);
    } catch (const std::exception&) {
        summary.malformed = true;
        summary.target_summary = "(malformed patch)";
        return summary;
    }
    std::set<std::string> seen;
    auto push_target = [&](const std::string& p) {
        if (!p.empty() && seen.insert(p).second) summary.targets.push_back(p);
    };
    std::string out;
    size_t shown = 0;
    bool summary_capped = false;
    for (const auto& hunk : parsed.hunks) {
        if (hunk.kind == PatchHunk::Kind::DeleteFile) summary.has_delete = true;
        if (!hunk.move_path.empty()) summary.has_move = true;
        push_target(hunk.path);
        push_target(hunk.move_path);
        if (summary_capped) continue;
        std::string item = hunk.path + (hunk.kind == PatchHunk::Kind::DeleteFile
                                            ? " (delete)"
                                            : (!hunk.move_path.empty() ? " -> " + hunk.move_path : ""));
        const std::string piece = out.empty() ? item : ", " + item;
        if (!out.empty() && out.size() + piece.size() > 960) {
            out += " (+" + std::to_string(parsed.hunks.size() - shown) + " more)";
            summary_capped = true;
            continue;
        }
        out += piece;
        ++shown;
    }
    summary.target_summary = std::move(out);
    return summary;
}

} // namespace kilncode
