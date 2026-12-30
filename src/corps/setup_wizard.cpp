#include "corps/commander.hpp"
#include "core/model_context.hpp"
#include "protocol/protocol.hpp"
#include "tui/screen.hpp"
#include "tui/terminal.hpp"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iostream>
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

std::string effort_hint(const ReasoningLevelSpec& level) {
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
int pick(const std::string& title, const std::vector<MenuItem>& rows,
         const std::string& value, const Pump& tick, bool current = true,
         const std::string& highlight = {}, const std::vector<std::string>& preview = {},
         std::string* filter = nullptr) {
    auto index = [&](const std::string& id) -> size_t {
        if (id.empty()) return rows.size();
        auto pos = std::find_if(rows.begin(), rows.end(), [&](const auto& item) { return item.value == id; });
        return static_cast<size_t>(pos - rows.begin());
    };
    return pick_option(title, rows, index(value), tick, current, preview, false, index(highlight), filter);
}

int scope(const std::string& title, const Pump& tick, const std::vector<std::string>& preview = {}) {
    return pick_option("应用范围 · " + title,
                       {{"session", "仅本次会话", "不更改启动设置"},
                        {"default", "设为默认", "保存至全局配置"}}, 0, tick, false, preview);
}

std::string percentage(double ratio) {
    std::ostringstream out;
    out << ratio * 100 << '%';
    return out.str();
}

int prompt_window(uint32_t& limit, double& ratio, const Pump& tick, bool at_ratio,
                  const ModelProfile* active, const std::string& label,
                  uint32_t suggested = 0, const std::string& source = {}) {
    const auto target = active ? label + " · " + active->model : label;
    for (;;) {
        const auto value = at_ratio ? percentage(ratio) : format_context(limit);
        std::vector<MenuItem> rows;
        if (at_ratio) {
            for (double preset : {0.7, 0.8, 0.9})
                rows.push_back({percentage(preset), format_compact_threshold(limit, preset),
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
            current = at_ratio ? percentage(active->compact_ratio) : format_context(active->context_limit);
            add_custom(current, active->compact_ratio);
        }
        if (!active && !at_ratio && suggested) {
            auto id = format_context(suggested);
            add_custom(id, ratio);
            for (auto& item : rows) if (item.value == id) item.description = source;
        }
        add_custom(value, ratio);
        rows.push_back({"", "自定义", at_ratio ? "输入压缩触发百分比" : "输入 token 数"});
        int choice = pick(at_ratio ? "自动压缩比例 · 上下文 " + format_context(limit) + " · " + target
                                   : "上下文窗口 · " + target +
                                     (!active && !suggested ? " · 未知规格，请选择或自定义" : ""),
                          rows, current, tick, true, value);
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

std::string window_summary(const ModelWindow& w) {
    return format_context(w.limit) + " · 压缩阈值 " + format_compact_threshold(w.limit, w.ratio);
}

int new_window(ProviderSetup& setup, const std::string& id, const std::string& label,
               const Pump& tick, bool at_ratio) {
    auto hint = public_context(id);
    std::string source = hint.disputed ? "models.dev · 部署规格有差异，请核对" : "models.dev";
    if (setup.advertised.contains(id)) {
        hint.limit = setup.advertised.at(id);
        source = "提供商返回";
    }
    auto [it, fresh] = setup.windows.try_emplace(id);
    auto& w = it->second;
    if (fresh && hint.limit) w.limit = hint.limit;
    return prompt_window(w.limit, w.ratio, tick, at_ratio, nullptr, label + " · " + id,
                         hint.limit, source);
}

bool valid_key(const std::string& key) {
    if (key.empty()) return true;
    try {
        validate_provider_key(key);
        return true;
    } catch (const Error& e) {
        std::cerr << "  " << e.what() << "\n";
        return false;
    }
}

void update_key(Settings& cfg, const ModelProfile& profile, const Pump& tick) {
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
        if (!valid_key(key)) continue;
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

std::optional<ProviderSetup> prompt_provider(const Pump& tick) {
    ProviderSetup setup;
    enum class Step { Address, Key, Model, Manual, Effort, Executor, Limits, WorkerLimits, Confirm };
    Step step = Step::Address;
    using Stage = SessionScreen::Setup;
    struct Guide {
        SessionScreen* view = SessionScreen::current();
        ~Guide() { if (view) view->setup = Stage::None; }
    } guide;
    std::string main_filter, worker_filter;
    bool separate = false, worker = false, back_to_ratio = false;
    const std::vector<MenuItem> protocols = {{"responses", "OpenAI Responses", "/responses"},
                                             {"messages", "Anthropic Messages", "/messages"}};
    const std::vector<MenuItem> levels = {{"auto", "auto", "由提供商决定，不附加推理参数"},
                                         {"low", "low", "轻量推理"},
                                         {"medium", "medium", "平衡速度与推理"},
                                         {"high", "high", "深入推理"}};
    for (;;) {
        if (guide.view) {
            guide.view->setup = step == Step::Address || step == Step::Key ? Stage::Service
                              : step == Step::Limits || step == Step::WorkerLimits ? Stage::Limits
                              : step == Step::Confirm ? Stage::Confirm
                              : step == Step::Executor || worker ? Stage::Worker : Stage::Main;
        }
        const bool distinct = separate && setup.model != setup.executor_model;
        auto& model = worker ? setup.executor_model : setup.model;
        auto& effort = worker ? setup.executor_effort : setup.effort;
        const std::string role = worker ? "执行模型" : "主力模型";
        bool back = false;
        if (step == Step::Address) {
            auto url = read_field("Base URL · 输入提供商地址（含 API 路径）", tick, false, setup.base_url);
            if (url.empty()) return std::nullopt;
            try {
                validate_base_url(url);
            } catch (const Error&) {
                std::cerr << "  请用 HTTPS 或本机 HTTP 地址，不含账号和查询参数。\n";
                continue;
            }
            if (url != setup.base_url) {
                setup = ProviderSetup{};
                setup.base_url = url;
                separate = false;
            }
            step = Step::Key;
        } else if (step == Step::Key) {
            bool submitted = false;
            setup.key = read_field("输入 API 密钥 · 隐藏输入，可留空", tick, true, {}, &back,
                                   {"  " + setup.base_url, "  回车后向该地址请求模型列表"}, &submitted);
            if (back) {
                step = Step::Address;
                continue;
            }
            if (!submitted) return std::nullopt;
            if (!valid_key(setup.key)) continue;
            std::cerr << "  正在获取模型列表…" << std::flush;
            bool rejected = false;
            main_filter.clear();
            worker_filter.clear();
            setup.windows.clear();
            try {
                setup.models = discover_models(
                    setup.base_url, setup.key, tick, setup.advertised,
                    setup.protocol == "messages" ? ProtocolKind::AnthropicMessages
                                                 : ProtocolKind::OpenAIResponses);
            } catch (const Cancelled&) {
                std::cerr << "\r\033[K";
                throw;
            } catch (const Error& e) {
                setup.models.clear();
                const std::string_view reason = e.what();
                rejected = reason.find("HTTP 401") != reason.npos || reason.find("HTTP 403") != reason.npos;
            }
            std::cerr << "\r\033[K";
            if (rejected) {
                int action = pick_option("模型列表访问被拒绝 · 检查地址与 API 密钥",
                                         {{"retry", "重新输入密钥", ""},
                                          {"manual", "手动输入模型 ID", "跳过获取列表"}},
                                         0, tick, false);
                if (action == -2) return std::nullopt;
                if (action <= 0) continue;
            }
            if (setup.models.empty()) std::cerr << "  未获取到模型列表。可手动填写，Esc 返回修改密钥。\n";
            step = Step::Model;
        } else if (step == Step::Model) {
            if (setup.models.empty()) {
                step = Step::Manual;
                continue;
            }
            std::vector<MenuItem> rows;
            for (const auto& id : setup.models) rows.push_back({id, id, ""});
            rows.push_back({"", "手动输入模型 ID", ""});
            int pos = pick("选择模型 · " + role, rows, model, tick, false, {},
                           {"  仅保存你选择的模型 · 空格分隔多个关键词"},
                           worker ? &worker_filter : &main_filter);
            if (pos == -2) return std::nullopt;
            if (pos < 0) step = worker ? Step::Executor : Step::Key;
            else if (rows[pos].value.empty()) step = Step::Manual;
            else {
                model = rows[pos].value;
                step = Step::Effort;
            }
        } else if (step == Step::Manual) {
            auto id = read_field("手动输入模型 ID · " + role, tick, false, model, &back);
            if (back) {
                step = !setup.models.empty() ? Step::Model : worker ? Step::Executor : Step::Key;
                continue;
            }
            if (id.empty()) return std::nullopt;
            if (!valid_provider_model(id) || (!setup.key.empty() && id.find(setup.key) != id.npos)) {
                std::cerr << "  无效的模型 ID，请输入不超过 512 字节的模型名。\n";
                continue;
            }
            model = id;
            step = Step::Effort;
        } else if (step == Step::Effort) {
            if (setup.protocol == "messages") effort = "auto";
            else {
                int pos = pick("选择推理强度 · " + model, levels, effort, tick, false);
                if (pos == -2) return std::nullopt;
                if (pos < 0) {
                    step = Step::Model;
                    continue;
                }
                effort = levels[pos].value;
            }
            step = worker ? Step::Limits : Step::Executor;
        } else if (step == Step::Executor) {
            worker = false;
            int pos = pick_option("执行模型 · 并行任务使用",
                                  {{"same", "跟随主力", setup.model + " · " + setup.effort},
                                   {"separate", "单独选择", "独立设置模型和推理强度"}},
                                  separate ? 1 : 0, tick, false);
            if (pos == -2) return std::nullopt;
            if (pos < 0) step = setup.protocol == "messages" ? Step::Model : Step::Effort;
            else {
                worker = separate = pos == 1;
                if (!separate) {
                    setup.executor_model.clear();
                    setup.executor_effort.clear();
                }
                step = separate ? Step::Model : Step::Limits;
            }
        } else if (step == Step::Limits || step == Step::WorkerLimits) {
            bool second = step == Step::WorkerLimits;
            auto label = second ? "执行模型" : distinct ? "主力模型" : "主力与执行共用";
            int choice = new_window(setup, second ? setup.executor_model : setup.model,
                                    label, tick, back_to_ratio);
            back_to_ratio = false;
            if (choice == -2) return std::nullopt;
            if (choice < 0 && second) {
                step = Step::Limits;
                back_to_ratio = true;
            } else if (choice < 0) {
                step = !separate ? Step::Executor : setup.protocol == "messages" ? Step::Model : Step::Effort;
            } else step = !second && distinct ? Step::WorkerLimits : Step::Confirm;
        } else {
            auto main = setup.model + " · " + setup.effort;
            auto executor = separate ? setup.executor_model + " · " + setup.executor_effort : main;
            std::vector<std::string> preview = {
                "  " + setup.base_url + " · " + setup.protocol, "  主力  " + main};
            if (distinct) preview.push_back("  " + window_summary(setup.windows.at(setup.model)));
            preview.push_back("  执行  " + executor);
            preview.push_back("  " + window_summary(setup.windows.at(distinct ? setup.executor_model : setup.model)));
            std::vector<MenuItem> actions = {
                {"save", "保存并使用", setup.key.empty() ? "无 API 密钥" : "明文保存密钥 · 仅本人可读写 · config.yaml"}};
            if (!setup.key.empty()) actions.push_back({"session", "仅本次密钥", "保存配置，密钥不写入磁盘"});
            actions.push_back({"protocol", "切换协议", "Responses 或 Messages"});
            actions.push_back({"edit", "返回修改", "从 Base URL 开始"});
            actions.push_back({"cancel", "取消", "不保存配置"});
            int pos = pick_option("确认提供商", actions, 0, tick, false, preview);
            if (pos == -2 || (pos >= 0 && actions[pos].value == "cancel")) return std::nullopt;
            if (pos < 0) {
                step = distinct ? Step::WorkerLimits : Step::Limits;
                back_to_ratio = true;
            } else if (actions[pos].value == "edit") {
                worker = false;
                step = Step::Address;
            } else if (actions[pos].value == "protocol") {
                int protocol = pick("选择 API 协议", protocols, setup.protocol, tick);
                if (protocol == -2) return std::nullopt;
                if (protocol < 0) continue;
                setup.protocol = protocols[protocol].value;
                if (setup.protocol == "messages") {
                    setup.effort = "auto";
                    if (separate) setup.executor_effort = "auto";
                }
            } else {
                setup.remember_key = actions[pos].value == "save";
                return setup;
            }
        }
    }
}
} // namespace

void Corps::pick_route(const std::string& command, const std::string& target_role) {
    auto tick = [this] {
        pulse();
        if (stop_ || terminating) throw Cancelled("interrupted");
    };
    auto protocol = [](const ModelProfile& m) {
        return m.protocol == ProtocolKind::AnthropicMessages ? "Messages" : "Responses";
    };
    auto refresh_choices = [&] {
        for (const auto* role : {"commander", "executor"})
            meta_["candidates"][role] = cfg_.choices(role);
        refresh();
    };
    auto apply = [&](const std::string& role, const std::string& name, const std::string& effort) {
        Json req = {{"op", "switch_model"}, {"role", role}, {"profile", name}};
        if (!effort.empty()) req["reasoning_level"] = effort;
        switch_route(req, false);
    };
    auto configure = [&] {
        const bool first = !cfg_.configured();
        const auto before = first ? Json{} : cfg_.routing();
        auto setup = prompt_provider(tick);
        if (!setup) return;
        if (!first && cfg_.routing() != before) throw Error("配置已变更，请重新选择提供商。");
        const auto name = cfg_.save_provider(*setup);
        refresh_choices();
        if (cfg_.project_pins("commander") || cfg_.project_pins("executor")) {
            std::cerr << "  已保存至全局配置。当前项目限制了候选模型，保留原有选择。\n";
            return;
        }
        const auto& provider = cfg_.profiles.at(name).provider;
        if (!first) {
            const auto executor = setup->executor_model.empty() ? name :
                cfg_.resolve_model("executor", provider, setup->executor_model);
            const auto& effort = setup->executor_effort.empty() ? setup->effort : setup->executor_effort;
            const bool messages = setup->protocol == "messages";
            apply("commander", name, messages ? "" : setup->effort);
            apply("executor", executor, messages ? "" : effort);
        }
        auto describe = [&](const std::string& role) {
            const auto model = cfg_.active(role);
            return model.model + (model.reasoning_level ? " · " + *model.reasoning_level : "");
        };
        std::cerr << "  已保存并使用 " << provider << (first ? " · 已设为默认" : " · 仅本次会话")
                  << " · 下次请求生效\n  主力 " << describe("commander")
                  << "   执行 " << describe("executor") << "\n";
    };
    if (!cfg_.configured()) return configure();
    auto check = [&](const std::string& role, const ModelProfile& before) {
        auto now = cfg_.active(role);
        if (now.name != before.name || now.reasoning_level != before.reasoning_level)
            throw Error("选择期间模型或推理强度已变更，请重新选择。");
    };
    if (command == "/window") {
        const auto lead = cfg_.commander, worker = cfg_.executor;
        const bool shared = lead == worker;
        std::vector<MenuItem> choices;
        std::set<std::string> seen;
        auto offer = [&](const std::string& id, const std::string& label) {
            if (!seen.insert(id).second) return;
            const auto& m = cfg_.profiles.at(id);
            const auto detail = label == m.model ? "" : m.model + " · ";
            choices.push_back({id, label, detail + format_context(m.context_limit) +
                               " · " + percentage(m.compact_ratio) + " · " + m.provider});
        };
        offer(lead, shared ? "主力与执行共用" : "主力模型");
        offer(worker, "执行模型");
        for (auto role : {"commander", "executor"})
            for (const auto& item : cfg_.choices(role)) {
                auto id = item.at("profile").get<std::string>();
                offer(id, cfg_.profiles.at(id).model);
            }
        const bool choose = target_role.empty() && choices.size() > 1;
        auto id = target_role == "executor" ? worker : lead;
        std::string query;
        for (;;) {
            if (choose) {
                int pos = pick("选择要调整的角色或模型", choices, id, tick, false, {}, {}, &query);
                if (pos < 0) return;
                id = choices[pos].value;
            }
            const auto before = cfg_.profiles.at(id);
            std::string label = id == lead ? (shared ? "主力与执行共用" : "主力模型") :
                                id == worker ? "执行模型" : before.provider;
            auto limit = before.context_limit;
            auto ratio = before.compact_ratio;
            bool at_ratio = false;
            for (;;) {
                int result = prompt_window(limit, ratio, tick, at_ratio, &before, label);
                if (result == -2 || (result < 0 && !choose)) return;
                if (result < 0) break;
                auto summary = format_context(limit) + " · 压缩阈值 " + format_compact_threshold(limit, ratio);
                int choice = scope(label, tick, {"  " + before.model, "  " + summary});
                if (choice == -2) return;
                if (choice < 0) {
                    at_ratio = true;
                    continue;
                }
                if (lead != cfg_.commander || worker != cfg_.executor)
                    throw Error("角色或窗口共用状态已变更，请重新选择。");
                cfg_.set_context(before.name, limit, ratio, choice == 1);
                refresh_choices();
                std::cerr << "  " << label << " " << before.model << " · " << summary
                          << (choice ? " · 已设为默认\n" : " · 仅本次会话\n");
                return;
            }
        }
    }

    enum class Step { Role, Provider, Model, Effort, Scope };
    const Step first = command == "/provider" ? Step::Provider
                       : command == "/model" ? Step::Role : Step::Effort;
    auto step = first;
    std::string role = "commander", provider, name, level, model_filter;
    auto before = cfg_.active(role);
    for (;;) {
        std::vector<MenuItem> rows;
        if (step == Step::Role) {
            for (const auto* id : {"commander", "executor"}) {
                auto active = cfg_.active(id);
                rows.push_back({id, rows.empty() ? "主力模型" : "执行模型",
                                active.model + " · " + active.reasoning_level.value_or("-")});
            }
            int choice = pick("选择角色", rows, role, tick, false);
            if (choice < 0) return;
            model_filter.clear();
            if (role != rows[choice].value) {
                name.clear();
                level.clear();
            }
            role = rows[choice].value;
            before = cfg_.active(role);
            step = Step::Model;
        } else if (step == Step::Provider) {
            std::set<std::string> seen;
            for (const auto& item : cfg_.choices(role)) {
                auto id = item.at("provider").get<std::string>();
                if (!seen.insert(id).second) continue;
                const auto& m = cfg_.profiles.at(item.at("profile").get<std::string>());
                auto address = m.base_url.substr(0, m.base_url.find_first_of("?#"));
                if (address.find('@') != address.npos) address.clear();
                rows.push_back({id, id, printable(cfg_.clean(address)) + " · " + protocol(m)});
            }
            rows.push_back({"+", "+ 新增 API 提供商", "自定义地址与密钥"});
            rows.push_back({"*", "更新 API 密钥", before.provider});
            const bool missing = !cfg_.missing_key(before).empty();
            int choice = pick("选择 API 提供商", rows, before.provider, tick, true,
                              provider.empty() && missing ? "*" : provider);
            if (choice < 0) return;
            model_filter.clear();
            provider = rows[choice].value;
            if (provider == "+") return configure();
            if (provider == "*") {
                check(role, before);
                update_key(cfg_, before, tick);
                refresh_choices();
                return;
            }
            step = Step::Model;
        } else if (step == Step::Model) {
            for (const auto& item : cfg_.choices(role)) {
                if (!provider.empty() && item.at("provider") != provider) continue;
                auto id = item.at("profile").get<std::string>();
                const auto& m = cfg_.profiles.at(id);
                const auto effort = !m.reasoning.supported() ? "无推理档位" :
                                    m.reasoning.is_fixed() ? "固定 " + m.reasoning.default_level :
                                    std::to_string(m.reasoning.levels.size()) + " 档推理";
                const bool custom = cfg_.custom_providers.contains(m.provider);
                const auto label = m.model == id || custom ? m.model : m.model + " · " + id;
                const auto alias = custom && m.model != id ? " · " + id : "";
                const auto source = m.provider == id ? "" : m.provider + " · ";
                const auto startup = cfg_.data.at("roles").at(role).at("default") == id;
                rows.push_back({id, label, (startup ? "启动默认 · " : "") + source + effort +
                                           " · 上下文 " + format_context(m.context_limit) + " · " + protocol(m) + alias});
            }
            // Keep /model local and immediate. Network access is an explicit
            // action under an existing custom provider, never a side effect of browsing.
            std::vector<std::string> hint;
            if (!provider.empty() && cfg_.custom_providers.contains(provider)) {
                hint.emplace_back("  输入「刷新」或「手动」管理模型");
                rows.push_back({"!", "刷新模型列表", "向该服务查询新模型"});
                rows.push_back({"+", "手动添加模型", "输入模型 ID"});
            } else if (provider.empty() && !cfg_.custom_providers.empty()) {
                hint.emplace_back("  已配置模型 · 空格组合筛选 · /provider 添加模型");
            }
            std::string title = role == "executor" ? "选择模型 · 执行模型" : "选择模型 · 主力模型";
            if (!provider.empty()) title += " · " + provider;
            int choice = pick(title, rows, before.name, tick, true, name, hint, &model_filter);
            if (choice == -2) return;
            if (choice < 0) {
                step = first;
                continue;
            }
            if (rows[choice].value == "!" || rows[choice].value == "+") {
                const auto source = cfg_.select(role, cfg_.resolve_model(role, provider, ""));
                model_filter.clear();
                ProviderSetup setup;
                auto& additions = setup.models;
                const bool manual = rows[choice].value == "+";
                if (manual) {
                    auto id = read_field("手动添加模型 ID · " + provider, tick);
                    if (id.empty()) continue;
                    if (!valid_provider_model(id) || cfg_.clean(id) != id) {
                        std::cerr << "  无效的模型 ID。\n";
                        continue;
                    }
                    additions.push_back(id);
                } else {
                    if (!cfg_.missing_key(source).empty()) {
                        std::cerr << "  请先用 /provider 更新 API 密钥。\n";
                        continue;
                    }
                    std::cerr << "  正在获取模型列表…" << std::flush;
                    try {
                        additions = discover_models(source.base_url, cfg_.catalog_key(source), tick,
                                                    setup.advertised, source.protocol,
                                                    source.auth.primary_env);
                    } catch (const Cancelled&) {
                        std::cerr << "\r\033[K";
                        throw;
                    } catch (const Error&) {
                        // The manual path stays available even for gateways
                        // that only grant inference permissions.
                    }
                    std::cerr << "\r\033[K";
                    if (additions.empty()) {
                        std::cerr << "  未获取到模型列表 · 可手动添加模型，或返回检查密钥。\n";
                        continue;
                    }
                }
                std::set<std::string> known;
                for (const auto& [id, m] : cfg_.profiles)
                    if (m.provider == provider) known.insert(m.model);
                std::erase_if(additions, [&](const auto& id) { return known.contains(id); });
                if (additions.empty()) {
                    std::cerr << (manual ? "  该模型已在列表中。\n" : "  模型列表已是最新。\n");
                    continue;
                }
                std::string query;
                bool at_ratio = false;
                for (;;) {
                    if (!at_ratio) {
                        if (manual) setup.model = additions.front();
                        else {
                            std::vector<MenuItem> found;
                            for (const auto& id : additions) found.push_back({id, id, ""});
                            auto title = "发现 " + std::to_string(found.size()) + " 个新模型 · 选择一个添加";
                            int pos = pick(title, found, setup.model, tick, false, {}, {}, &query);
                            if (pos == -2) return;
                            if (pos < 0) break;
                            setup.model = found[pos].value;
                        }
                    }
                    int result = new_window(setup, setup.model, provider, tick, at_ratio);
                    if (result == -2) return;
                    at_ratio = false;
                    if (result < 0) {
                        if (manual) break;
                        continue;
                    }
                    int confirm = pick_option("确认添加", {{"add", "添加到 " + provider, "保留当前角色"},
                                                          {"cancel", "返回", "不保存"}}, 0, tick, false,
                                              {"  " + setup.model, "  " + window_summary(setup.windows.at(setup.model))});
                    if (confirm == -2) return;
                    if (confirm < 0) {
                        at_ratio = true;
                        continue;
                    }
                    if (confirm == 0) {
                        check(role, before);
                        auto added = cfg_.save_provider(setup, &source);
                        refresh_choices();
                        std::cerr << "  已添加 1 个模型 · 未切换当前模型";
                        if (cfg_.project_pins(role)) std::cerr << " · 当前项目限制候选列表";
                        else name = added;
                        level.clear();
                        std::cerr << "\n";
                    }
                    break;
                }
                continue;
            }
            if (name != rows[choice].value) level.clear();
            name = rows[choice].value;
            step = Step::Effort;
        } else if (step == Step::Effort) {
            if (first == Step::Effort) name = before.name;
            const auto& m = cfg_.select(role, name);
            const auto& levels = m.reasoning.levels;
            if (levels.size() < 2) {
                if (first == Step::Effort) {
                    show_levels(cfg_, role);
                    return;
                }
                if (!levels.empty()) level = levels.front().id;
            } else {
                const auto& settings = cfg_.data.at("roles").at(role);
                const bool startup = settings.at("default") == name;
                auto initial = m.reasoning.default_level;
                if (startup && settings.contains("default_reasoning") && settings.at("default_reasoning").is_string())
                    initial = settings.at("default_reasoning").get<std::string>();
                for (const auto& e : levels) {
                    const auto hint = startup && e.id == initial ? "启动默认 · " :
                                      e.id == m.reasoning.default_level ? "模型预设 · " : "";
                    rows.push_back({e.id, e.label.empty() ? e.id : e.label, hint + effort_hint(e)});
                }
                const auto current = name == before.name ? before.reasoning_level.value_or("") : "";
                auto focus = level.empty() ? (current.empty() ? initial : current) : level;
                int choice = pick("选择推理强度 · " + m.model, rows, current, tick, true, focus);
                if (choice == -2 || (choice < 0 && first == Step::Effort)) return;
                if (choice < 0) {
                    step = Step::Model;
                    continue;
                }
                level = rows[choice].value;
            }
            check(role, before);
            step = Step::Scope;
        } else {
            const auto& m = cfg_.select(role, name);
            const std::string target = role == "executor" ? "执行模型" : "主力模型";
            auto effort = level.empty() ? "" : " · " + level;
            int choice = scope(target + effort, tick, {"  " + m.model});
            if (choice == -2) return;
            if (choice < 0) {
                step = m.reasoning.levels.size() > 1 ? Step::Effort : Step::Model;
                continue;
            }
            check(role, before);
            if (choice == 1) cfg_.save_default(name, level, role);
            if (name != before.name || level != before.reasoning_level.value_or(""))
                apply(role, name, level);
            if (choice == 1) refresh_choices();
            std::cerr << "  " << target << " " << m.model << effort
                      << (choice ? " · 已设为默认" : " · 仅本次会话")
                      << " · 下次请求生效\n";
            if (role == "commander") {
                if (auto key = cfg_.missing_key(cfg_.active(role)); !key.empty())
                    std::cerr << "  未设置 " << key << " · 输入 /provider 更新 API 密钥。\n";
            }
            return;
        }
    }
}

} // namespace kilncode
