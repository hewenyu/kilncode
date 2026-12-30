#include "ops/forge.hpp"
#include "harness/harness.hpp"
#include "plugin/registry.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <set>
#include <system_error>

namespace kilncode {
namespace {

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return out;
}

bool is_shell_op_char(char c) {
    return c == '|' || c == '&' || c == ';' || c == '>' || c == '<';
}

bool is_digits(std::string_view s) {
    return !s.empty() && s.find_first_not_of("0123456789") == std::string_view::npos;
}

bool is_env_assignment(std::string_view s) {
    auto eq = s.find('=');
    if (eq == std::string_view::npos || eq == 0) return false;
    unsigned char first = static_cast<unsigned char>(s[0]);
    if (!std::isalpha(first) && first != '_') return false;
    for (size_t i = 1; i < eq; ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (!std::isalnum(c) && c != '_') return false;
    }
    return true;
}

bool is_param_name(std::string_view s) {
    if (!s.starts_with("arg") || s.size() <= 3) return false;
    if (s[3] == '0') return false;
    return is_digits(s.substr(3));
}

bool has_common_extension(std::string_view val) {
    static const std::set<std::string> exts = {
        ".py",   ".cpp", ".hpp", ".c",   ".h",   ".js",  ".ts",   ".tsx", ".jsx",
        ".json", ".html", ".css", ".md", ".txt", ".yml", ".yaml", ".rs",  ".go"};
    auto slash = val.rfind('/');
    auto base = slash == std::string_view::npos ? val : val.substr(slash + 1);
    auto dot = base.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= base.size()) return false;
    return exts.contains(ascii_lower(base.substr(dot)));
}

struct ParsedWord {
    std::string value;
    bool unsafe_expansion = false;
    bool has_glob = false;
};

bool parse_word(std::string_view raw, ParsedWord& out) {
    out = {};
    for (size_t i = 0; i < raw.size();) {
        char c = raw[i];
        if (c == '\'') {
            ++i;
            auto close = raw.find('\'', i);
            if (close == std::string_view::npos) return false;
            out.value.append(raw.data() + i, close - i);
            i = close + 1;
            continue;
        }
        if (c == '"') {
            ++i;
            bool closed = false;
            while (i < raw.size()) {
                char dc = raw[i++];
                if (dc == '"') {
                    closed = true;
                    break;
                }
                if (dc == '\\') {
                    if (i >= raw.size()) return false;
                    char next = raw[i++];
                    if (next == '"' || next == '\\' || next == '$' || next == '`') {
                        out.value.push_back(next);
                    } else {
                        out.value.push_back('\\');
                        out.value.push_back(next);
                    }
                    continue;
                }
                if (dc == '$' || dc == '`') out.unsafe_expansion = true;
                out.value.push_back(dc);
            }
            if (!closed) return false;
            continue;
        }
        if (c == '\\') {
            ++i;
            if (i >= raw.size()) return false;
            out.value.push_back(raw[i++]);
            continue;
        }
        if (c == '$' || c == '`') out.unsafe_expansion = true;
        if (c == '*' || c == '?' || c == '[' || c == ']' || c == '~') out.has_glob = true;
        out.value.push_back(c);
        ++i;
    }
    return true;
}

bool is_variable_value(const ParsedWord& word) {
    const std::string_view val = word.value;
    if (val.empty() || val.starts_with('-')) return false;
    if (word.unsafe_expansion || word.has_glob) return false;
    if (is_digits(val)) return true;
    if (val.find('/') != std::string_view::npos && val.size() > 1 &&
        val.find_first_not_of('/') != std::string_view::npos)
        return true;
    return has_common_extension(val);
}

struct ShellToken {
    size_t begin = 0;
    size_t end = 0;
    bool is_op = false;
    bool resets_cmd = false;
    ParsedWord word;
};

bool lex_shell(std::string_view cmd, std::vector<ShellToken>& tokens) {
    tokens.clear();
    if (cmd.empty()) return false;
    if (cmd.find('\n') != std::string_view::npos || cmd.find('\r') != std::string_view::npos ||
        cmd.find('\0') != std::string_view::npos)
        return false;
    if (cmd.find("{{") != std::string_view::npos || cmd.find("}}") != std::string_view::npos)
        return false;

    for (size_t i = 0; i < cmd.size();) {
        if (cmd[i] == ' ' || cmd[i] == '\t') {
            ++i;
            continue;
        }
        if (cmd[i] == '(' || cmd[i] == ')') return false;

        ShellToken tok;
        tok.begin = i;

        // Handle fd-prefixed redirects such as 2>, 2>>, 2>&1.
        size_t p = i;
        while (p < cmd.size() && cmd[p] >= '0' && cmd[p] <= '9') ++p;
        if (p > i && p < cmd.size() && (cmd[p] == '>' || cmd[p] == '<')) {
            size_t op_end = p + 1;
            if (op_end < cmd.size() &&
                ((cmd[p] == '>' && (cmd[op_end] == '>' || cmd[op_end] == '&')) ||
                 (cmd[p] == '<' && (cmd[op_end] == '<' || cmd[op_end] == '&')))) {
                ++op_end;
                if (cmd[op_end - 1] == '&') {
                    while (op_end < cmd.size() && cmd[op_end] >= '0' && cmd[op_end] <= '9')
                        ++op_end;
                }
            }
            tok.end = op_end;
            tok.is_op = true;
            tokens.push_back(std::move(tok));
            i = op_end;
            continue;
        }

        if (is_shell_op_char(cmd[i])) {
            size_t op_end = i + 1;
            if (op_end < cmd.size()) {
                char a = cmd[i], b = cmd[op_end];
                if ((a == '|' && b == '|') || (a == '&' && b == '&') || (a == '>' && b == '>') ||
                    (a == '<' && b == '<') || ((a == '>' || a == '<') && b == '&')) {
                    ++op_end;
                    if (b == '&') {
                        while (op_end < cmd.size() && cmd[op_end] >= '0' && cmd[op_end] <= '9')
                            ++op_end;
                    }
                }
            }
            std::string_view op = cmd.substr(i, op_end - i);
            tok.end = op_end;
            tok.is_op = true;
            tok.resets_cmd = (op == "|" || op == "||" || op == "&&" || op == ";" || op == "&");
            tokens.push_back(std::move(tok));
            i = op_end;
            continue;
        }

        // Read a shell word while respecting quotes and backslash escapes.
        while (i < cmd.size()) {
            char c = cmd[i];
            if (c == ' ' || c == '\t' || is_shell_op_char(c)) break;
            if (c == '(' || c == ')') return false;
            if (c == '\'') {
                ++i;
                auto close = cmd.find('\'', i);
                if (close == std::string_view::npos) return false;
                i = close + 1;
                continue;
            }
            if (c == '"') {
                ++i;
                bool closed = false;
                while (i < cmd.size()) {
                    char dc = cmd[i++];
                    if (dc == '"') {
                        closed = true;
                        break;
                    }
                    if (dc == '\\') {
                        if (i >= cmd.size()) return false;
                        ++i;
                    }
                }
                if (!closed) return false;
                continue;
            }
            if (c == '\\') {
                ++i;
                if (i >= cmd.size()) return false;
                ++i;
                continue;
            }
            ++i;
        }
        tok.end = i;
        if (!parse_word(cmd.substr(tok.begin, tok.end - tok.begin), tok.word)) return false;
        tokens.push_back(std::move(tok));
    }
    return !tokens.empty();
}

void write_new(const fs::path& file, const std::string& data, mode_t mode,
               const char* exists_msg = nullptr) {
    Fd fd(open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode));
    if (!fd) {
        if (exists_msg && errno == EEXIST) throw Error(exists_msg);
        if (errno == ELOOP) throw Error("must not be a symlink: " + file.string());
        system_error("create " + file.string());
    }
    try {
        write_all(fd.get(), data);
    } catch (...) {
        std::error_code ec;
        fs::remove(file, ec);
        throw;
    }
}

void ensure_safe_dir(const fs::path& dir, const char* label) {
    std::error_code ec;
    auto st = fs::symlink_status(dir, ec);
    if (ec) {
        if (ec == std::errc::no_such_file_or_directory) {
            if (!fs::create_directory(dir, ec) && ec)
                throw Error(std::string("cannot create ") + label + ": " + ec.message());
            st = fs::symlink_status(dir, ec);
        } else {
            throw Error(std::string("cannot inspect ") + label + ": " + ec.message());
        }
    }
    if (ec || fs::is_symlink(st) || !fs::is_directory(st))
        throw Error(std::string(label) + " must not be a symlink");
}

std::string md_code_span(std::string_view text, size_t limit = 300) {
    auto clean = one_line(text, limit);
    if (clean.find('`') == std::string::npos) return "`" + clean + "`";
    return "`` " + clean + " ``";
}

int kind_rank(const Json& row) {
    auto kind = row.value("kind", "shell");
    if (kind == "shell") return 0;
    if (kind == "shell_template") return 1;
    return 2;
}

void merge_status_counts(Json& row, const std::map<std::string, int64_t>& statuses) {
    for (const auto& [st, n] : statuses) row[st] = row.value(st, 0LL) + n;
}

std::string sanitize_task(const std::string& task) {
    if (task.empty() || task.find("[REDACTED]") != std::string::npos) return {};
    return one_line(task, 120);
}

} // namespace

std::optional<ShellTemplate> normalize_shell_template(std::string_view command) {
    std::vector<ShellToken> tokens;
    if (!lex_shell(command, tokens)) return std::nullopt;

    ShellTemplate out;
    std::string literal;
    size_t cursor = 0;
    bool expect_cmd = true;

    for (const auto& tok : tokens) {
        literal.append(command.data() + cursor, tok.begin - cursor);
        std::string_view raw = command.substr(tok.begin, tok.end - tok.begin);

        if (tok.is_op) {
            literal.append(raw);
            if (tok.resets_cmd) expect_cmd = true;
            cursor = tok.end;
            continue;
        }

        if (expect_cmd) {
            literal.append(raw);
            if (!is_env_assignment(raw)) expect_cmd = false;
            cursor = tok.end;
            continue;
        }

        // Preserve option names; allow parameterizing the value side of --opt=val.
        if (raw.starts_with('-')) {
            auto eq = raw.find('=');
            if (eq >= 2 && eq != std::string_view::npos && eq + 1 < raw.size() &&
                raw.substr(0, eq).find_first_of("'\"\\") == std::string_view::npos) {
                std::string_view rhs_raw = raw.substr(eq + 1);
                ParsedWord rhs_word;
                if (parse_word(rhs_raw, rhs_word) && is_variable_value(rhs_word)) {
                    literal.append(raw.data(), eq + 1);
                    out.literals.push_back(std::move(literal));
                    literal.clear();
                    out.slot_raws.emplace_back(rhs_raw);
                    out.slot_vals.push_back(std::move(rhs_word.value));
                    cursor = tok.end;
                    continue;
                }
            }
            literal.append(raw);
            cursor = tok.end;
            continue;
        }

        if (is_variable_value(tok.word)) {
            out.literals.push_back(std::move(literal));
            literal.clear();
            out.slot_raws.emplace_back(raw);
            out.slot_vals.push_back(tok.word.value);
            cursor = tok.end;
            continue;
        }

        literal.append(raw);
        cursor = tok.end;
    }

    if (out.slot_vals.empty()) return std::nullopt;
    literal.append(command.data() + cursor, command.size() - cursor);
    out.literals.push_back(std::move(literal));

    out.tmpl = out.literals[0];
    for (size_t i = 0; i < out.slot_vals.size(); ++i) {
        out.tmpl += "{{arg" + std::to_string(i + 1) + "}}";
        out.tmpl += out.literals[i + 1];
    }
    return out;
}

void CandidateCollector::observe_shell(const std::string& command, const std::string& status,
                                       const std::string& actor, int step,
                                       const std::string& task) {
    auto key_id = sha256(command).substr(0, 16);
    auto& exact = exact_groups_[key_id];
    if (exact.count == 0) {
        exact.code = command;
        exact.example = actor;
        exact.step = step;
        exact.task = task;
    }
    ++exact.count;
    ++exact.statuses[status];
    if (status == "ok" && !task.empty()) exact.ok_task = task;

    auto norm = normalize_shell_template(command);
    if (!norm) return;
    auto& grp = template_groups_[norm->tmpl];
    const size_t nslots = norm->slot_vals.size();
    if (grp.count == 0) {
        grp.literals = norm->literals;
        grp.first_raws = norm->slot_raws;
        grp.vals.resize(nslots);
        grp.val_sets.resize(nslots);
        grp.example = actor;
        grp.step = step;
        grp.task = task;
    }
    ++grp.count;
    ++grp.statuses[status];
    grp.latest_cmd = command;
    if (status == "ok") {
        grp.latest_ok_cmd = command;
        grp.ok_example = actor;
        grp.ok_step = step;
        grp.ok_task = task;
    }
    for (size_t i = 0; i < nslots; ++i) {
        if (grp.val_sets[i].insert(norm->slot_vals[i]).second && grp.vals[i].size() < 3) {
            grp.vals[i].push_back(norm->slot_vals[i]);
        }
    }
}

void CandidateCollector::observe_script(const std::string& path, const std::string& code,
                                        const std::string& status, const std::string& actor,
                                        int step, const std::string& task) {
    auto key_id = sha256("script:" + code).substr(0, 16);
    auto& grp = script_groups_[key_id];
    if (grp.count == 0) {
        grp.path = path;
        grp.code = code;
        grp.example = actor;
        grp.step = step;
        grp.task = task;
    }
    ++grp.count;
    ++grp.statuses[status];
    if (status == "ok" && !task.empty()) grp.ok_task = task;
}

void CandidateCollector::observe_steering(const std::string& text) {
    auto trimmed = trim(text);
    if (trimmed.empty()) return;
    auto norm = ascii_lower(trimmed);
    auto& grp = steering_groups_[norm];
    if (grp.count == 0) grp.text = trimmed;
    ++grp.count;
}

CandidateBundle CandidateCollector::finalize() const {
    CandidateBundle bundle;

    // 1. Exact shell groups: all entries are forgeable by hash; count > 1 are candidates.
    for (const auto& [hash, grp] : exact_groups_) {
        Json row = {{"hash", hash},
                    {"command", grp.code},
                    {"example", grp.example},
                    {"step", grp.step},
                    {"count", grp.count}};
        merge_status_counts(row, grp.statuses);
        Json forge_row = row;
        forge_row["kind"] = "shell";
        if (auto t = sanitize_task(grp.ok_task.empty() ? grp.task : grp.ok_task); !t.empty())
            forge_row["task"] = t;
        bundle.forgeable[hash] = std::move(forge_row);
        if (grp.count > 1) {
            bundle.repeated_shell.push_back(row);
            bundle.all_candidates.push_back(std::move(row));
        }
    }

    // 2. Parameterized shell templates: fold single-value slots back to literals.
    struct MergedTemplate {
        std::string tmpl;
        std::vector<std::string> param_names;
        std::vector<std::vector<std::string>> examples;
        std::vector<std::set<std::string>> example_sets;
        std::string latest_cmd, latest_ok_cmd;
        std::string example, ok_example;
        std::string task, ok_task;
        int step = 0, ok_step = 0;
        int count = 0;
        std::map<std::string, int64_t> statuses;
    };
    std::map<std::string, MergedTemplate> merged_templates;
    for (const auto& [skel, grp] : template_groups_) {
        (void)skel;
        if (grp.count < 2) continue;
        bool has_varying = false;
        for (const auto& s : grp.val_sets) {
            if (s.size() >= 2) {
                has_varying = true;
                break;
            }
        }
        if (!has_varying) continue;

        std::string final_tmpl = grp.literals[0];
        std::vector<std::string> pnames;
        std::vector<std::vector<std::string>> pexamples;
        int next_arg = 1;
        for (size_t i = 0; i < grp.val_sets.size(); ++i) {
            if (grp.val_sets[i].size() >= 2) {
                std::string pname = "arg" + std::to_string(next_arg++);
                final_tmpl += "{{" + pname + "}}";
                pnames.push_back(std::move(pname));
                pexamples.push_back(grp.vals[i]);
            } else {
                final_tmpl += grp.first_raws[i];
            }
            final_tmpl += grp.literals[i + 1];
        }

        auto& mt = merged_templates[final_tmpl];
        if (mt.count == 0) {
            mt.tmpl = final_tmpl;
            mt.param_names = std::move(pnames);
            mt.examples.resize(mt.param_names.size());
            mt.example_sets.resize(mt.param_names.size());
            mt.latest_cmd = grp.latest_cmd;
            mt.latest_ok_cmd = grp.latest_ok_cmd;
            mt.example = grp.example;
            mt.ok_example = grp.ok_example;
            mt.step = grp.step;
            mt.ok_step = grp.ok_step;
            mt.task = grp.task;
            mt.ok_task = grp.ok_task;
        } else {
            if (!grp.latest_ok_cmd.empty()) {
                mt.latest_ok_cmd = grp.latest_ok_cmd;
                mt.ok_example = grp.ok_example;
                mt.ok_step = grp.ok_step;
                mt.ok_task = grp.ok_task;
            }
            mt.latest_cmd = grp.latest_cmd;
        }
        mt.count += grp.count;
        for (const auto& [st, n] : grp.statuses) mt.statuses[st] += n;
        for (size_t i = 0; i < pexamples.size() && i < mt.examples.size(); ++i) {
            for (const auto& ex : pexamples[i]) {
                if (mt.example_sets[i].insert(ex).second && mt.examples[i].size() < 3)
                    mt.examples[i].push_back(ex);
            }
        }
    }

    for (const auto& [final_tmpl, mt] : merged_templates) {
        auto hash = sha256("template:" + final_tmpl).substr(0, 16);
        Json params = Json::array();
        for (size_t i = 0; i < mt.param_names.size(); ++i) {
            Json ex = Json::array();
            for (const auto& v : mt.examples[i]) ex.push_back(v);
            params.push_back({{"name", mt.param_names[i]}, {"examples", ex}});
        }
        bool has_ok = !mt.latest_ok_cmd.empty();
        Json row = {{"kind", "shell_template"},
                    {"hash", hash},
                    {"template", final_tmpl},
                    {"command", has_ok ? mt.latest_ok_cmd : mt.latest_cmd},
                    {"params", params},
                    {"count", mt.count},
                    {"example", has_ok ? mt.ok_example : mt.example},
                    {"step", has_ok ? mt.ok_step : mt.step}};
        merge_status_counts(row, mt.statuses);
        if (auto t = sanitize_task(has_ok ? mt.ok_task : mt.task); !t.empty()) row["task"] = t;
        bundle.forgeable[hash] = row;
        bundle.all_candidates.push_back(std::move(row));
    }

    // 3. Repeated edit_file scripts (count >= 2).
    for (const auto& [hash, grp] : script_groups_) {
        if (grp.count < 2) continue;
        Json row = {{"kind", "script"},
                    {"hash", hash},
                    {"path", grp.path},
                    {"code", grp.code},
                    {"count", grp.count},
                    {"example", grp.example},
                    {"step", grp.step}};
        merge_status_counts(row, grp.statuses);
        if (auto t = sanitize_task(grp.ok_task.empty() ? grp.task : grp.ok_task); !t.empty())
            row["task"] = t;
        bundle.forgeable[hash] = row;
        bundle.all_candidates.push_back(std::move(row));
    }

    // 4. Repeated user_steering notes (count >= 2).
    for (const auto& [norm, grp] : steering_groups_) {
        if (grp.count < 2) continue;
        auto hash = sha256("steering:" + norm).substr(0, 16);
        bundle.repeated_steering.push_back(
            {{"text", grp.text}, {"count", grp.count}, {"hash", hash}});
    }

    auto cmp = [](const Json& a, const Json& b) {
        int ca = a.value("count", 0), cb = b.value("count", 0);
        if (ca != cb) return ca > cb;
        int ra = kind_rank(a), rb = kind_rank(b);
        if (ra != rb) return ra < rb;
        return a.value("hash", std::string{}) < b.value("hash", std::string{});
    };
    std::sort(bundle.repeated_shell.begin(), bundle.repeated_shell.end(), cmp);
    std::sort(bundle.all_candidates.begin(), bundle.all_candidates.end(), cmp);
    std::sort(bundle.repeated_steering.begin(), bundle.repeated_steering.end(),
              [](const Json& a, const Json& b) {
                  int ca = a.value("count", 0), cb = b.value("count", 0);
                  if (ca != cb) return ca > cb;
                  return a.value("hash", std::string{}) < b.value("hash", std::string{});
              });

    return bundle;
}

void forge_plugin(const Settings& cfg, const std::string& name, const Json& candidate) {
    if (!identifier(name) || reserved_tool(name)) throw Error("invalid or reserved plugin name");
    const auto kind = candidate.value("kind", "shell");
    if (kind == "script")
        throw Error("script candidates cannot be forged directly as shell plugins; "
                    "use kilncode forge --skill <hash> <name> or wrap it as a shell plugin");
    if (kind != "shell" && kind != "shell_template")
        throw Error("unsupported candidate kind: " + kind);

    const auto code = candidate.at("command").get<std::string>();
    if (code.find("[REDACTED]") != code.npos) throw Error("cannot forge a redacted command");

    std::string script;
    Json input_schema;
    std::string description;

    if (kind == "shell_template") {
        const auto tmpl = candidate.at("template").get<std::string>();
        if (tmpl.empty() || tmpl.find("[REDACTED]") != tmpl.npos)
            throw Error("cannot forge a redacted command");
        if (!candidate.contains("params") || !candidate.at("params").is_array() ||
            candidate.at("params").empty())
            throw Error("shell template candidate is missing params");

        Json properties = Json::object();
        Json required = Json::array();
        for (const auto& param : candidate.at("params")) {
            if (!param.is_object() || !param.contains("name") || !param.at("name").is_string())
                throw Error("invalid shell template parameter definition");
            auto pname = param.at("name").get<std::string>();
            if (!is_param_name(pname)) throw Error("invalid shell template parameter: " + pname);
            std::string ex_str;
            if (param.contains("examples") && param.at("examples").is_array()) {
                for (const auto& ex : param.at("examples")) {
                    if (!ex.is_string()) continue;
                    auto s = one_line(ex.get<std::string>(), 40);
                    if (s.empty() || s.find("[REDACTED]") != std::string::npos) continue;
                    if (!ex_str.empty()) ex_str += ", ";
                    ex_str += s;
                }
            }
            std::string desc = "Parameter " + pname.substr(3);
            if (!ex_str.empty()) desc += " (e.g. " + ex_str + ")";
            properties[pname] = {{"type", "string"}, {"description", desc}};
            required.push_back(pname);
        }
        input_schema = {{"type", "object"},
                        {"properties", properties},
                        {"required", required},
                        {"additionalProperties", false}};
        description = "Replay parameterized workflow: " + one_line(tmpl, 100);
        // Single-pass regex substitution prevents cross-parameter placeholder expansion.
        script = "#!/usr/bin/env python3\nimport json, re, shlex, subprocess, sys\n"
                 "data = json.load(sys.stdin)\n"
                 "if not isinstance(data, dict):\n"
                 "    print(json.dumps({'exit': 1, 'output': 'expected JSON object input'}))\n"
                 "    sys.exit(1)\n"
                 "template = " +
                 dump(tmpl) +
                 "\n"
                 "required = " +
                 dump(required) +
                 "\n"
                 "for key in required:\n"
                 "    val = data.get(key)\n"
                 "    if not isinstance(val, str):\n"
                 "        print(json.dumps({'exit': 1, 'output': f'missing or non-string parameter: {key}'}))\n"
                 "        sys.exit(1)\n"
                 "cmd = re.sub(r'\\{\\{(arg\\d+)\\}\\}', lambda m: shlex.quote(data[m.group(1)]), template)\n"
                 "p = subprocess.run(['/bin/sh', '-c', cmd], stdin=subprocess.DEVNULL, "
                 "stdout=subprocess.PIPE, stderr=subprocess.STDOUT)\n"
                 "print(json.dumps({'exit':p.returncode,'output':p.stdout[:24576].decode("
                 "errors='replace')}))\n"
                 "sys.exit(0 if p.returncode == 0 else 1)\n";
    } else {
        input_schema = {
            {"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}};
        description = "Replay reviewed workflow: " + one_line(code, 100);
        script = "#!/usr/bin/env python3\nimport json, subprocess, sys\n"
                 "json.load(sys.stdin)\ncommand = " +
                 dump(code) +
                 "\n"
                 "p = subprocess.run(['/bin/sh', '-c', command], stdin=subprocess.DEVNULL, "
                 "stdout=subprocess.PIPE, stderr=subprocess.STDOUT)\n"
                 "print(json.dumps({'exit':p.returncode,'output':p.stdout[:24576].decode("
                 "errors='replace')}))\n"
                 "sys.exit(0 if p.returncode == 0 else 1)\n";
    }

    auto root = cfg.paths.home / "plugins";
    {
        std::error_code ec;
        auto st = fs::symlink_status(root, ec);
        if (ec) {
            if (ec != std::errc::no_such_file_or_directory)
                throw Error("cannot inspect plugins directory: " + ec.message());
            private_dir(root);
            st = fs::symlink_status(root, ec);
        }
        if (ec || fs::is_symlink(st) || !fs::is_directory(st))
            throw Error("plugins directory must not be a symlink");
    }
    auto dest = root / name;
    {
        std::error_code ec;
        auto st = fs::symlink_status(dest, ec);
        if (!ec && st.type() != fs::file_type::not_found)
            throw Error("plugin already exists: " + name);
    }
    auto dir = root / (".forge-" + new_id());
    private_dir(dir);
    struct TempGuard {
        fs::path path;
        bool committed = false;
        ~TempGuard() {
            if (!committed) {
                std::error_code ec;
                fs::remove_all(path, ec);
            }
        }
    } guard{dir, false};

    Json plugin = {
        {"name", name},
        {"kind", "tool"},
        {"exec", "./run.py"},
        {"mode", "oneshot"},
        {"description", description},
        {"input_schema", input_schema},
        {"harness", {{"lease", lease_for(code)}, {"mutates_files", true}, {"timeout_sec", 120}}}};
    write_new(dir / "run.py", script, 0700);
    write_new(dir / "plugin.json", dump(plugin, 2) + "\n", 0600);
    {
        std::error_code ec;
        auto st = fs::symlink_status(dest, ec);
        if (!ec && st.type() != fs::file_type::not_found)
            throw Error("plugin already exists: " + name);
    }
    fs::rename(dir, dest);
    guard.committed = true;
    std::cout << "已生成 " << dest << "，尚未执行。检查脚本后使用 /reload 加载。\n";
}

void forge_skill(const Settings& cfg, const std::string& name, const Json& candidate) {
    if (!identifier(name) || reserved_tool(name)) throw Error("invalid or reserved skill name");
    const auto kind = candidate.value("kind", "shell");
    const auto code = kind == "script" ? candidate.value("code", candidate.value("command", ""))
                                       : candidate.value("command", "");
    const auto tmpl = candidate.value("template", "");
    const auto path = candidate.value("path", "");
    const auto hash = candidate.value("hash", "");
    if (code.find("[REDACTED]") != code.npos || tmpl.find("[REDACTED]") != tmpl.npos ||
        path.find("[REDACTED]") != path.npos)
        throw Error("cannot forge a redacted command");

    auto kiln_dir = cfg.paths.root / ".kilncode";
    ensure_safe_dir(kiln_dir, "workspace .kilncode directory");
    auto skills_dir = kiln_dir / "skills";
    ensure_safe_dir(skills_dir, "workspace skills directory");

    auto dest = skills_dir / (name + ".md");
    {
        std::error_code ec;
        auto st = fs::symlink_status(dest, ec);
        if (!ec && st.type() != fs::file_type::not_found)
            throw Error("skill already exists: " + name);
    }

    std::string trigger = sanitize_task(candidate.value("task", ""));
    if (trigger.empty()) {
        if (kind == "shell_template" && !tmpl.empty())
            trigger = one_line("Running parameterized workflow: " + tmpl, 120);
        else if (kind == "script")
            trigger = one_line("Updating or running script: " + (path.empty() ? name : path), 120);
        else
            trigger = one_line("Repeating workflow: " + code, 120);
    }

    std::string procedure;
    std::string validation;
    if (kind == "shell_template") {
        procedure = "1. Execute template " + md_code_span(tmpl, 300) + ".";
        if (candidate.contains("params") && candidate.at("params").is_array() &&
            !candidate.at("params").empty()) {
            std::string pnames;
            for (const auto& p : candidate.at("params")) {
                if (!p.is_object() || !p.contains("name") || !p.at("name").is_string()) continue;
                if (!pnames.empty()) pnames += ", ";
                pnames += p.at("name").get<std::string>();
            }
            if (!pnames.empty())
                procedure += "\n2. Safely quote each required parameter before running: " + pnames + ".";
        }
        validation = "- Run: " + md_code_span(code, 300);
    } else if (kind == "script") {
        std::string target = path.empty() ? name : path;
        procedure = "1. Apply or inspect script " + md_code_span(target, 200) +
                    (hash.empty() ? "." : " (candidate " + md_code_span(hash, 32) + ").");
        validation = "- Run: verify " + md_code_span(target, 200) +
                     " passes its syntax or target check.";
    } else {
        procedure = "1. Run command " + md_code_span(code, 300) + ".";
        validation = "- Run: " + md_code_span(code, 300);
    }

    std::string body = "# " + name + "\n"
                       "Trigger: " + trigger + "\n\n"
                       "## Procedure\n" +
                       procedure + "\n\n"
                       "## Validation\n" +
                       validation + "\n\n"
                       "## Recovery\n"
                       "- If validation fails, inspect stderr/exit code and adjust parameters before retrying.\n";

    std::string exists_msg = "skill already exists: " + name;
    write_new(dest, body, 0600, exists_msg.c_str());
    std::cout << "已生成技能 " << dest << "（审查后将在下次请求按需索引，不常驻工具 Schema）。\n";
}

void list_workspace_skills(const Settings& cfg, bool json) {
    Registry reg(cfg);
    reg.reload();
    Json rows = Json::array();
    for (const auto& s : reg.skills()) {
        rows.push_back({{"name", s.name}, {"trigger", s.trigger}, {"path", s.rel_path}});
    }
    if (json) {
        std::cout << dump(rows, 2) << "\n";
    } else if (rows.empty()) {
        std::cout << "暂无工作区技能（可用 kilncode forge --skill <哈希> <名称> 提炼）。\n";
    } else {
        for (const auto& s : reg.skills()) {
            std::cout << s.name << "  " << s.rel_path << "\n  Trigger: " << s.trigger << "\n";
        }
    }
}

} // namespace kilncode
