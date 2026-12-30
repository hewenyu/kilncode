#pragma once
#include "swarm/swarm_board.hpp"
#include <algorithm>
#include <initializer_list>

namespace kilncode {

inline std::string board_help(std::string_view sub) {
    if (sub.empty()) return R"(kilncode board <子命令> [选项]    无指挥官蜂群看板

  open      在一个或多个仓库开板
  list      列出本仓看板，--all 列出本机所有看板
  read      查看一个看板及最近的成员报告
  takeover  独占接管看板，返回 lease_token
  dispatch  派发一波成员，默认完成后停跑
  complete  释放接管权并停跑
  approve   回应待处理的审批
  stop      停止并关闭看板，--all 作用于本机所有活跃看板
  close     与 stop 相同
  resume    重新打开已停跑或关闭的看板

用 kilncode board <子命令> --help 查看参数。所有子命令支持 --json。
示例  kilncode board open --name demo --mode auto --json
)";
    std::string usage = "kilncode board " + std::string(sub) + " ";
    if (sub == "open")
        usage += "[--repo 目录]... [--name 名称]\n"
                 "  默认在当前仓库开板，未指定 --mode 时遵循全局 permission_mode（默认 full）。仅单仓可指定名称。-C 和 --repo 不能同时使用。\n";
    else if (sub == "list")
        usage += "[--all] [--limit N]\n"
                 "  默认列出本仓看板。--all 列出本机所有看板。\n";
    else if (sub == "read")
        usage += "<看板> [--limit N]\n";
    else if (sub == "takeover")
        usage += "<看板> --controller 接管者\n"
                 "  保存返回的 lease_token，后续派工或结束时用作 --token。\n"
                 "  每次继续保留接管权都要在 dispatch 中传 --keep-open，否则本波结束后停跑。\n";
    else if (sub == "dispatch")
        usage += R"(<看板> --controller 接管者 [--token 令牌] [--keep-open]
  选用 --unit JSON（可重复）、--units-json JSON 或 --units-file 路径（- 读标准输入）。
  已接管时传入 --token。默认完成后停跑，需继续接管时每次派工都要传 --keep-open。
  退出码  0 全部成功  1 请求错误  4 有成员失败  130 中断
  示例  kilncode board dispatch demo --controller ops --unit '{"task":"检查接口","files":[]}' --json
)";
    else if (sub == "complete")
        usage += "<看板> --controller 接管者 --token 令牌\n";
    else if (sub == "approve")
        usage += "<看板> <approval_id> (--show | allow_once|allow_and_whitelist|reject [--note 说明])\n";
    else if (sub == "stop" || sub == "close")
        usage += "(<看板> | --all)\n  --all 停止并关闭本机所有活跃看板，不能和 -C 同用。\n";
    else if (sub == "resume")
        usage += "<看板> [看板...]\n";
    else
        throw Error("unknown board subcommand. Use kilncode board --help");

    if (sub == "list" || sub == "read")
        usage += "  --limit 控制每个看板显示的最近报告数（1..200，默认 20）。\n";
    if (sub == "open" || sub == "dispatch" || sub == "resume")
        usage += "  [--task 目标] [--mode full|auto] [--max-concurrent-units 1..32]\n"
                 "  [--executor 配置名] [--executor-effort 档位]\n";
    if (sub == "open" || sub == "dispatch") usage += "  [--approval-timeout 秒数（1..3600）]\n";
    if (sub != "open" && sub != "list") usage += "  <看板> 可用 session_id 或名称。\n";
    return usage + "  通用选项  -C 目录  --json\n";
}

inline void validate_board_cli(const BoardOptions& opt, const std::set<std::string>& flags) {
    const auto& sub = opt.subcommand;
    const auto n = opt.args.size();
    auto check = [&](bool arity_ok, std::initializer_list<std::string_view> allowed) {
        for (const auto& flag : flags) {
            if (flag == "--json" || flag == "-C") continue;
            if (std::find(allowed.begin(), allowed.end(), flag) == allowed.end())
                throw Error("board " + sub + " does not accept " + flag);
        }
        if (!arity_ok) throw Error(board_help(sub));
    };

    if (sub == "open") {
        check(n == 0, {"--repo", "--name", "--task", "--mode", "--executor", "--executor-effort",
                       "--max-concurrent-units", "--approval-timeout"});
        if (!opt.repos.empty() && flags.contains("-C"))
            throw Error("choose either -C or --repo for board open");
        if (opt.repos.size() > 1 && !opt.name.empty())
            throw Error("--name can only be used when opening a single repository");
    } else if (sub == "list")
        check(n == 0, {"--all", "--limit"});
    else if (sub == "read")
        check(n == 1, {"--limit"});
    else if (sub == "takeover")
        check(n == 1, {"--controller"});
    else if (sub == "complete")
        check(n == 1, {"--controller", "--token"});
    else if (sub == "dispatch") {
        check(n == 1, {"--controller", "--token", "--keep-open", "--unit", "--units-json",
                       "--units-file", "--task", "--mode", "--executor", "--executor-effort",
                       "--max-concurrent-units", "--approval-timeout"});
        if (flags.count("--unit") + flags.count("--units-json") + flags.count("--units-file") != 1)
            throw Error("board dispatch requires exactly one of --unit, --units-json, --units-file");
    } else if (sub == "approve") {
        if (opt.show)
            check(n == 2, {"--show"});
        else
            check(n == 3, {"--note"});
    } else if (sub == "stop" || sub == "close") {
        check(opt.all ? n == 0 : n == 1, {"--all"});
        if (opt.all && flags.contains("-C"))
            throw Error("board " + sub + " --all cannot be restricted with -C");
    } else if (sub == "resume")
        check(n > 0, {"--task", "--mode", "--executor", "--executor-effort",
                      "--max-concurrent-units"});
    else
        throw Error("unknown board subcommand. Use kilncode board --help");

    if ((sub == "takeover" || sub == "dispatch" || sub == "complete") && opt.controller.empty())
        throw Error("board " + sub + " requires --controller");
    if (sub == "complete" && opt.token.empty()) throw Error("board complete requires --token");
}

} // namespace kilncode
