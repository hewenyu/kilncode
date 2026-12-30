#include "corps/commander.hpp"
#include "ipc/uds.hpp"
#include "ops/history.hpp"
#include "swarm/board_cli.hpp"
#include "tui/app_ui.hpp"
#include "web/server.hpp"
#include <numeric>
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <sstream>

namespace kilncode {
namespace {
constexpr auto help = R"(kilncode  ·  C++20 终端编程助手

  kilncode [选项]                         启动一个独立兵团
  kilncode run [选项] "任务"               单次执行，也可用 kilncode -- "任务" 或管道输入
  kilncode swarm "目标"                    在同一目录并发派工
  kilncode board <子命令> [选项]            无指挥官蜂群看板（open/takeover/dispatch/complete/list/read/approve/stop/close/resume）
  kilncode resume 代号或session_id [任务]   续接历史兵团或无指挥官蜂群看板
  kilncode ls | status [代号] [--all]       查看本工作区或跨项目态势
  kilncode models | plugins | skills       查看可选模型、思考等级、插件或工作区技能
  kilncode provider add 名称 --base-url URL --model 模型 --api-key-env 变量名
                       [--protocol responses|messages]  新增全局 API 提供商
  kilncode ui [--port 端口]                启动仅本机可用的图形控制台
  kilncode overview [--port 端口]          启动仅本机可用的全局只读态势总览
  kilncode send 代号 "内容" [--urgent]       向指挥官发送协作指令
  kilncode rpc 代号 '{"op":"snapshot"}'      向本机兵团发送控制请求
  kilncode sessions | show [代号]           查阅主会话和执行者存档
  kilncode context [代号] [--step N]        还原模型输入
  kilncode stats | scripts [关键词]          汇总调用或查看实际脚本
  kilncode candidates | forge [--skill] 哈希 名称  聚类重复命令或生成插件/技能
  kilncode journal [代号] [--repair]       查看变更，显式修复待确认记录
  kilncode rollback 代号 [轮次]             仅在版本仍匹配时回滚
  kilncode clean 代号 | clean --all         清理指定离线兵团或本工作区全部离线历史

  -C 目录      --name 代号      --mode full|auto      --max-steps N
  -m, --model 模型名或配置名  -p, --profile 配置名  --provider 提供商  --effort 档位
  -c, --config key=value     临时覆盖 model、model_provider、model_reasoning_effort
  --commander Profile    --commander-effort 档位
  --executor Profile     --executor-effort 档位
  --max-concurrent-units N       --headless      --json      --version

终端内按 / 查看命令，? 查看快捷键，PgUp / PgDn 翻页。
Ctrl+L 只清屏，/clear 开始新对话并保留历史，空闲时连按两次 Ctrl+C 退出。

配置从 ~/.kilncode/config.yaml 与项目 .kilncode/config.yaml 加载。
默认 full 模式自动执行命令和写入，没有系统沙箱。仅在可信项目中使用。
)";
int number(std::string_view s, int min, int max) {
    int value = 0;
    auto parsed = std::from_chars(s.data(), s.data() + s.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != s.data() + s.size() || value < min || value > max)
        throw Error("expected integer " + std::to_string(min) + ".." + std::to_string(max));
    return value;
}
std::string join(const std::vector<std::string>& words, size_t begin = 0) {
    std::string out;
    for (size_t i = begin; i < words.size(); i++) {
        if (!out.empty()) out += " ";
        out += words[i];
    }
    return out;
}
// Never echo a mistyped command: it might be a whole prompt, including credentials.
std::string unknown_command(std::string_view word, const std::set<std::string>& commands) {
    std::string message = "unknown command";
    size_t best = 3;
    std::string hint;
    if (!word.empty() && word.size() <= 16) {
        for (const auto& cmd : commands) {
            std::vector<size_t> row(cmd.size() + 1);
            std::iota(row.begin(), row.end(), 0);
            for (char c : word) {
                size_t prev = row[0]++;
                for (size_t j = 1; j < row.size(); ++j) {
                    size_t next = std::min({row[j] + 1, row[j - 1] + 1,
                                            prev + (c != cmd[j - 1])});
                    prev = row[j];
                    row[j] = next;
                }
            }
            if (row.back() < best) {
                best = row.back();
                hint = cmd;
            } else if (row.back() == best) hint.clear();
        }
    }
    if (!hint.empty()) message += " · 你是想用 kilncode " + hint + " 吗？";
    message += "\n查看命令用 kilncode --help，执行任务用 kilncode run \"任务\" 或 kilncode -- \"任务\"。";
    if (const auto* key = std::getenv("KILNCODE_API_KEY"); key && !*key)
        message += "\n环境变量为空 (missing KILNCODE_API_KEY)。";
    return message;
}
void install_signals() {
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sig{};
    sig.sa_handler = [](int signo) {
        interrupted = 1;
        if (signo == SIGTERM || signo == SIGHUP) terminating = 1;
    };
    sigemptyset(&sig.sa_mask);
    for (auto n : {SIGTERM, SIGINT, SIGHUP})
        sigaction(n, &sig, nullptr);
}
int cli(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--internal-worker-fd") {
        install_signals();
        int fd = number(argv[2], 3, 1048576);
        return run_wave_worker(fd);
    }
    Options opt;
    BoardOptions bopt;
    fs::path root = ".";
    std::string cli_permission, cli_commander, cli_executor, cli_commander_effort,
        cli_executor_effort;
    std::string model, provider, base_url, key_env, protocol;
    bool literal = false, all = false, urgent = false, port_set = false, steps_set = false;
    bool board_flag_used = false, skill_flag = false;
    std::set<std::string> flags;
    std::string duplicate;
    int slots = 0;
    static const std::set<std::string> commands = {
        "status",  "ls",       "resume",  "run",   "swarm",   "board",      "models",     "ui",
        "overview", "plugins", "skills",  "sessions", "show", "stats", "scripts", "candidates", "forge",
        "journal", "rollback", "context", "send",  "rpc",     "clean",      "provider"};
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (!literal && arg.starts_with('-') && arg != "--" && !flags.insert(arg).second &&
            arg != "--unit" && arg != "--repo" && arg != "-c" && arg != "--config")
            duplicate = arg;
        auto value = [&]() -> std::string {
            std::string_view next = ++i < argc ? argv[i] : "";
            if (next.empty() || next.starts_with("--") || next == "-C" || next == "-h" ||
                next == "-m" || next == "-p" || next == "-c")
                throw Error("missing value for " + arg);
            return argv[i];
        };
        if (literal)
            opt.args.push_back(arg);
        else if (arg == "--")
            literal = true;
        else if (arg == "--help" || arg == "-h") {
            if (opt.command == "board")
                std::cout << board_help(opt.args.empty() ? "" : opt.args.front()) << "\n";
            else if (opt.command == "run")
                std::cout << "kilncode run [选项] \"任务\"  ·  也可用 kilncode -- \"任务\" 或管道输入\n"
                             "  -C 目录   --provider 名称   --model 模型   --effort 档位   --mode full|auto\n";
            else
                std::cout << help;
            return 0;
        } else if (arg == "--version") {
            std::cout << "kilncode " KILNCODE_VERSION "\n";
            return 0;
        } else if (arg == "-C")
            root = value();
        else if (arg == "--mode") {
            cli_permission = value();
            if (cli_permission != "full" && cli_permission != "auto")
                throw Error("permission mode must be full or auto");
        } else if (arg == "--name") {
            opt.id = value();
            check_id(opt.id);
        } else if (arg == "--commander" || arg == "--profile" || arg == "-p")
            cli_commander = value();
        else if (arg == "--provider")
            provider = value();
        else if (arg == "-m" || arg == "--model")
            model = value();
        else if (arg == "--base-url")
            base_url = value();
        else if (arg == "--api-key-env")
            key_env = value();
        else if (arg == "--protocol")
            protocol = value();
        else if (arg == "-c" || arg == "--config") {
            const auto setting = value();
            const auto equals = setting.find('=');
            if (equals == std::string::npos) throw Error("expected -c key=value");
            const auto key = trim(setting.substr(0, equals));
            auto val = trim(setting.substr(equals + 1));
            if (val.size() >= 2 && (val.front() == '"' || val.front() == '\'') && val.back() == val.front())
                val = val.substr(1, val.size() - 2);
            if (val.empty()) throw Error("empty config override");
            if (key == "model") model = val;
            else if (key == "model_provider") provider = val;
            else if (key == "model_reasoning_effort") cli_commander_effort = val;
            else throw Error("unsupported override; use model, model_provider or model_reasoning_effort");
        } else if (arg == "--executor")
            cli_executor = value();
        else if (arg == "--commander-effort" || arg == "--effort")
            cli_commander_effort = value();
        else if (arg == "--executor-effort")
            cli_executor_effort = value();
        else if (arg == "--headless")
            opt.headless = true;
        else if (arg == "--json")
            opt.json = true;
        else if (arg == "--repair")
            opt.repair = true;
        else if (arg == "--all")
            all = true;
        else if (arg == "--urgent")
            urgent = true;
        else if (arg == "--port") {
            opt.port = number(value(), 0, 65535);
            port_set = true;
        } else if (arg == "--step")
            opt.step = number(value(), 1, 10000000);
        else if (arg == "--max-steps") {
            opt.steps = number(value(), 1, 200);
            steps_set = true;
        } else if (arg == "--max-concurrent-units")
            slots = number(value(), 1, 32);
        else if (arg == "--repo") {
            bopt.repos.push_back(value());
            board_flag_used = true;
        } else if (arg == "--task") {
            bopt.task = value();
            board_flag_used = true;
        } else if (arg == "--controller") {
            bopt.controller = value();
            board_flag_used = true;
        } else if (arg == "--token") {
            bopt.token = value();
            board_flag_used = true;
        } else if (arg == "--unit") {
            bopt.units.push_back(value());
            board_flag_used = true;
        } else if (arg == "--units-json") {
            bopt.units_json = value();
            board_flag_used = true;
        } else if (arg == "--units-file") {
            bopt.units_file = value();
            board_flag_used = true;
        } else if (arg == "--note") {
            bopt.note = value();
            board_flag_used = true;
        } else if (arg == "--keep-open") {
            bopt.keep_open = true;
            board_flag_used = true;
        } else if (arg == "--show") {
            bopt.show = true;
            board_flag_used = true;
        } else if (arg == "--approval-timeout") {
            bopt.approval_timeout = number(value(), 1, 3600);
            board_flag_used = true;
        } else if (arg == "--limit") {
            bopt.limit = number(value(), 1, 200);
            board_flag_used = true;
        } else if (arg == "--skill")
            skill_flag = true;
        else if (arg.starts_with('-'))
            throw Error("unknown option: " + arg.substr(0, arg.find('=')));
        else if (opt.command.empty()) {
            if (!commands.contains(arg)) throw Error(unknown_command(arg, commands));
            opt.command = arg;
        } else
            opt.args.push_back(arg);
    }
    install_signals();
    auto& a = opt.args;
    auto cmd = opt.command;
    const bool run_cmd = cmd.empty() || cmd == "run" || cmd == "swarm" || cmd == "resume";
    const bool board_cmd = cmd == "board";
    if (!duplicate.empty()) throw Error("duplicate option: " + duplicate);
    if (skill_flag && cmd != "forge") throw Error("--skill requires forge");
    if (skill_flag) a.insert(a.begin(), "--skill");
    if (literal && a.empty()) throw Error("expected a task or argument after --");
    if ((cmd == "run" || cmd.empty()) && !opt.headless &&
        (a.empty() ? cmd == "run" && isatty(STDIN_FILENO) : trim(join(a)).empty()))
        throw Error("use kilncode run \"任务\" or pipe a task on stdin");
    static const std::set<std::string> no_args = {
        "models", "plugins", "skills", "sessions", "stats", "candidates", "ui", "overview"};
    static const std::set<std::string> optional_arg = {
        "show", "context", "journal", "scripts", "status", "ls"};
    if (no_args.contains(cmd) && !a.empty()) throw Error(cmd + " takes no positional arguments");
    if (optional_arg.contains(cmd) && a.size() > 1)
        throw Error(cmd + " takes at most one positional argument");
    if (board_flag_used && !board_cmd) throw Error("board option requires board subcommand");
    if (opt.repair && cmd != "journal") throw Error("--repair requires journal");
    if (opt.step && cmd != "context") throw Error("--step requires context");
    if (all && cmd != "status" && cmd != "ls" && cmd != "clean" && !board_cmd)
        throw Error("--all requires status, ls, clean or board");
    opt.clean_all = cmd == "clean" && all;
    if (urgent && cmd != "send") throw Error("--urgent requires send");
    if (port_set && cmd != "ui" && cmd != "overview") throw Error("--port requires ui or overview");
    if (opt.headless && (!run_cmd || cmd == "swarm")) throw Error("--headless requires run or resume");
    if (steps_set && !run_cmd) throw Error("--max-steps requires run, swarm, or resume");
    if (slots && !run_cmd && !board_cmd)
        throw Error("--max-concurrent-units requires run, swarm, resume, or board");
    if (!cli_permission.empty() && !run_cmd && !board_cmd)
        throw Error("--mode requires run, swarm, resume, or board");
    if (!opt.id.empty() && !run_cmd && cmd != "send" && !board_cmd)
        throw Error("--name requires run, swarm, send, or board");
    if (cmd == "provider") {
        if (a.size() != 2 || a[0] != "add" || base_url.empty() || model.empty() ||
            key_env.empty() || opt.json || !provider.empty() || !cli_commander.empty() ||
            !cli_executor.empty() || !cli_commander_effort.empty() || !cli_executor_effort.empty())
            throw Error("use provider add NAME --base-url URL --model MODEL --api-key-env ENV "
                        "[--protocol responses|messages]");
        add_provider(Paths(root), a[1], base_url, model, key_env,
                     protocol.empty() ? "responses" : protocol);
        std::cout << "已保存。下次启动时使用 --provider " << a[1] << " 选择。\n";
        return 0;
    }
    if (!base_url.empty() || !key_env.empty() || !protocol.empty())
        throw Error("--base-url, --api-key-env and --protocol require provider add");
    if (!model.empty() && !cli_commander.empty())
        throw Error("choose either --model or --profile/--commander");
    if ((!model.empty() || !provider.empty() || !cli_commander.empty() ||
         !cli_executor.empty() || !cli_commander_effort.empty() ||
         !cli_executor_effort.empty()) &&
        !run_cmd && cmd != "models" && !board_cmd)
        throw Error("model selection flags require run, swarm, resume, models, or board");
    if (board_cmd && (!model.empty() || !provider.empty() || !cli_commander.empty() ||
                      !cli_commander_effort.empty()))
        throw Error("board uses --executor and --executor-effort (no commander model)");
    if (opt.json && (cmd == "ui" || cmd == "overview"))
        throw Error("--json is not supported with " + cmd);

    if (board_cmd) {
        if (a.empty())
            throw Error("use kilncode board open|takeover|dispatch|complete|list|read|approve|close|stop|resume");
        bopt.subcommand = a.front();
        bopt.args.assign(a.begin() + 1, a.end());
        bopt.name = opt.id;
        bopt.permission = cli_permission;
        bopt.executor = cli_executor;
        bopt.executor_effort = cli_executor_effort;
        bopt.slots = slots;
        bopt.all = all;
        bopt.json = opt.json;
        validate_board_cli(bopt, flags);
        return swarm_board_cli(Paths(root), std::move(bopt));
    }
    Paths paths(root);
    if (cmd == "status" || cmd == "ls") {
        auto rows = a.empty() ? discover(paths, all) : Json::array({find_corps(paths, a.front())});
        show_status(rows, opt.json);
        return 0;
    }
    if (cmd == "rpc" || cmd == "send") {
        if (a.size() < 2) throw Error("expected corps ID and message");
        Json result;
        if (cmd == "send")
            result = notify_peer(paths, a[0],
                                 {{"op", "send_msg"},
                                  {"from", opt.id.empty() ? "operator" : opt.id},
                                  {"sender_kind", opt.id.empty() ? "operator" : "corps"},
                                  {"priority", urgent ? "urgent" : "normal"},
                                  {"content", join(a, 1)}},
                                 {});
        else {
            auto row = find_corps(paths, a[0]);
            if (!row.at("online")) throw Error("corps offline");
            auto req = Json::parse(join(a, 1), nullptr, false);
            if (!req.is_object() || !req.contains("op") || !req.at("op").is_string() ||
                req.at("op").get<std::string>().empty())
                throw Error("invalid rpc request: expected JSON object with string op");
            if (req.at("op").get<std::string>() == "subscribe")
                throw Error("use the streaming UDS client for subscribe");
            result = rpc(row.at("socket").get<std::string>(), req);
        }
        std::cout << dump(result, 2) << "\n";
        return 0;
    }
    Json saved;
    std::string saved_mode;
    if (cmd == "resume") {
        if (a.empty() || !opt.id.empty()) throw Error("use kilncode resume <corps_id>");
        opt.id = a.front();
        a.erase(a.begin());
        check_id(opt.id);
        auto try_resume_board = [&]() -> int {
            if (!model.empty() || !provider.empty() || !cli_commander.empty() ||
                !cli_commander_effort.empty() || opt.headless || steps_set)
                throw Error("resuming a swarm board supports --executor, --executor-effort, "
                            "--mode, --max-concurrent-units, and --json");
            return resume_swarm_board(paths, opt.id, join(a), cli_permission, cli_executor,
                                      cli_executor_effort, slots, opt.json);
        };
        if (auto board = find_swarm_board(paths, opt.id, true);
            board && board->value("session_id", "") == opt.id)
            return try_resume_board();
        try {
            saved = find_corps(paths, opt.id, true);
        } catch (const UnknownCorps&) {
            if (find_swarm_board(paths, opt.id, true).has_value()) return try_resume_board();
            throw;
        }
        if (saved.at("online")) throw Error("corps is already online: " + opt.id);
        paths = Paths(saved.at("root").get<std::string>());
        opt.session_id = saved.value("session_id", "");
        if (saved.contains("permission_mode") && !saved.at("permission_mode").is_null()) {
            if (!saved.at("permission_mode").is_string())
                throw Error("invalid saved permission_mode");
            saved_mode = saved.at("permission_mode").get<std::string>();
            if (saved_mode != "full" && saved_mode != "auto")
                throw Error("invalid saved permission_mode");
        }
        opt.resume = true;
    }
    const std::string effective_cli_mode =
        !cli_permission.empty() ? cli_permission : (saved_mode == "auto" ? "auto" : std::string{});
    Settings cfg(paths, effective_cli_mode);
    if (!cfg.configured() && (!cli_commander_effort.empty() || !cli_executor_effort.empty()))
        throw Error("仅支持为已配置的模型设置推理强度，请先运行 kilncode 并用 /provider 配置。");
    if (opt.resume && !provider.empty() && model.empty() && cli_commander.empty()) {
        // Provider-only selection must not replace a saved model with the first catalog entry.
        const Json::json_pointer previous("/routing/commander/provider");
        if (!saved.contains(previous) || saved.at(previous) != provider)
            throw Error("续接时更换提供商，请用 --model 或 --commander 明确指定主力模型。");
        provider.clear();
    }
    if (!model.empty() || !provider.empty())
        cli_commander = cfg.resolve_model("commander", provider,
                                          cli_commander.empty() ? model : cli_commander,
                                          !cli_commander.empty());
    fs::current_path(paths.root);
    if (cmd == "ui") return web(std::move(cfg), opt, program_path());
    if (cmd == "overview") return web_overview(std::move(cfg), opt);
    for (const auto& [var, key] : cfg.secrets)
        unsetenv(var.c_str());
    if (opt.resume) {
        const auto routes = saved.value("routing", Json::object());
        if (!routes.is_object() && !routes.is_null()) throw Error("invalid saved routing");
        if (!routes.empty() || saved.value("turn_id", uint64_t{}) > 0) {
            std::string confirm;
            for (auto role : {"commander", "executor"}) {
                const bool lead = std::string_view(role) == "commander";
                const auto& selected = lead ? cli_commander : cli_executor;
                const auto flag = lead ? " --commander <主力配置>" : " --executor <执行配置>";
                if (!routes.contains(role)) {
                    if (selected.empty()) confirm += flag;
                    continue;
                }
                const auto& r = routes.at(role);
                if (!r.is_object() || !r.contains("profile") || !r.at("profile").is_string())
                    throw Error("invalid saved routing for " + std::string(role));
                auto profile = r.at("profile").get<std::string>();
                if (!selected.empty() && selected != profile) continue;
                // A profile name may now point to a different model or service.
                // Changing effort alone does not confirm sending the old history there.
                auto found = cfg.profiles.find(profile);
                if (found == cfg.profiles.end() || r.value("target", "") != found->second.target_id()) {
                    if (selected.empty()) confirm += flag;
                    continue;
                }
                auto level = r.value("reasoning_level", Json(nullptr));
                if (!level.is_null() && !level.is_string())
                    throw Error("invalid saved reasoning_level for " + std::string(role));
                auto override = lead ? cli_commander_effort : cli_executor_effort;
                cfg.assign(role, profile,
                           !override.empty()   ? override
                           : level.is_string() ? level.get<std::string>()
                                               : "");
            }
            if (!confirm.empty())
                throw Error("模型或服务已变更，或原地址无法确认。请用 kilncode models 核对后，"
                            "在 resume 时明确指定" + confirm);
        }
        // Untouched profiles take their current YAML limits, even on resume.
        if (saved.contains("session_windows")) {
            const auto& windows = saved.at("session_windows");
            if (!windows.is_object()) throw Error("invalid saved session_windows");
            for (const auto& [name, w] : windows.items()) {
                if (!w.is_object() || !w.contains("target") || !w.at("target").is_string())
                    throw Error("invalid saved session_windows entry");
                auto found = cfg.profiles.find(name);
                if (found == cfg.profiles.end() ||
                    w.at("target").get<std::string>() != found->second.target_id())
                    continue;
                if (!w.contains("context_limit") || !w.at("context_limit").is_number_integer())
                    throw Error("invalid saved context_limit");
                const auto limit = w.at("context_limit").get<int64_t>();
                if (limit < 64 || limit > 16000000)
                    throw Error("invalid saved context_limit");
                if (!w.contains("compact_ratio") || !w.at("compact_ratio").is_number())
                    throw Error("invalid saved compact_ratio");
                cfg.set_context(name, static_cast<uint32_t>(limit),
                                w.at("compact_ratio").get<double>(), false);
            }
        }
        if (!slots && saved.contains("max_concurrent_units") &&
            !saved.at("max_concurrent_units").is_null()) {
            const auto& raw = saved.at("max_concurrent_units");
            if (!raw.is_number_integer() || raw.get<int>() < 1 || raw.get<int>() > 32)
                throw Error("invalid saved max_concurrent_units; expected integer 1..32");
            slots = raw.get<int>();
        }
    }
    if (slots) cfg.slots = slots;
    if (!cli_permission.empty())
        cfg.set_permission(cli_permission);
    else if (opt.resume && saved_mode == "auto")
        cfg.set_permission("auto");
    if ((!cli_commander.empty() && cli_commander != cfg.commander) || !cli_commander_effort.empty())
        cfg.assign("commander", cli_commander.empty() ? cfg.commander : cli_commander,
                   cli_commander_effort);
    if ((!cli_executor.empty() && cli_executor != cfg.executor) || !cli_executor_effort.empty())
        cfg.assign("executor", cli_executor.empty() ? cfg.executor : cli_executor,
                   cli_executor_effort);
    if (cmd == "models") {
        Json result = {
            {"routing", cfg.routing()},
            {"candidates",
             {{"commander", cfg.choices("commander")}, {"executor", cfg.choices("executor")}}}};
        std::cout << dump(result, 2) << "\n";
        return 0;
    }
    if (cmd == "plugins") {
        Registry registry(cfg);
        registry.reload();
        std::cout << dump(registry.list(), 2) << "\n";
        return 0;
    }
    if (!cmd.empty() && cmd != "run" && cmd != "swarm" && cmd != "resume") return history(cfg, opt);
    if (opt.json) throw Error("--json is for offline queries, not model turns");
    opt.prompt = join(a);
    if (!cfg.configured() && (!opt.prompt.empty() || opt.headless || !isatty(STDIN_FILENO))) {
        const auto* key = std::getenv("KILNCODE_API_KEY");
        std::string detail = key && !*key ? "missing KILNCODE_API_KEY · " : "";
        throw Error(detail + "尚未配置提供商，请运行 kilncode 并用 /provider 配置自定义服务。");
    }
    if (a.empty() && !isatty(STDIN_FILENO) && !opt.headless && !opt.resume) {
        constexpr size_t kMaxPrompt = 128 * 1024;
        std::string raw;
        char buf[8192];
        while (std::cin.read(buf, sizeof(buf)) || std::cin.gcount() > 0) {
            auto n = static_cast<size_t>(std::cin.gcount());
            if (raw.size() + n > kMaxPrompt) throw Error("task exceeds 128 KiB");
            raw.append(buf, n);
        }
        opt.prompt = trim(raw);
        if (opt.prompt.empty()) throw Error("empty task; see --help");
    }
    opt.swarm = cmd == "swarm";
    if (opt.swarm && trim(opt.prompt).empty()) throw Error("swarm requires a goal");
    if (opt.headless && !a.empty()) throw Error("--headless takes no initial prompt");
    return start(std::move(cfg), std::move(opt));
}
}
}

int main(int argc, char** argv) {
    try {
        return kilncode::cli(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "kilncode: " << kilncode::printable(e.what()) << "\n";
        return kilncode::interrupted ? 130 : 1;
    }
}
