#pragma once

#include "core/types.hpp"
#include "tui/screen.hpp"
#include <cctype>

namespace kilncode {
// One foreground turn. Only display known command names, never arbitrary arguments or output.
class TurnDelivery {
    std::vector<std::string> checks_;
    size_t failures_ = 0;
    bool checked_since_edit_ = false;

    static std::string_view strip_env_prefix(std::string_view seg) {
        while (!seg.empty()) {
            while (!seg.empty() && (seg.front() == ' ' || seg.front() == '\t')) seg.remove_prefix(1);
            auto sp = seg.find_first_of(" \t");
            auto tok = sp == seg.npos ? seg : seg.substr(0, sp);
            auto eq = tok.find('=');
            if (eq == tok.npos || eq == 0) break;
            auto key = tok.substr(0, eq);
            bool valid = (std::isalpha(static_cast<unsigned char>(key[0])) || key[0] == '_');
            for (char c : key)
                if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) valid = false;
            if (!valid) break;
            seg = sp == seg.npos ? std::string_view{} : seg.substr(sp + 1);
        }
        while (!seg.empty() && (seg.front() == ' ' || seg.front() == '\t')) seg.remove_prefix(1);
        return seg;
    }

    static std::string single_check_name(std::string_view command) {
        command = strip_env_prefix(command);
        if (command.empty()) return {};
        for (auto option : {" --help", " --version", " --dry-run", " --collect-only"})
            if (command.find(option) != command.npos) return {};
        for (std::string_view name :
             {"test", "ctest", "cmake --build", "git diff --check", "make test", "make check",
              "pytest", "python -m pytest", "python3 -m pytest", "uv run pytest",
              "python -m unittest", "python3 -m unittest", "python -m py_compile",
              "python3 -m py_compile", "ruff check", "mypy", "cargo test", "cargo check",
              "cargo clippy", "go test", "go vet", "npm test", "npm run test",
              "npm run typecheck", "npm run lint", "npm run build", "pnpm test", "yarn test",
              "bun test", "node --test", "sh tools/ctest.sh", "bash tools/ctest.sh"})
            if (command.starts_with(name) &&
                (command.size() == name.size() || command[name.size()] == ' '))
                return std::string(name);
        for (std::string_view prefix : {"python3 tests/", "python tests/"})
            if (command.starts_with(prefix) &&
                command.substr(0, command.find(' ', prefix.size())).ends_with(".py"))
                return std::string(prefix) + "…";
        return {};
    }

    static bool is_safe_cd(std::string_view seg) {
        seg = strip_env_prefix(seg);
        return seg.starts_with("cd ") && seg.size() > 3;
    }

    static std::string check_name(const std::string& command) {
        // Reject exit-masking operators (||, |, ;), subshells, and redirections.
        if (command.find_first_of(";|`\r\n$()<>") != command.npos) return {};
        // Allow only "&&" chaining; reject single "&" backgrounding or "&&&".
        std::vector<std::string_view> segments;
        std::string_view rest(command);
        while (!rest.empty()) {
            auto amp = rest.find('&');
            if (amp == rest.npos) {
                segments.push_back(rest);
                break;
            }
            if (amp + 1 >= rest.size() || rest[amp + 1] != '&' ||
                (amp + 2 < rest.size() && rest[amp + 2] == '&'))
                return {};
            segments.push_back(rest.substr(0, amp));
            rest.remove_prefix(amp + 2);
        }
        if (segments.empty()) return {};
        std::vector<std::string> labels;
        for (auto seg : segments) {
            while (!seg.empty() && (seg.front() == ' ' || seg.front() == '\t')) seg.remove_prefix(1);
            while (!seg.empty() && (seg.back() == ' ' || seg.back() == '\t')) seg.remove_suffix(1);
            if (seg.empty()) return {};
            if (auto label = single_check_name(seg); !label.empty()) {
                labels.push_back(std::move(label));
            } else if (is_safe_cd(seg) && labels.empty()) {
                continue;
            } else {
                return {};
            }
        }
        if (labels.empty()) return {};
        std::string out = labels.front();
        for (size_t i = 1; i < labels.size(); ++i) out += " && " + labels[i];
        return out;
    }

  public:
    void record(const std::string& name, const Json& args, const std::string& status,
                const Json& details) {
        const bool changed = details.value("changed", false);
        if (changed) checked_since_edit_ = false;
        if (name != "shell" || !args.contains("command") || !args.at("command").is_string()) return;
        auto label = check_name(trim(args.at("command").get_ref<const std::string&>()));
        if (label.empty()) return;
        // Validation errors and denied calls have no process result.
        if (status != "ok") {
            const auto& output = details.at("content").get_ref<const std::string&>();
            if (status != "error" || !(output.starts_with("exit ") || output.starts_with("signal ") ||
                                       output.starts_with("process timed out")))
                return;
            ++failures_;
        } else if (!changed) {
            checked_since_edit_ = true;
        }
        checks_.push_back(label + (status == "ok" ? " 成功" : " 失败"));
    }

    std::string render(const Settings& cfg, const std::set<std::string>& changes,
                       const std::string& cache_rate) const {
        if (changes.empty() && checks_.empty()) return {};
        std::string out = "\n  本轮交付 · 末次主力请求缓存 ";
        out += cache_rate.empty() ? "--" : cache_rate;
        if (!changes.empty()) {
            out += "\n    变更 " + std::to_string(changes.size()) + " 个文件";
            size_t shown = 0;
            for (const auto& path : changes) {
                if (shown == 3) {
                    out += " 等";
                    break;
                }
                out += (shown++ ? "、" : "  ") + line(cfg.clean(path), 40);
            }
        }
        if (checks_.empty()) {
            out += "\n    未验证 · 未识别到主力验证命令";
        } else {
            out += "\n    主力验证命令  ";
            const size_t start = checks_.size() > 3 ? checks_.size() - 3 : 0;
            if (start)
                out += "共 " + std::to_string(checks_.size()) + " 次，失败 " +
                       std::to_string(failures_) + " 次 · 最近 ";
            for (size_t i = start; i < checks_.size(); ++i)
                out += (i == start ? "" : " · ") + checks_[i];
            if (!checked_since_edit_ && !changes.empty())
                out += "\n    未验证 · 最近改动后没有成功的验证命令";
        }
        return out + "\n";
    }
};
} // namespace kilncode
