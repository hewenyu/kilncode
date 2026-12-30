#include "corps/commander.hpp"
#include "core/model_context.hpp"
#include "protocol/protocol.hpp"
#include "tui/terminal.hpp"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <set>
#include <sstream>

namespace kilncode {

void show_levels(const Settings& settings, const std::string& role) {
    if (role != "commander" && role != "executor")
        throw Error("role must be commander or executor");
    if (!settings.configured()) {
        std::cerr << "  请先用 /provider 配置模型。\n";
        return;
    }
    auto m = settings.active(role);
    std::cerr << "  " << role << " · " << m.name << "  ";
    if (!m.reasoning.supported()) std::cerr << "无思考档位";
    for (auto& option : m.reasoning.levels)
        std::cerr << (m.reasoning_level == option.id ? "● " : "○ ") << printable(option.label)
                  << " [" << option.id << "]  ";
    if (m.reasoning.is_fixed()) std::cerr << "锁定";
    std::cerr << "\n";
}

namespace {

ModelWindow default_window(const ProviderSetup& setup, const std::string& id,
                           std::string* source = nullptr) {
    ModelWindow w;
    w.limit = 200000;
    w.ratio = 0.8;
    if (auto it = setup.advertised.find(id); it != setup.advertised.end() && it->second >= 64) {
        w.limit = it->second;
        if (source) *source = "提供商返回";
        return w;
    }
    auto hint = public_context(id);
    if (hint.limit >= 64) {
        w.limit = hint.limit;
        if (source) *source = hint.disputed ? "models.dev · 部署规格有差异，请核对" : "models.dev";
        return w;
    }
    if (source) *source = "默认 200K";
    return w;
}

bool is_valid_key_silent(const std::string& key) {
    if (key.empty()) return false;
    try {
        validate_provider_key(key);
        return true;
    } catch (const Error&) {
        return false;
    }
}

} // namespace

std::string setup_effort_hint(const ReasoningLevelSpec& level) {
    const auto& wire = level.wire;
    if (wire.empty()) return "不附加推理参数";
    if (wire.contains("thinking") && wire.at("thinking").is_object()) {
        const auto& thinking = wire.at("thinking");
        if (thinking.contains("budget_tokens"))
            return "推理预算 " + dump(thinking.at("budget_tokens")) + " tokens";
        if (thinking.contains("type") && thinking.at("type") == "disabled") return "关闭推理";
    }
    for (auto field : {"reasoning", "output_config"}) {
        if (!wire.contains(field) || !wire.at(field).contains("effort")) continue;
        const auto& effort = wire.at(field).at("effort");
        if (effort == "none") return "关闭推理";
        if (effort == "low") return "轻量推理";
        if (effort == "medium") return "平衡速度与推理";
        if (effort == "high") return "深入推理";
        if (effort == "max" || effort == "xhigh") return "更深入推理";
    }
    return "自定义推理参数";
}

// Keep choices local until the last confirmation. The picker returns -1 for
// "back" and -2 for a cancellation of the entire flow.
int setup_pick(const std::string& title, const std::vector<MenuItem>& rows,
               const std::string& value, const Pump& tick, bool current,
               const std::string& highlight, const std::vector<std::string>& preview,
               std::string* filter) {
    auto index = [&](const std::string& id) -> size_t {
        if (id.empty()) return rows.size();
        auto pos = std::find_if(rows.begin(), rows.end(), [&](const auto& item) { return item.value == id; });
        return static_cast<size_t>(pos - rows.begin());
    };
    return pick_option(title, rows, index(value), tick, current, preview, false, index(highlight), filter);
}

int setup_scope(const std::string& title, const Pump& tick, const std::vector<std::string>& preview) {
    return pick_option("应用范围 · " + title,
                       {{"session", "仅本次会话", "不更改启动设置"},
                        {"default", "设为默认", "保存至全局配置"}}, 0, tick, false, preview);
}

std::string setup_percentage(double ratio) {
    std::ostringstream out;
    out << ratio * 100 << '%';
    return out.str();
}

int setup_prompt_window(uint32_t& limit, double& ratio, const Pump& tick, bool at_ratio,
                        const ModelProfile* active, const std::string& label,
                        uint32_t suggested, const std::string& source) {
    const auto target = active ? label + " · " + active->model : label;
    for (;;) {
        const auto value = at_ratio ? setup_percentage(ratio) : format_context(limit);
        std::vector<MenuItem> rows;
        if (at_ratio) {
            for (double preset : {0.7, 0.8, 0.9})
                rows.push_back({setup_percentage(preset), format_compact_threshold(limit, preset),
                                !active && preset == 0.8 ? "建议" : ""});
        } else {
            for (auto size : {"128K", "256K", "512K", "1M"})
                rows.push_back({size, size, ""});
        }
        auto add_custom = [&](const std::string& id, double threshold) {
            if (std::none_of(rows.begin(), rows.end(), [&](const auto& row) { return row.value == id; }))
                rows.push_back({id, at_ratio ? format_compact_threshold(limit, threshold) : id, ""});
        };
        std::string current;
        if (active) {
            current = at_ratio ? setup_percentage(active->compact_ratio) : format_context(active->context_limit);
            add_custom(current, active->compact_ratio);
        }
        if (!active && !at_ratio && suggested) {
            auto id = format_context(suggested);
            add_custom(id, ratio);
            for (auto& item : rows) if (item.value == id) item.description = source;
        }
        add_custom(value, ratio);
        rows.push_back({"", "自定义", at_ratio ? "输入压缩触发百分比" : "输入 token 数"});
        int choice = setup_pick(at_ratio ? "自动压缩比例 · 上下文 " + format_context(limit) + " · " + target
                                         : "上下文窗口 · " + target +
                                           (!active && !suggested ? " · 未知规格，请选择或自定义" : ""),
                                rows, current, tick, true, value, {}, nullptr);
        if (choice < 0) {
            if (choice == -2 || !at_ratio) return choice;
            at_ratio = false;
            continue;
        }
        auto input = rows[choice].value;
        bool back = false;
        for (;;) {
            if (input.empty()) {
                input = read_field(at_ratio ? "输入压缩比例 · 例如 75% 或 0.75" : "输入上下文窗口 · 64 到 16M",
                                   tick, false, {}, &back);
                if (back) break;
                if (input.empty()) return -2;
            }
            if (at_ratio) {
                bool percent = input.ends_with('%');
                if (percent) input.pop_back();
                char* end = nullptr;
                auto number = std::strtod(input.c_str(), &end);
                if (percent || number > 1) number /= 100;
                if (end == input.c_str() + input.size() && number > 0 && number <= 1) {
                    if (!percent || input + "%" != value) ratio = number;
                    break;
                }
                std::cerr << "  请输入大于 0 且不超过 100 的百分比。\n";
            } else {
                uint32_t number = 0, scale = 1;
                if (input.ends_with('K') || input.ends_with('k')) scale = 1000;
                if (input.ends_with('M') || input.ends_with('m')) scale = 1000000;
                if (scale != 1) input.pop_back();
                auto [end, status] = std::from_chars(input.data(), input.data() + input.size(), number);
                if (status == std::errc{} && end == input.data() + input.size() &&
                    number <= 16000000 / scale && number * scale >= 64) {
                    limit = number * scale;
                    break;
                }
                std::cerr << "  请输入 64 到 16M 之间的整数，可用 K 或 M。\n";
            }
            input.clear();
        }
        if (back) continue;
        if (at_ratio) return 0;
        at_ratio = true;
    }
}

std::string setup_window_summary(const ModelWindow& w) {
    return format_context(w.limit) + " · 压缩阈值 " + format_compact_threshold(w.limit, w.ratio);
}

void setup_ensure_window(ProviderSetup& setup, const std::string& id) {
    if (id.empty() || setup.windows.contains(id)) return;
    setup.windows.emplace(id, default_window(setup, id));
}

int setup_new_window(ProviderSetup& setup, const std::string& id, const std::string& label,
                     const Pump& tick, bool at_ratio) {
    setup_ensure_window(setup, id);
    auto hint = public_context(id);
    std::string source = hint.disputed ? "models.dev · 部署规格有差异，请核对" : "models.dev";
    if (auto it = setup.advertised.find(id); it != setup.advertised.end() && it->second >= 64) {
        hint.limit = it->second;
        source = "提供商返回";
    }
    auto& w = setup.windows.at(id);
    return setup_prompt_window(w.limit, w.ratio, tick, at_ratio, nullptr, label + " · " + id,
                               hint.limit, source);
}

bool setup_valid_key(const std::string& key) {
    if (key.empty()) return true;
    try {
        validate_provider_key(key);
        return true;
    } catch (const Error& e) {
        std::cerr << "  " << e.what() << "\n";
        return false;
    }
}

std::pair<std::string, std::string> setup_detect_key_env(const std::string& base_url,
                                                         const std::string& protocol) {
    auto check = [](const char* name) -> std::pair<std::string, std::string> {
        const char* raw = std::getenv(name);
        if (!raw || !*raw) return {};
        std::string val(raw);
        if (!is_valid_key_silent(val)) return {};
        return {name, std::move(val)};
    };
    if (base_url == "https://api.openai.com/v1" && protocol == "responses")
        return check("OPENAI_API_KEY");
    if (base_url == "https://api.anthropic.com" && protocol == "messages") {
        if (auto found = check("ANTHROPIC_API_KEY"); !found.first.empty()) return found;
        return check("ANTHROPIC_AUTH_TOKEN");
    }
    return {};
}

void setup_update_key(Settings& cfg, const ModelProfile& profile, const Pump& tick) {
    if (profile.auth.kind != "api_key" && profile.auth.kind != "none")
        throw Error("当前配置不使用 API 密钥。");
    const auto target = api_key_endpoint(profile.base_url, profile.protocol, profile.auth);
    std::cerr << "  " << profile.provider << " · " << printable(profile.model) << "\n"
              << "  请求地址  " << printable(cfg.clean(target)) << "\n"
              << "  " << cfg.routing().at("commander").value("auth_source", "")
              << " · 更新后下次请求生效。\n";
    auto check = [&] {
        if (cfg.commander != profile.name) throw Error("配置已变更，请重新选择提供商。");
    };
    for (;;) {
        auto key = read_field("输入 API 密钥 · 隐藏输入", tick, true);
        if (key.empty()) return;
        check();
        if (!setup_valid_key(key)) continue;
        int choice = pick_option("密钥保存方式 · " + profile.provider,
                                 {{"session", "仅本次会话", "不写入磁盘"},
                                  {"save", "保存到本机", "明文保存密钥 · 仅本人可读写 · config.yaml"}},
                                 0, tick, false);
        if (choice == -2) return;
        if (choice < 0) continue;
        check();
        cfg.update_provider_key(profile, key, choice == 1);
        std::cerr << "  " << (choice ? "已保存" : "本次会话已设置") << " " << profile.provider
                  << " 的 API 密钥 · 下次请求时使用。\n";
        return;
    }
}

void setup_pick_window_route(Settings& cfg, const std::string& target_role, const Pump& tick,
                             const std::function<void()>& refresh_choices) {
    const auto lead = cfg.commander, worker = cfg.executor;
    const bool shared = lead == worker;
    std::vector<MenuItem> choices;
    std::set<std::string> seen;
    auto offer = [&](const std::string& id, const std::string& label) {
        if (!seen.insert(id).second) return;
        const auto& m = cfg.profiles.at(id);
        const auto detail = label == m.model ? "" : m.model + " · ";
        choices.push_back({id, label, detail + format_context(m.context_limit) +
                           " · " + setup_percentage(m.compact_ratio) + " · " + m.provider});
    };
    offer(lead, shared ? "主力与执行共用" : "主力模型");
    offer(worker, "执行模型");
    for (auto role : {"commander", "executor"})
        for (const auto& item : cfg.choices(role)) {
            auto id = item.at("profile").get<std::string>();
            offer(id, cfg.profiles.at(id).model);
        }
    const bool choose = target_role.empty() && choices.size() > 1;
    auto id = target_role == "executor" ? worker : lead;
    std::string query;
    for (;;) {
        if (choose) {
            int pos = setup_pick("选择要调整的角色或模型", choices, id, tick, false, {}, {}, &query);
            if (pos < 0) return;
            id = choices[pos].value;
        }
        const auto before = cfg.profiles.at(id);
        std::string label = id == lead ? (shared ? "主力与执行共用" : "主力模型") :
                            id == worker ? "执行模型" : before.provider;
        auto limit = before.context_limit;
        auto ratio = before.compact_ratio;
        bool at_ratio = false;
        for (;;) {
            int result = setup_prompt_window(limit, ratio, tick, at_ratio, &before, label, 0, {});
            if (result == -2 || (result < 0 && !choose)) return;
            if (result < 0) break;
            auto summary = format_context(limit) + " · 压缩阈值 " + format_compact_threshold(limit, ratio);
            int choice = setup_scope(label, tick, {"  " + before.model, "  " + summary});
            if (choice == -2) return;
            if (choice < 0) {
                at_ratio = true;
                continue;
            }
            if (lead != cfg.commander || worker != cfg.executor)
                throw Error("角色或窗口共用状态已变更，请重新选择。");
            cfg.set_context(before.name, limit, ratio, choice == 1);
            refresh_choices();
            std::cerr << "  " << label << " " << before.model << " · " << summary
                      << (choice ? " · 已设为默认\n" : " · 仅本次会话\n");
            return;
        }
    }
}

} // namespace kilncode
