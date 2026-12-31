#include "corps/turn_outcome.hpp"
#include <algorithm>
#include <cctype>
#include <string_view>
#include <vector>

namespace kilncode {
namespace {

struct ParsedShell {
    std::vector<std::vector<std::string>> segments;
    bool has_pipe = false;
};

ParsedShell parse_shell_segments(std::string_view cmd) {
    ParsedShell out;
    std::vector<std::string> seg;
    std::string tok;
    bool in_s = false, in_d = false, esc = false;
    auto push_tok = [&] {
        if (!tok.empty()) {
            seg.push_back(std::move(tok));
            tok.clear();
        }
    };
    auto push_seg = [&] {
        push_tok();
        size_t s = 0;
        while (s < seg.size()) {
            auto eq = seg[s].find('=');
            if (eq == std::string::npos || eq == 0 ||
                !(std::isalpha(static_cast<unsigned char>(seg[s][0])) || seg[s][0] == '_'))
                break;
            bool ok = true;
            for (size_t k = 0; k < eq; ++k)
                if (!(std::isalnum(static_cast<unsigned char>(seg[s][k])) || seg[s][k] == '_'))
                    ok = false;
            if (!ok) break;
            ++s;
        }
        if (s < seg.size()) {
            if (s) seg.erase(seg.begin(), seg.begin() + static_cast<std::ptrdiff_t>(s));
            out.segments.push_back(std::move(seg));
        }
        seg.clear();
    };
    for (size_t i = 0; i < cmd.size(); ++i) {
        char c = cmd[i];
        if (esc) { tok.push_back(c); esc = false; continue; }
        if (in_s) { if (c == '\'') in_s = false; else tok.push_back(c); continue; }
        if (in_d) {
            if (c == '\\') esc = true;
            else if (c == '"') in_d = false;
            else tok.push_back(c);
            continue;
        }
        if (c == '\\') { esc = true; continue; }
        if (c == '\'') { in_s = true; continue; }
        if (c == '"') { in_d = true; continue; }
        if (c == ';' || c == '\n') { push_seg(); continue; }
        if (c == '&' && i + 1 < cmd.size() && cmd[i + 1] == '&') { push_seg(); ++i; continue; }
        if (c == '|') {
            if (i + 1 < cmd.size() && cmd[i + 1] == '|') ++i;
            else out.has_pipe = true;
            push_seg();
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) { push_tok(); continue; }
        tok.push_back(c);
    }
    push_seg();
    return out;
}

std::string_view basename_of(std::string_view tok) {
    auto slash = tok.rfind('/');
    return slash == std::string_view::npos ? tok : tok.substr(slash + 1);
}

bool tokens_match_test_runner(const std::vector<std::string>& toks, size_t off = 0) {
    if (off >= toks.size()) return false;
    for (size_t i = off + 1; i < toks.size(); ++i)
        if (toks[i] == "--help" || toks[i] == "--version" || toks[i] == "--dry-run" ||
            toks[i] == "--collect-only")
            return false;
    const auto bin = basename_of(toks[off]);
    for (std::string_view direct :
         {"pytest", "py.test", "ctest", "vitest", "jest", "mocha", "phpunit", "rspec",
          "nosetests", "tox", "nox", "mypy", "flake8", "eslint", "tsc"})
        if (bin == direct) return true;
    if (off + 1 >= toks.size()) return false;
    const auto& a1 = toks[off + 1];
    if (bin == "ruff") return a1 == "check";
    if (bin == "python" || bin == "python3" || bin == "pypy3") {
        if (a1 == "-m" && off + 2 < toks.size())
            return toks[off + 2] == "unittest" || toks[off + 2] == "pytest" ||
                   toks[off + 2] == "py_compile";
        return a1.starts_with("tests/") && a1.ends_with(".py");
    }
    if (bin == "uv" && a1 == "run") return tokens_match_test_runner(toks, off + 2);
    if (bin == "npx") return tokens_match_test_runner(toks, off + 1);
    if (bin == "cargo") return a1 == "test" || a1 == "check" || a1 == "clippy";
    if (bin == "go") return a1 == "test" || a1 == "vet";
    if (bin == "npm" || bin == "pnpm" || bin == "yarn" || bin == "bun") {
        if (a1 == "test" || a1 == "check" || a1 == "lint" || a1 == "typecheck") return true;
        return a1 == "run" && off + 2 < toks.size() &&
               (toks[off + 2] == "test" || toks[off + 2] == "check" ||
                toks[off + 2] == "lint" || toks[off + 2] == "typecheck");
    }
    if (bin == "make") return a1 == "test" || a1 == "check";
    if (bin == "node")
        return a1 == "--test" || a1 == "tools/verify-v1.mjs" || a1 == "npm/test-launcher.mjs";
    if (bin == "sh" || bin == "bash") return a1 == "tools/ctest.sh";
    return false;
}

bool is_test_runner_command(std::string_view cmd, bool* out_piped = nullptr) {
    auto parsed = parse_shell_segments(cmd);
    if (out_piped) *out_piped = parsed.has_pipe;
    return std::any_of(parsed.segments.begin(), parsed.segments.end(),
                       [](const auto& seg) { return tokens_match_test_runner(seg); });
}

bool output_shows_test_failure(std::string_view content) {
    return content.find("FAILED (") != std::string_view::npos ||
           content.find("FAILURES!") != std::string_view::npos ||
           content.find("=== FAILURES ===") != std::string_view::npos ||
           content.find("AssertionError:") != std::string_view::npos ||
           content.find("\nFAIL\t") != std::string_view::npos;
}

bool is_readonly_search_diff_command(std::string_view cmd) {
    auto parsed = parse_shell_segments(cmd);
    if (parsed.segments.empty()) return false;
    bool has_search = false;
    for (const auto& toks : parsed.segments) {
        if (toks.empty()) return false;
        for (const auto& t : toks)
            if (t != "2>&1" && t != "1>&2" && t != "2>/dev/null" &&
                t.find('>') != std::string::npos)
                return false;
        const auto bin = basename_of(toks[0]);
        if (bin == "rg" || bin == "grep" || bin == "egrep" || bin == "fgrep" || bin == "diff") {
            has_search = true;
            continue;
        }
        if (bin == "git" && toks.size() >= 2 &&
            (toks[1] == "grep" ||
             (toks[1] == "diff" &&
              std::any_of(toks.begin() + 2, toks.end(), [](const std::string& f) {
                  return f == "--check" || f == "--quiet" || f == "--exit-code";
              })))) {
            has_search = true;
            continue;
        }
        if (parsed.has_pipe && (bin == "head" || bin == "tail" || bin == "wc" || bin == "sort" ||
                                bin == "uniq" || bin == "cat"))
            continue;
        return false;
    }
    return has_search;
}

bool is_exit_code_1(std::string_view content) {
    return content == "exit 1" || content.starts_with("exit 1\n") ||
           content.starts_with("Process exited with code 1\n") ||
           content.find("\nProcess exited with code 1\n") != std::string_view::npos;
}

bool is_process_exit_error(std::string_view content) {
    return content.starts_with("exit ") ||
           content.starts_with("Process exited with code ") ||
           content.find("\nProcess exited with code ") != std::string_view::npos;
}

bool is_shell_like_tool(std::string_view name) {
    return name == "shell" || name == "exec_command";
}

} // namespace

void TurnOutcomeTracker::record(const std::string& name, const Json& args,
                                const std::string& status, const std::string& id,
                                const Json& details, bool is_plugin, uint64_t response,
                                bool unit_active, bool swarm, WaveOutcome& outcome) {
    auto path = args.is_object() && args.contains("path") ? dump(args.at("path")) : "";
    auto raw_path = args.is_object() && args.contains("path") && args.at("path").is_string()
                        ? args.at("path").get<std::string>()
                        : std::string{};
    auto content = details.value("content", std::string{});
    // Only a retry of the same plugin action or shell command resolves its failure.
    // Don't expose arbitrary arguments in the report; point to the failing call in the log.
    const bool shell_like = is_shell_like_tool(name);
    std::string cmd;
    std::string key;
    if (shell_like) {
        const char* field = (name == "exec_command") ? "cmd" : "command";
        cmd = args.is_object() && args.contains(field) && args.at(field).is_string()
                  ? trim(args.at(field).get<std::string>())
                  : dump(args);
        key = name + " " + one_line(cmd, 80) + " [" + sha256(cmd).substr(0, 12) + "]";
    } else if (name == "apply_patch") {
        key = "apply_patch " + id;
    } else {
        key = name + " " + (is_plugin ? dump(args) : path);
    }
    std::set<std::string> patch_paths;
    if (name == "apply_patch" && details.contains("paths") && details.at("paths").is_array()) {
        for (const auto& item : details.at("paths"))
            if (item.is_string()) patch_paths.insert(item.get<std::string>());
    }
    if (status == "ok") {
        blocked_.erase(key);
        if (!unit_active) {
            if (shell_like) {
                bool piped = false;
                if (is_test_runner_command(cmd, &piped) &&
                    (!piped || !output_shows_test_failure(content))) {
                    for (auto it = blocked_.begin(); it != blocked_.end();) {
                        if (is_shell_like_tool(it->second.tool) && it->second.is_test_runner &&
                            it->second.status == "error")
                            it = blocked_.erase(it);
                        else
                            ++it;
                    }
                }
            } else if (name == "apply_patch") {
                for (auto it = blocked_.begin(); it != blocked_.end();) {
                    if (it->second.tool == "apply_patch" && it->second.status == "error") {
                        for (const auto& p : patch_paths) it->second.paths.erase(p);
                        if (it->second.paths.empty()) {
                            it = blocked_.erase(it);
                            continue;
                        }
                    } else if (it->second.tool == "edit_file" && it->second.status == "error") {
                        bool matched = false;
                        for (const auto& p : patch_paths) {
                            if (it->first == "edit_file " + dump(Json(p))) {
                                matched = true;
                                break;
                            }
                        }
                        if (matched) {
                            it = blocked_.erase(it);
                            continue;
                        }
                    }
                    ++it;
                }
            } else if (name == "edit_file" && !raw_path.empty()) {
                for (auto it = blocked_.begin(); it != blocked_.end();) {
                    if (it->second.tool == "apply_patch" && it->second.status == "error" &&
                        !it->second.paths.empty()) {
                        it->second.paths.erase(raw_path);
                        if (it->second.paths.empty()) {
                            it = blocked_.erase(it);
                            continue;
                        }
                    }
                    ++it;
                }
            }
        }
    } else if (status != "skipped_by_steering" &&
               (is_plugin || status == "denied" || name == "edit_file" ||
                name == "apply_patch" || shell_like)) {
        const bool readonly_search_exit1 =
            !unit_active && shell_like && status == "error" &&
            is_exit_code_1(content) && is_readonly_search_diff_command(cmd);
        if (!readonly_search_exit1) {
            std::string risk =
                is_plugin ? name + " (" + id + "): " + status
                : shell_like
                    ? name + " (" + id + "): " + status + " [" + sha256(cmd).substr(0, 12) + "]"
                : name == "apply_patch" ? "apply_patch (" + id + "): " + status
                                        : key;
            BlockedEntry entry;
            entry.risk = std::move(risk);
            entry.tool = name;
            entry.status = status;
            entry.paths = std::move(patch_paths);
            entry.is_test_runner = !unit_active && shell_like && is_test_runner_command(cmd);
            entry.process_exit =
                !unit_active && shell_like && status == "error" && is_process_exit_error(content);
            entry.step_response = response;
            blocked_[key] = std::move(entry);
        }
    }
    if (!swarm || outcome == WaveOutcome::Succeeded) return;
    if (name == "spawn_unit") {
        auto report = Json::parse(details.value("content", ""), nullptr, false);
        if (!report.is_object() || !report.contains("wave") || !report.contains("reports"))
            return; // Validation or transport errors supply no results to verify.
        const auto& members = report.at("reports");
        auto& pending = unverified_[report.at("wave").get<std::string>()];
        pending.response = response;
        // A successful sibling cannot satisfy /swarm for a partially failed or missing wave.
        if (status == "ok") {
            if (++pending.succeeded == report.value("wave_size", size_t{1}))
                outcome = WaveOutcome::Succeeded;
        } else if (status == "unknown") {
            outcome = WaveOutcome::Incomplete;
        } else if (status == "error" && !members.empty()) {
            if (outcome != WaveOutcome::Incomplete) outcome = WaveOutcome::Failed;
        } else {
            return;
        }
        pending.partial |= std::any_of(members.begin(), members.end(),
                                       [](const Json& row) { return row.value("ok", false); });
    } else if (!unverified_.empty() && status == "ok" &&
               ((name == "read_file" && details.value("read_file", false)) ||
                (name == "shell" && details.value("check_output", false)))) {
        auto wave = unverified_.find(args.value("verify_wave", ""));
        // Older clients verified a single partial wave by inspecting a file.
        if (!args.contains("verify_wave") && name == "read_file" && unverified_.size() == 1 &&
            unverified_.begin()->second.partial)
            wave = unverified_.begin();
        // A check issued alongside dispatch cannot have considered its result.
        if (wave != unverified_.end() && wave->second.response != response) {
            unverified_.erase(wave);
            if (unverified_.empty()) outcome = WaveOutcome::Verified;
        }
    }
}

Json TurnOutcomeTracker::finalize_risks(uint64_t final_response, bool unit_active,
                                        bool changes_empty) {
    if (!unit_active && changes_empty && !blocked_.empty()) {
        const bool diagnostic_only =
            std::all_of(blocked_.begin(), blocked_.end(), [&](const auto& kv) {
                const auto& b = kv.second;
                return is_shell_like_tool(b.tool) && b.status == "error" && b.is_test_runner &&
                       b.process_exit && b.step_response < final_response;
            });
        if (diagnostic_only) blocked_.clear();
    }
    Json risks = Json::array();
    for (const auto& [key, entry] : blocked_) {
        (void)key;
        risks.push_back(entry.risk);
    }
    return risks;
}

} // namespace kilncode
