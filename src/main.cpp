#include "corps/commander.hpp"
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <sstream>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace kilncode {
namespace {
constexpr auto help = R"(kilncode  ·  C++20 终端编程助手

  kilncode [选项]                         启动一个独立兵团
  kilncode [选项] "任务"                   单次执行，支持管道输入
  kilncode swarm "目标"                    在同一目录并发派工
  kilncode resume 代号 [任务]               续接历史兵团
  kilncode ls | status [代号] [--all]       查看本工作区或跨项目态势
  kilncode models | plugins                查看可选模型、思考等级或插件
  kilncode ui [--port 端口]                启动仅本机可用的图形控制台
  kilncode send 代号 "内容" [--urgent]       向指挥官发送协作指令
  kilncode rpc 代号 '{"op":"snapshot"}'      向本机兵团发送控制请求
  kilncode sessions | show [代号]           查阅主会话和执行者存档
  kilncode context [代号] [--step N]        还原模型输入
  kilncode stats | scripts [关键词]          汇总调用或查看实际脚本
  kilncode candidates | forge 哈希 插件名     聚类重复命令或生成插件
  kilncode journal [代号]                  查看文件变更和补丁
  kilncode rollback 代号 [轮次]             仅在版本仍匹配时回滚
  kilncode clean [代号]                    清理本工作区已离线的历史兵团

  -C 目录      --name 代号      --mode full|auto      --max-steps N
  --commander Profile    --commander-effort 档位
  --executor Profile     --executor-effort 档位
  --max-concurrent-units N       --headless      --json      --version

配置从 ~/.kilncode/config.json 与项目 .kilncode/config.json 加载。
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
fs::path program_path() {
#ifdef __APPLE__
    uint32_t length = 0;
    _NSGetExecutablePath(nullptr, &length);
    std::string name(length, '\0');
    if (_NSGetExecutablePath(name.data(), &length)) throw Error("cannot find executable");
    return fs::canonical(name.c_str());
#else
    return fs::canonical("/proc/self/exe");
#endif
}
int cli(int argc, char** argv) {
    Options opt;
    fs::path root = ".";
    bool literal = false, all = false, urgent = false;
    int slots = 0;
    static const std::set<std::string> commands = {
        "status",  "ls",       "resume",  "run",   "swarm",   "models",     "ui",
        "plugins", "sessions", "show",    "stats", "scripts", "candidates", "forge",
        "journal", "rollback", "context", "send",  "rpc",     "clean"};
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto value = [&]() -> std::string {
            if (++i >= argc || !*argv[i]) throw Error("missing value for " + arg);
            return argv[i];
        };
        if (literal)
            opt.args.push_back(arg);
        else if (arg == "--")
            literal = true;
        else if (arg == "--help" || arg == "-h") {
            std::cout << help;
            return 0;
        } else if (arg == "--version") {
            std::cout << "kilncode " KILNCODE_VERSION "\n";
            return 0;
        } else if (arg == "-C")
            root = value();
        else if (arg == "--mode")
            opt.permission = value();
        else if (arg == "--name") {
            opt.id = value();
            check_id(opt.id);
        } else if (arg == "--commander")
            opt.commander = value();
        else if (arg == "--executor")
            opt.executor = value();
        else if (arg == "--commander-effort")
            opt.commander_effort = value();
        else if (arg == "--executor-effort")
            opt.executor_effort = value();
        else if (arg == "--headless")
            opt.headless = true;
        else if (arg == "--json")
            opt.json = true;
        else if (arg == "--all")
            all = true;
        else if (arg == "--urgent")
            urgent = true;
        else if (arg == "--port")
            opt.port = number(value(), 0, 65535);
        else if (arg == "--step")
            opt.step = number(value(), 1, 10000000);
        else if (arg == "--max-steps")
            opt.steps = number(value(), 1, 200);
        else if (arg == "--max-concurrent-units")
            slots = number(value(), 1, 32);
        else if (arg.starts_with('-'))
            throw Error("unknown option: " + arg);
        else if (opt.command.empty() && opt.args.empty() && commands.contains(arg))
            opt.command = arg;
        else
            opt.args.push_back(arg);
    }
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sig{};
    sig.sa_handler = [](int signo) {
        interrupted = 1;
        if (signo == SIGTERM || signo == SIGHUP) terminating = 1;
    };
    sigemptyset(&sig.sa_mask);
    for (auto n : {SIGTERM, SIGINT, SIGHUP})
        sigaction(n, &sig, nullptr);
    Paths paths(root);
    auto& a = opt.args;
    auto cmd = opt.command;
    if (opt.step && cmd != "context") throw Error("--step requires context");
    if (all && cmd != "status" && cmd != "ls") throw Error("--all requires status or ls");
    if (urgent && cmd != "send") throw Error("--urgent requires send");
    if (opt.port && cmd != "ui") throw Error("--port requires ui");
    if (cmd == "status" || cmd == "ls") {
        if (a.size() > 1) throw Error("expected at most one corps ID");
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
                                  {"priority", urgent ? "urgent" : "normal"},
                                  {"content", join(a, 1)}},
                                 {});
        else {
            auto row = find_corps(paths, a[0]);
            if (!row.at("online")) throw Error("corps offline");
            auto req = Json::parse(join(a, 1));
            if (req.at("op") == "subscribe")
                throw Error("use the streaming UDS client for subscribe");
            result = rpc(row.at("socket").get<std::string>(), req);
        }
        std::cout << dump(result, 2) << "\n";
        return 0;
    }
    Json saved;
    if (cmd == "resume") {
        if (a.empty() || !opt.id.empty()) throw Error("use kilncode resume <corps_id>");
        opt.id = a.front();
        a.erase(a.begin());
        saved = find_corps(paths, opt.id, true);
        if (saved.at("online")) throw Error("corps is already online: " + opt.id);
        paths = Paths(saved.at("root").get<std::string>());
        opt.session_id = saved.value("session_id", "");
        opt.resume = true;
    }
    const std::string effective_cli_mode =
        !opt.permission.empty() ? opt.permission
                                : (opt.resume ? saved.value("permission_mode", std::string{})
                                              : std::string{});
    Settings cfg(paths, effective_cli_mode);
    fs::current_path(paths.root);
    if (cmd == "ui") return web(std::move(cfg), opt, program_path());
    for (const auto& [var, key] : cfg.secrets)
        unsetenv(var.c_str());
    if (opt.resume) {
        if (opt.permission.empty()) opt.permission = saved.value("permission_mode", cfg.mode());
        auto routes = saved.value("routing", Json::object());
        for (auto role : {"commander", "executor"}) {
            bool lead = std::string_view(role) == "commander";
            if (!routes.contains(role) || !(lead ? opt.commander : opt.executor).empty()) continue;
            auto& r = routes.at(role);
            auto level = r.value("reasoning_level", Json(nullptr));
            auto override = lead ? opt.commander_effort : opt.executor_effort;
            cfg.assign(role, r.at("profile"),
                       !override.empty()   ? override
                       : level.is_string() ? level.get<std::string>()
                                           : "");
        }
        if (!slots) slots = saved.value("max_concurrent_units", cfg.slots);
    }
    if (slots) cfg.slots = slots;
    if (!opt.permission.empty()) cfg.set_permission(opt.permission);
    if (!opt.commander.empty() || !opt.commander_effort.empty())
        cfg.assign("commander", opt.commander.empty() ? cfg.commander : opt.commander,
                   opt.commander_effort);
    if (!opt.executor.empty() || !opt.executor_effort.empty())
        cfg.assign("executor", opt.executor.empty() ? cfg.executor : opt.executor,
                   opt.executor_effort);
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
