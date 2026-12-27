#include "peers.hpp"
#include "session.hpp"
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <sstream>

namespace kiln {
namespace {
constexpr auto help = R"(KilnCode  ·  终端编程助手

用法
  kilncode [选项]                         开始交互会话
  kilncode [选项] "任务"                  单次执行，也可从标准输入读取
  kilncode --resume <ID|last> [任务]      继续当前项目的会话
  kilncode swarm "目标"                   一个 Leader 在本目录并行派工
  kilncode agents [名字] [--json]        查看独立终端，指定名字可查看成员分工
  kilncode inbox 名字 [--json]            查看本机收件箱
  kilncode sessions [--json]             列出会话
  kilncode show [ID|last] [--json]       回看会话，--json 输出 JSONL
  kilncode context [ID|last] [--step N]  还原第 N 次模型请求，默认最近一次
  kilncode stats [--json]                统计工具与常用脚本
  kilncode scripts [关键词] [--json]      展开命令和脚本，按任务或内容筛选

选项
  --name <名字>                          本机终端名，如 ci 或 cd
  -C <目录>                              指定项目根目录
  --protocol responses|anthropic         接口协议，默认 responses
  --read-only                            禁用文件修改和 Shell，保留本机通信
  --yes                                  允许写入及任意本机命令，无沙箱
  --no-save                              不保存本次会话
  --max-steps <1..100>                   每轮最多请求模型的次数，默认 24
  --version                              显示版本
  -h, --help                             显示帮助

用 KILNCODE_API_KEY 提供密钥。可选配置见 README。
默认写文件和执行 shell 前逐次确认，没有交互终端时拒绝。
)";

std::string env(const char* name, std::string fallback = {}) {
    auto value = std::getenv(name);
    return value && *value ? value : fallback;
}

int cli(int argc, char** argv) {
    Config config;
    config.api_key = env("KILNCODE_API_KEY");
    unsetenv("KILNCODE_API_KEY");
    config.base_url = env("KILNCODE_BASE_URL", config.base_url);
    config.model = env("KILNCODE_MODEL", config.model);
    config.protocol = env("KILNCODE_PROTOCOL", config.protocol);
    fs::path dir = ".";
    std::string resume, command, id = "last", prompt, step;
    bool json = false, literal = false;
    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto value = [&]() -> std::string {
            if (++i >= argc || !*argv[i]) throw std::invalid_argument("missing value for " + arg);
            return argv[i];
        };
        if (literal)
            positional.push_back(arg);
        else if (arg == "--")
            literal = true;
        else if (arg == "-h" || arg == "--help") {
            std::cout << help;
            return 0;
        } else if (arg == "--version") {
            std::cout << "kilncode " KILNCODE_VERSION "\n";
            return 0;
        } else if (arg == "-C")
            dir = value();
        else if (arg == "--step")
            step = value();
        else if (arg == "--name")
            config.name = value();
        else if (arg == "--protocol")
            config.protocol = value();
        else if (arg == "--no-save")
            config.save = false;
        else if (arg == "--json")
            json = true;
        else if (arg == "--resume")
            resume = value();
        else if (arg == "--yes" || arg == "--read-only") {
            if (config.permission != Permission::Ask)
                throw std::invalid_argument("choose one of --yes or --read-only");
            config.permission = arg == "--yes" ? Permission::Yes : Permission::ReadOnly;
        } else if (arg == "--max-steps") {
            auto number = value();
            auto last = number.data() + number.size();
            auto [end, ec] = std::from_chars(number.data(), last, config.max_steps);
            if (ec != std::errc{} || end != last || config.max_steps < 1 || config.max_steps > 100)
                throw std::invalid_argument("--max-steps must be 1..100");
        } else if (arg.starts_with('-'))
            throw std::invalid_argument("unknown option: " + arg);
        else if (positional.empty() && command.empty() &&
                 (arg == "sessions" || arg == "show" || arg == "context" || arg == "stats" ||
                  arg == "scripts" || arg == "agents" || arg == "inbox" || arg == "swarm"))
            command = arg;
        else
            positional.push_back(arg);
    }
    if (config.protocol != "responses" && config.protocol != "anthropic")
        throw std::invalid_argument("--protocol must be responses or anthropic");
    config.root = fs::canonical(dir);
    auto home = env("KILNCODE_HOME");
    if (home.empty()) {
        if (env("HOME").empty() && config.save) throw Error("set HOME or KILNCODE_HOME");
        home = env("HOME") + "/.kilncode";
    }
    config.home = fs::weakly_canonical(fs::absolute(home));
    fs::current_path(config.root);
    if (!step.empty() && command != "context")
        throw std::invalid_argument("--step requires context");
    if (command == "swarm") {
        config.swarm = true;
        command.clear();
        if (positional.empty() && isatty(STDIN_FILENO))
            throw std::invalid_argument("swarm requires a goal");
    }
    if (command == "agents" || command == "inbox") {
        if (positional.size() > 1) throw std::invalid_argument("specify one agent");
        auto target = positional.empty() ? std::string{} : positional.front();
        if (command == "agents")
            show_peers(config, target, json);
        else
            show_mail(config, target, json);
        return 0;
    }
    if (!command.empty()) {
        if (!resume.empty() || positional.size() > 1 ||
            (!positional.empty() && command != "show" && command != "context" &&
             command != "scripts"))
            throw std::invalid_argument("unexpected argument for " + command);
        if (command == "scripts") id.clear();
        if (!positional.empty()) id = positional.front();
        inspect(config, command, id, json, step);
        return 0;
    }
    if (json)
        throw std::invalid_argument("--json is available for sessions, show, scripts and stats");
    if (!config.save && (config.swarm || !config.name.empty()))
        throw std::invalid_argument("swarm and --name require session storage");
    if (!config.save && !resume.empty())
        throw std::invalid_argument("--resume cannot use --no-save");
    for (const auto& word : positional) {
        if (!prompt.empty()) prompt += " ";
        prompt += word;
    }
    if (positional.empty() && !isatty(STDIN_FILENO)) {
        std::ostringstream input;
        input << std::cin.rdbuf();
        prompt = input.str();
    }
    if (trim(prompt).empty() && (!positional.empty() || !isatty(STDIN_FILENO)))
        throw std::invalid_argument("empty task (see --help)");
    if (config.api_key.empty())
        throw Error("请先设置 KILNCODE_API_KEY。离线查看可用 kilncode sessions");
    if (config.root == config.home || config.root.string().starts_with(config.home.string() + "/"))
        throw Error("choose a workspace outside KILNCODE_HOME");
    struct sigaction handler{};
    handler.sa_handler = [](int) { interrupted = 1; };
    sigemptyset(&handler.sa_mask);
    sigaction(SIGINT, &handler, nullptr);
    return run_agent(config, resume, std::move(prompt));
}
}
}

int main(int argc, char** argv) {
    try {
        return kiln::cli(argc, argv);
    } catch (const std::invalid_argument& e) {
        std::cerr << "kilncode: " << kiln::printable(e.what()) << "\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "kilncode: " << kiln::printable(e.what()) << "\n";
        return kiln::interrupted ? 130 : 1;
    }
}
