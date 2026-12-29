#pragma once

#include "core/types.hpp"
#include "tui/screen.hpp"

namespace kilncode {
// One foreground turn. Only display known command names, never arbitrary arguments or output.
class TurnDelivery {
    std::vector<std::string> checks_;
    size_t failures_ = 0;
    bool checked_since_edit_ = false;

    static std::string check_name(const std::string& command) {
        // A compound command's exit status cannot be assigned to an individual check.
        if (command.find_first_of(";&|\r\n`$()<>") != command.npos) return {};
        for (auto option : {" --help", " --version", " --dry-run", " --collect-only"})
            if (command.find(option) != command.npos) return {};
        for (std::string_view name :
             {"test", "ctest", "cmake --build", "git diff --check", "make test", "make check",
              "pytest", "python -m pytest", "python3 -m pytest", "python -m unittest",
              "python3 -m unittest", "python -m py_compile", "python3 -m py_compile",
              "cargo test", "cargo check", "go test", "go vet", "npm test", "npm run test",
              "npm run lint", "npm run build", "pnpm test", "yarn test", "node --test"})
            if (command.starts_with(name) &&
                (command.size() == name.size() || command[name.size()] == ' '))
                return std::string(name);
        for (std::string_view prefix : {"python3 tests/", "python tests/"})
            if (command.starts_with(prefix) &&
                std::string_view(command).substr(0, command.find(' ', prefix.size())).ends_with(".py"))
                return std::string(prefix) + "…";
        return {};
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
