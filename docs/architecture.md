# 实现边界与验证

[需求规格](requirements.md)保留了产品定义和推荐的技术选型。以下说明当前可执行文件的行为。

## 请求和事件

`src/core` 解析工作区、模型配置、显式角色（`RoleKind`）和每个角色的选择。`src/protocol` 提供可扩展认证注册表（`auth.{hpp,cpp}`）与 libcurl multi HTTPS/JSON/SSE 传输，在网络等待期间轮询控制接口。两种协议解码成相同的文本、用量和工具调用。收到完整结束标志后才执行工具。可重试故障最多发出五次请求，默认间隔为 1、2、4、8 秒。认证和参数错误直接返回。指挥官微内核按职责委托给 `ApprovalBroker`、`PermissionGate`、`ToolDispatcher`、`WaveScheduler` 和 `ApprovalConsoleHooks`。

同一用户状态目录下，每个项目由真实根路径的 SHA-256 前 16 个十六进制字符标识。Git 子目录会回溯到最近的仓库根。其他目录以启动目录为根。不会创建额外的 Git 工作树。

```text
~/.kilncode/
  config.json
  plugins/
  workspaces/<项目标识>/
    sessions/<代号>.jsonl
    sessions/<代号>.sub/wave-01-unit-1.jsonl
    file_journal.jsonl
    blackboard.jsonl
    objects/<sha256>
    run/<代号>.{meta.json,sock,lock,inbox.jsonl,whitelist.json}
    run/leases/
```

会话是单写者追加日志。除规格的 16 种核心事件外，`model_request` 保存重建请求所需的参数，`context_note` 保存战情板、收件箱和钩子输入，`upstream_retry`、`unit_error`、`turn_error` 记录异常。指令或工具表改变时追加 `session_meta`。`kilncode context <代号> --step N` 据此重建当时的模型输入，不含 HTTP 密钥。原始日志含用户代码与提供方返回的不透明块，本机持久保存，控制订阅不推送 `provider_opaque`。

跨协议重建时只回填同协议同 Profile 且未关闭思考模式的不透明项。工具调用 ID 和结果 ID 成对映射。恢复时先将不完整末行单独存为 `.partial` 并 `fsync`，再补齐未完成调用的未知结果。模型需要重新核实工具的副作用。

自动压缩优先参考提供方上报的用量，对未计量的新内容按文本估算（忽略 base64 `signature` / `encrypted_content` 密文）。事件写入时同步累计本地估算值。若上游缺失输入计数或上报值不到本地估算的四分之一，压缩和水位显示改用本地估算。这个阈值用于识别异常小的占位值，无法精确替代上游分词器。日志与统计始终保留上游原始用量。默认阈值为当前 Profile 的 80%。压缩提取最近目标、失败工具结果的头尾摘录、执行者摘要、变更和结论，追加本地摘要锚点，不发起额外模型请求。重建只使用最后一个锚点及其后的事件。摘要有长度限制，完整记录仍可查阅。自动压缩始终原样保留当前任务（以及准备请求时待发送的补充消息）。任务本身超过配置窗口时会报错，避免默默截掉末尾要求。`/compact` 主动追加锚点。

## 进程与文件

每个指挥官拥有独立的 UDS、收件箱和日志。自动标签在本地从首条任务提取。状态由同目录唯一临时文件原子替换，发现时同时校验 PID 和实例锁。收件箱通过精确行字节偏移与 `MailItem` 消费，避免 `_through` 污染与内联回复重复注入。一般消息在工具调用批次结束时注入。共享战情板在下一次推理前读取增量。战情板和文件租约按项目隔离，跨项目定向寻址共用同一用户的状态目录。

指挥官用 `spawn_unit` 接收单个任务或 `units` 数组。一批先校验槽位、候选模型、档位、模板和写入集合，再启动独立子进程。执行者仅得到任务、限定上下文、新的工具表和项目规则。子进程通过非阻塞 socketpair 汇报状态与裁决请求，并在 `fork` 后分离父进程常驻插件 FD。执行者之间不共享历史。已完成的派工随当前任务一起恢复，汇总时出现断流无需重跑整波。返工使用下一波全新编号。指挥官的 `/swarm` 要求至少完成一波成功派工。

| 参数 | 边界 |
| --- | --- |
| `files: []` | 只读，可在波次内通信 |
| `files: ["src/a.cpp"]` | 只允许内置编辑工具写入列出的精确路径，不提供 Shell |
| 省略 `files` | 可使用常规编辑和 Shell，适合独立构建、调查等工作 |
| `max_turns`、`timeout_sec` | 可在默认上限内缩短本次派工时长 |
| `profile`、`reasoning_level`、`preset` | 本次明确指定优先，仍受执行者候选池限制 |

执行顺序为前置钩子、权限判定与审批（`auto` 模式下工作区钩子同样需经授权）、资源租约、实际工具、文件变更记录、后置钩子。等待审批前不会占有工具所需的重操作租约。Shell 和插件用独立进程组。取消先发 SIGTERM，1.5 秒后仍存活则对整个进程组发 SIGKILL。执行者失败的详细原因通过结构化结果回到指挥官。即使只有部分成员成功，派工报告仍能按 JSON 读取。Responses 在失败的对象中加入 `tool_status`，Messages 使用原生的 `is_error`。

内置 `read_file` 对目录路径返回已排序的项目清单（跳过 `.git`/`.env` 等私有条目），对普通文件按 256 容量 LRU 记录已读版本。内置编辑用路径锁、纳秒级修改时间和 SHA-256 检查版本，支持 CRLF 文件无缝匹配与同目录原子替换。已有文件需先读，单文件限 1 MiB 文本。防区校验在线实例锁并提示目录前缀归属。Shell 和声明修改文件的插件在执行前后短时持有 `journal.lock`，结合 `(mtime, size, mode)` 增量扫描与并发日志偏移归因记录变更，不再在子进程运行期间阻塞其他并发编辑。对象归档 `objects/<sha256>` 通过临时文件 `fdatasync` + 原子 `rename` 写入。默认跳过 Git 元数据、密钥文件、状态目录、符号链接和常见构建及依赖目录。扫描跳过超过 64 MiB 或不可读的文件，单次最多保存 64 MiB 文本。二进制、超限或含已知密钥的内容不支持快照回滚。

`journal` 可以按兵团含其执行者，或按单个执行者过滤。`rollback` 先校验目标轮次的所有当前版本和快照，再逐文件恢复并在账本中写入 `rolled_back_turn`，连续执行 `rollback <代号>` 会依次回滚更早的未撤销轮次。`kilncode clean [代号]` 可清理已离线的历史兵团。多文件恢复没有文件系统级事务保证，外部写入、任意 Shell 或第三方插件不受操作系统沙箱限制。冲突后应重新读取文件，与修改者沟通，再合并和验证。

## 构建与测试

依赖以 CMake 为准。使用 POSIX 轮询与小型参数解析器，FTXUI 负责终端布局，cpp-httplib 提供本机控制台。静态网页资源与默认配置编译进可执行文件。与运行时无关的测试使用 Python 标准库启动真实程序、伪终端、回环模型服务和 UDS。浏览器测试单独用 Playwright。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure --no-tests=error
python3 tests/dashboard.py build/kilncode
```

最后一项需要 Node.js、Playwright 和 Chromium。可用 `CHROMIUM_BIN` 指向系统 Chromium。测试不使用个人密钥。离线构建可通过 `FETCHCONTENT_SOURCE_DIR_FTXUI` 和 `FETCHCONTENT_SOURCE_DIR_HTTPLIB` 提供与 [CMakeLists.txt](../CMakeLists.txt) 一致的源码目录。

| 套件 | 主要验证内容 |
| --- | --- |
| `kernel` | 上游档位、协议互转、分段 SSE、五次停机、日志修复、压缩、文件边界 |
| `collaboration` | 多终端、连续控制请求、跨项目回信、审批先决、锁与竞争写入、暂停和进程回收 |
| `swarm` | 异构并行、跨波次抢写、按执行者回滚、越权、超时、失败报告、返工编号与冷归档 |
| `extensions` | 加载与覆盖、常驻进程、钩子、模板与脚本生成 |
| `web` | 同源验证、订阅、裁决、后台续接和关闭 |
| `dashboard` | 实际页面操作、草稿、审批、模型及档位联动和窄屏布局 |
