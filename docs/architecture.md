# KilnCode 开发指南

## 一次任务如何运行

1. [main.cpp](../src/main.cpp) 解析参数和环境变量，确定项目目录。启动命令前从进程环境中移除 `KILNCODE_API_KEY`。
2. [agent.cpp](../src/agent.cpp) 维护会话循环。每轮把用户目标交给模型，逐个处理本次答复里的工具请求，把结果送回模型，直到拿到最终答复、超过步数或中断。
3. [protocol.cpp](../src/protocol.cpp) 从统一事件构建 Responses 或 Anthropic Messages 请求。[http.cpp](../src/http.cpp) 用 libcurl 发往配置的网关。只有收到完整答复才会开始执行工具。
4. [tools.cpp](../src/tools.cpp) 中的注册表提供名称、参数、权限和回调。工具拒绝与执行失败都返回给模型。[files.cpp](../src/files.cpp) 负责文本读写，[shell.cpp](../src/shell.cpp) 负责命令、超时和输出限制。

## 新增一个工具

先从 `kilncode scripts 关键词 --json` 找两三个真实用例。以只读的行数统计为例。

1. 在 `Files` 增加 `line_count`。复用 `checked` 和 `load`，定义空文件、末行无换行符和读取失败时的结果。
2. 在 `Tools::Tools` 的工具表内添加一项。

```cpp
{schema("line_count", "Count lines in a text file.", {{"path", path}}, {"path"}),
 Read, [this](const Json& a) { return Result{files_.line_count(a)}; }},
```

3. 只读工具使用 `Read`。写入工具要用 `Write`，并复用文件归属、版本检查及原子替换。能执行本机命令的能力必须受 `Shell` 权限限制。
4. 在 [CLI 测试](../tests/cli.py) 中要求本地模型服务发出调用，断言下一次请求带有正确结果。补一个越界路径或非法参数用例。涉及权限或并发时也更新[团队测试](../tests/teams.py)。

两种协议共用定义。终端统计从工具事件读取名称，新增普通工具无需改模型循环。

## 历史与请求

[session.cpp](../src/session.cpp) 把每个会话存为 `$KILNCODE_HOME/sessions/<ID>.jsonl`，目录权限为 0700，文件权限为 0600。主会话、成员和自动答复各有记录。`last` 指当前项目最近更新的主会话。成员和回复可按 ID 查看，不能直接当作主会话恢复。

| 事件 | 内容 |
| --- | --- |
| `session`、`setup` | 初始规则和工具定义，以及后续变化 |
| `user`、`assistant` | 任务、对外答复、调用参数和服务返回的用量 |
| `request` | 模型、协议、可用工具和本次选中的上下文范围 |
| `tool` | 调用 ID、状态、结果、耗时和实际写入标记 |
| `error` | 中断、步数上限或接口错误 |

[history.cpp](../src/history.cpp) 按步骤还原模型输入，不含认证头和模型内部推理。按约 256 KiB 的历史预算优先移除旧的完整轮次，单轮过长时省略较早的工具输出。本地日志仍保留当时的工具结果。工具输出单次上限约 24 KiB，内置文件工具处理 1 MiB 以内的文本。恢复时，结果缺失的调用标记为未知，不重新执行。

## 两层协作

[terminal.cpp](../src/terminal.cpp) 处理交互输入。[peers.cpp](../src/peers.cpp) 在 `agents/` 下用文件锁登记在线窗口，原子更新状态，通过带锁的 JSONL 信箱投递消息。普通留言不触发推理。每个问题最多引发一次自动回复会话，最多请求模型 5 次，工具仅限读文件、搜索和列目录。

[swarm.cpp](../src/swarm.cpp) 接收 Leader 的 `delegate` 请求。每批成员在 `swarms/<批次 ID>/` 下拥有独立的通信地址。各成员在同一个工作目录中用独立进程运行。没有分配文件的成员只读。成员写入需同时满足分配路径、授权和文件版本条件。Leader 等所有成员退出，接收每人的会话 ID、实际变动文件、未解决的错误和消息，再进行验收。

指定名字查询终端时，`/status ci` 和 `list_agents({"name":"ci"})` 会读取对应批次成员的最新状态。查询不需要调用对方的模型。外层终端只能通过该终端名投递消息。若成员因中断退出，Leader 会在回收进程后修正它的状态。

目录锁在一个可写轮次内持有。当前目录使用排他锁，祖先目录使用共享锁，互不包含的项目可以并行运行。成员继承 Leader 的锁，并按文件分工。锁只协调本机遵守相同约定的程序。

## 验证

按 [README](../README.md) 构建后，在项目根目录运行以下命令。

```sh
ctest --test-dir build --output-on-failure
python3 tests/cli.py build/kilncode CLI.test_responses_tools_resume_and_context
python3 tests/teams.py build/kilncode Teams.test_two_swarms_can_reuse_worker_names_without_crosstalk
```

测试使用临时目录、真实 CLI、伪终端和回环 HTTP 服务，不使用真实模型密钥。完整的项目验收还需要 Node.js 24 和同级目录下的 dsh-osc。版本与命令见[验证流程](../.github/workflows/verify.yml)。
