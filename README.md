# KilnCode

代码流水线从一个终端开始。KilnCode 是用 C++20 写的编程助手，可以读项目、改文件、运行检查，并把过程留在本机。用一段时间后，先看它反复写了哪些临时脚本，再决定把什么做成工具。

## 在 Linux 上开始

以下命令适用于 Debian 12+、Ubuntu 24.04 和使用这些发行版的 WSL2。需要 C++20 编译器、CMake、libcurl 和 nlohmann/json。运行时不需要 Python 或 Node.js。

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake libcurl4-openssl-dev nlohmann-json3-dev python3
git clone https://github.com/hewenyu/kilncode.git
cd kilncode
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 2
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
```

在 Bash 中输入密钥。输入时不会回显，命令历史也不会记录这个值。每个新终端都需要能读到这个环境变量。

```bash
read -rsp 'API key> ' KILNCODE_API_KEY
echo
export KILNCODE_API_KEY
kilncode --read-only "读一下这个项目，指出工具定义和模型请求分别在哪里"
kilncode --name dev
```

默认模型是 `deepseek-v4.1-flash`，网关是 `https://2api.i6dc.com`。用 `kilncode --protocol anthropic` 切换协议。默认的 Responses 和 Anthropic Messages 都支持流式输出及多轮工具调用。

## 一个窗口内分工

在项目根目录启动 `kilncode`，然后输入下面这行。Leader 会检查项目，给 2 到 4 个成员分配任务，等它们回报后再检查结果。

```text
/swarm 修复导入器的空行处理。让一名成员改实现，另一名成员写回归测试。双方先确认约定，最后由你跑测试。
```

所有成员直接读写同一目录，能互相发消息。Leader 按具体文件分配写权限。路径重叠会在启动成员前被拒绝。成员修改已有文件必须先读，发现内容已经改变就停下重读。每次写入的确认提示会排队显示。成员不能运行 Shell。Leader 可以在派工前或成员全部退出后执行命令。

也可以单次执行 `kilncode --read-only swarm "并行检查接口定义和调用方，汇总不一致之处"`。蜂群会同时发出多路模型请求。每个参与者单独使用上下文和额度。

## 多个窗口之间联系

在同一台机器、同一系统用户下分别打开三个终端，目录换成你的实际项目。每个窗口都能独立工作，也能启动自己的蜂群。

| 窗口 | 启动命令 |
| --- | --- |
| CI 项目 | `kilncode -C ~/work/ci --name ci` |
| CD 项目 | `kilncode -C ~/work/cd --name cd` |
| 协调窗口 | `kilncode -C ~/work --name hub --read-only` |

在第三个窗口输入以下命令。

```text
/agents
/status ci
@ci 构建包叫什么？保留多久？
@cd 你要接收哪个文件和环境变量？
/msg cd 我会在确认产物后再通知你。
/inbox
```

- `/agents` 列出所有终端。`/status ci` 展开 CI 项目当前的任务和进度。如果这轮启动了蜂群，还会显示最近一批成员的任务、状态、可写文件和实际改动。即使终端已退出，最后一次进度仍可查。在普通命令行里可以用 `kilncode agents ci --json` 读取同样的信息。
- `@名字 问题` 会在对方空闲时发起独立的只读模型对话，并把答案送回来。忙碌或离线时问题留在信箱，重新打开同名终端会处理。只想留言就用 `/msg`。
- 也可以直接对模型说“联系 ci 和 cd，等他们答复后核对交接条件”。其他终端能看分工，发消息时只联系该终端的 Leader。各蜂群的内部信箱互相独立，可以使用相同的成员名。
- 终端名可用英文字母、数字、下划线和连字符，最多 40 个字符。省略 `--name` 时按目录名分配。同名终端不能同时在线，已用名字绑定原项目。

## 从使用记录里找新工具

在原项目目录执行以下命令。离线查询不需要密钥。

```bash
kilncode sessions
kilncode stats
kilncode scripts csv
kilncode show last
kilncode context last --step 2
kilncode --resume last "继续上次的任务"
```

`stats` 汇总工具、命令类型和成功、出错、拒绝、未知次数。用 `scripts` 查看完整 Shell 命令和写出的脚本，可按任务、代码、路径或会话 ID 筛选。找到感兴趣的记录后，把 `last` 换成该记录的会话 ID，`--step` 换成显示的步骤号。省略步骤号会显示最近一次请求。

例如，多次出现读取 CSV、选一列再求和的 Python 脚本时，先比较输入格式、缺失值处理和失败样例，再按[新增工具指南](docs/architecture.md)实现。可用 `kilncode scripts --json` 和 `kilncode show --json` 导出 JSONL 做自己的统计。

## 配置与权限

| 环境变量 | 默认值或用途 |
| --- | --- |
| `KILNCODE_API_KEY` | 调用接口所需的密钥 |
| `KILNCODE_BASE_URL` | `https://2api.i6dc.com`，可带 `/v1`。除本机回环地址外要求 HTTPS |
| `KILNCODE_MODEL` | `deepseek-v4.1-flash` |
| `KILNCODE_PROTOCOL` | `responses`，可设为 `anthropic` |
| `KILNCODE_HOME` | `~/.kilncode`，终端之间通信需要共用这个目录 |

- 默认逐次确认文件写入和 Shell。没有交互终端时拒绝这些操作。`--read-only` 禁用改文件和执行命令，保留已启用的本机通信。
- **Shell 没有系统沙箱**，获准的命令拥有当前用户的权限，可以访问项目外的文件和网络。`--yes` 会跳过审批，仅用于你信任的任务与目录。成员始终不能运行 Shell。
- 写锁协调同一目录及其父子目录中的 KilnCode 写入任务。外部编辑器、其他程序和跨文件逻辑冲突仍需人工复核。失败时保留已经完成的修改，可用 `git diff` 检查。
- 请求会把项目根目录的 `AGENTS.md`、相关对话和工具结果发送给配置的模型服务。本地会话、终端状态和消息可能包含源代码与敏感信息。程序会遮盖当前 API 密钥，其他敏感内容需要自行检查。
- `--no-save` 关闭本次会话记录和终端注册，不能与 `--name`、会话恢复或蜂群合用。它不影响文件工具的写入权限。
- `--max-steps` 限制每个 Agent 每轮的模型请求次数，默认 24。用 `Ctrl+C` 中断，`/new` 开新会话，`/help` 查看命令。

[代码结构与扩展](docs/architecture.md) · [项目约定](AGENTS.md) · [第三方说明](THIRD_PARTY.md)
