# 实现边界与验证

[需求规格](requirements.md)保留了产品定义和推荐的技术选型。以下说明当前可执行文件的行为。

## 请求和事件

`src/core` 解析工作区、模型配置、显式角色（`RoleKind`）和每个角色的选择。`src/protocol` 提供可扩展认证注册表（`auth.{hpp,cpp}`）与 libcurl multi HTTPS/JSON/SSE 传输，在网络等待期间轮询控制接口。两种协议解码成相同的文本、用量和工具调用。收到完整结束标志后才执行工具。可重试故障（断流、超时、HTTP 408/429 及不含 501/505 的 5xx）最多有五次尝试。自动发现成功后同一次尝试内即可提交模型请求，因此可能累计六个 HTTP 请求（例如[发现三次、生成三次](../tests/protocols.py)），默认指数退避基准为 1、2、4、8 秒并施加 ±20% 随机抖动（封顶于 `max_delay_ms`，默认 16 秒）；若上游返回 `Retry-After`（秒数或 HTTP 日期）或 `retry-after-ms`，优先按其等待并受 `max_delay_ms` 封顶。认证和参数错误直接返回。自动发现和模型调用共享重试次数。管道只输出已确认的最终答复；CLI 退出码中 `0` 为成功、`1` 为一般错误、`3` 为五次尝试耗尽后停机、`130` 为中断。交互终端提示失败尝试的草稿作废，网页按重试事件清除草稿。指挥官微内核按职责委托给 `ApprovalBroker`、`PermissionGate`、`ToolDispatcher`、`WaveScheduler` 和 `ApprovalConsoleHooks`；交互斜杠命令分发（`Corps::command`）归入 `src/corps/control.cpp`，`src/tui/app_ui.cpp` 仅负责终端渲染与按键读取。

同一用户状态目录下，每个项目由真实根路径的 SHA-256 前 16 个十六进制字符标识。Git 子目录会回溯到最近的仓库根。其他目录以启动目录为根。不会创建额外的 Git 工作树。

```text
~/.kilncode/
  config.json
  plugins/
  workspaces/
    .names.lock
    <项目标识>/
      sessions/<代号>.jsonl
      sessions/<代号>.sub/wave-01-unit-1.jsonl
      file_journal.jsonl
      file_journal.pending    # 仅在受管修改待确认时存在
      blackboard.jsonl
      objects/<sha256>
      run/<代号>.{meta.json,sock,lock,inbox.jsonl,whitelist.json,policy.lock,stderr.log}
      run/<代号>.wave-01/     # 活跃波次执行者的临时信箱目录，结案或恢复后清理
      run/leases/{journal.lock,scan.lock,<sha256>.lock,git-write.lock,pkg-install.lock,build-test.lock}
```

会话是单写者追加日志。除规格的 16 种核心事件外，`model_request` 保存重建请求所需的参数，`context_note` 保存战情板、收件箱和钩子输入，`upstream_retry`、`unit_error`、`turn_error` 记录异常。指令或工具表改变时追加 `session_meta`。`kilncode context <代号> --step N` 据此重建当时的模型输入，不含 HTTP 密钥。原始日志含用户代码与提供方返回的不透明块，本机持久保存，控制订阅不推送 `provider_opaque`。

跨协议重建时只回填同协议、同 Profile、同模型且未关闭思考模式的不透明项。工具调用 ID 和结果 ID 成对映射。恢复时先将不完整末行单独存为 `.partial` 并 `fsync`（含父目录同步），再补齐未完成调用的未知结果。模型需要重新核实工具的副作用。共享的变更账本、收件箱和战情板在写锁（`LOCK_EX`）内按最后一个换行定位已提交的边界，读取侧使用共享锁（`LOCK_SH`）和 `O_NOFOLLOW | O_CLOEXEC` 并限制单行上限。追加前先隔离残行，写入失败则截回该边界。读到已换行的损坏记录仍报告原始字节偏移，不跳过坏行；空闲轮询读取收件箱失败时只告警退避而不写伪造的 `turn_error`。

续接时用快照的 `seq` 定位日志中尚未反映的事件。新任务从 `user_input` 开始，`assistant_output.final` 区分最终答复和带工具调用的中间响应。这样即使快照落后，已确认的答复也不会再次请求模型。启动失败时仅自动移除本次新建、文件标识未变且仍为空的日志。若启动事件已写入，首次快照却未发布，可在原项目内用 `show` 查阅，再用 `resume` 显式恢复。缺失快照且包含后续任务的历史保留供核对，程序不会猜测进度。

自动压缩优先参考提供方上报的用量，对未计量的新内容按文本估算（忽略 base64 `signature` / `encrypted_content` 密文）。事件写入时同步累计本地估算值。若上游缺失输入计数或上报值不到本地估算的四分之一，压缩和水位显示改用本地估算。这个阈值用于识别异常小的占位值，无法精确替代上游分词器。日志与统计始终保留上游原始用量。默认阈值为当前 Profile 的 80%。压缩提取最近目标、失败工具结果的头尾摘录（按 UTF-8 字符边界切分）、执行者摘要、变更和结论，追加本地摘要锚点，不发起额外模型请求。重建只使用最后一个锚点及其后的事件。摘要按本地 `estimate()` 估算 Token 数扣减预算，始终计入 `setup_tokens_`，完整记录仍可查阅。自动与手动压缩都保留当前任务及上一次模型答复后尚未送达的补充消息；若目标已完成（`goal_completed`），回放时将目标留在摘要原时序位置。新任务不会使先到的留言失效。若任务、待发送消息和工具合计超过配置窗口，推理前会提示分批处理。`/compact` 主动追加锚点。

## 进程与文件

每个指挥官拥有独立的 UDS、收件箱和日志。自动标签在本地从首条任务提取。关键状态快照（`.meta.json`）、持久白名单（`.whitelist.json`）与待确认账本（`file_journal.pending`）均由同目录唯一临时文件（`O_CREAT | O_EXCL`）原子替换，并在落盘前 `fsync` 文件及同步父目录；发现时同时校验 PID 和共享实例锁（`LOCK_SH`），单条损坏或正在清理的元数据文件会被隔离跳过，崩溃回收时同步清空 `pid`。收件箱通过精确行字节偏移与 `MailItem` 消费，避免 `_through` 污染与内联回复重复注入。一般消息在工具调用批次结束时注入。共享战情板在下一次推理前读取增量。战情板和文件租约按项目隔离，跨项目定向寻址共用同一用户的状态目录。

指挥官用 `spawn_unit` 接收单个任务或 `units` 数组。一批先校验槽位、候选模型、档位、模板、任务与上下文长度（单条 `task` 限 32 KiB、`context` 限 64 KiB）和写入集合，清空同波残留目录后再通过 `posix_spawn` 启动新的 `kilncode --internal-worker-fd <fd>` 进程（标准流重定向至 `/dev/null`），经非阻塞 socketpair 发送初始化 JSON（含密钥与配置，不经命令行或环境泄露）并汇报状态与裁决请求。执行者之间不共享历史。单成员管道断开或损坏帧仅隔离该成员，不连坐强杀健康兄弟执行者。已完成的派工随当前任务一起恢复，汇总时出现断流无需重跑整波。返工使用下一波全新编号。指挥官的 `/swarm` 要求至少完成一波成功派工，或在中断/部分失败波次后执行核实工具再结案。后续波次失败不会抹去已有成功记录，失败原因仍保留在报告中。

派工事件带有调用编号、波次编号与成员代号。如果成员报告已经写入但外层调用没有提交结果，续接会根据原任务清单重建报告，同时清理残留 `run/<代号>.wave-*` 目录。缺少成员时列出 `missing` 并要求核实，避免强制重派。波次报告超 24 KiB 时按阶压缩，优先保留 `name`、`actor`、`ok`、`process_ok`、`upstream_failed` 与限量 `changes`/`risks`。执行者退出状态 `process_ok` 与任务结果 `ok` 分开记录。业务插件失败和 `shell` 失败按命令/参数独立记入 `risks`，只有同一插件同参数或同一 `shell` 命令重试成功才清除对应风险。

| 参数 | 边界 |
| --- | --- |
| `files: []` | 只读，可在波次内通信 |
| `files: ["src/a.cpp"]` | 只允许内置编辑工具写入列出的精确路径，不提供 Shell |
| 省略 `files` | 可使用常规编辑和 Shell，适合独立构建、调查等工作 |
| `max_turns`、`timeout_sec` | 可在默认上限内缩短本次派工时长 |
| `profile`、`reasoning_level`、`preset` | 本次明确指定优先，仍受执行者候选池限制 |

执行顺序为前置钩子、权限判定与审批（`auto` 模式下工作区钩子同样需经授权）、资源租约、实际工具、文件变更记录、后置钩子。等待审批前不会占有工具所需的重操作租约。Shell 和插件用独立进程组。执行者通过现有通信通道登记和注销子进程组。取消时指挥官同时向执行者及其已登记的组发 SIGTERM，共用 1.5 秒宽限期，再对残留组发 SIGKILL。执行者失败的详细原因通过结构化结果回到指挥官。即使只有部分成员成功，派工报告仍能按 JSON 读取。Responses 在失败的对象中加入 `tool_status`，Messages 使用原生的 `is_error`。

内置 `read_file` 对目录路径返回已排序的项目清单（按大小写无关规则跳过 `.git`/`.env`/`.kiln-write-*` 等私有或临时条目），对普通文件按 256 容量 LRU 记录已读版本。内置编辑用路径锁、纳秒级修改时间和 SHA-256 检查版本，支持 CRLF 文件无缝匹配（含单行匹配时的多行替换）与同目录原子替换（发布前先 `fchmod` 和 `fsync` 临时文件，发布后同步父目录）；已有路径按磁盘实际大小写规范化，避免在大小写不敏感文件系统（如 macOS APFS）上分裂路径锁、已读版本或账本记录。已有文件需先读，单文件限 1 MiB 文本。防区校验在线共享实例锁并提示目录前缀归属。

### 文件归属与回滚

每次新建会话生成 `session_id`，写入会话事件、运行快照和账本。续接复用该值，同一波执行者继承指挥官的值。启动与 `clean` 依次取得命名锁和实例锁。清理保留实例锁文件，确认离线后才删除日志，最后移除元数据。等待锁期间若代号已经换代，续接会拒绝启动。

`kilncode journal <代号>` 按当前会话和执行者前缀过滤；省略代号时 CLI 查全项目历史（包括已清理的会话），交互终端中的无参 `/journal` 默认查当前兵团（传入代号可切换查看其他兵团）。旧版本缺少会话标识的记录仅供查阅。旧会话首次续接时获得新标识，后续修改可以回滚。`rollback` 只把原始修改作为还原依据，按 `rolled_back_owner`、`rolled_back_turn` 和文件路径记录撤销进度。文件最终状态与原始状态相同时写入 `unchanged` 标记，不计入实际改动数。重试只核对并恢复剩余路径，已完成的文件即使又被修改也不会被覆盖。终端撤销更早的轮次不会把当前轮一并标为已撤销。

- **受管修改**。内置编辑先取路径锁，再取 `journal.lock`。回滚从账本锁开始，核对所有目标的版本和快照后逐一恢复。两者都先归档可恢复的前后内容，核对已有对象，检查新对象的同步结果，按进程真实 `umask` 或回滚目标权限把变更与追加偏移原子写入工作区唯一的 `file_journal.pending`。临时文件在 `renameat`/`linkat` 前完成 `fchmod` 与 `fsync`，发布后同步父目录，再追加账本并移除待确认记录（事件发布在释放 `journal.lock` 之后进行，避免与只读查看形成跨进程死锁）。
- **中断恢复**。下一次修改或回滚时，持账本锁核对待确认记录。已有相同记录时去重。没有提交记录时，若当前内容和权限匹配后像则补记，匹配前像则清除未执行的意图。其他情况（包括目标变成符号链接或目录）保留现场并报冲突，阻止后续受管写入与回滚；但只读查看（`kilncode journal --json`、UDS `changes`）采用非阻塞只读核对，不会因待确认冲突或写锁竞争而卡死或报错，会继续输出已提交账本记录（并可附带待确认冲突状态）供排查。恢复过程不会重放文件操作。若工具报告 `changed=true` 和 `journal pending`，先检查磁盘与状态目录，再用 `kilncode journal --json` 核对。
- **扫描型修改**。Shell 和声明可写的插件在取得各自的资源租约后，共用每个工作区的一把 `scan.lock`，串行执行前扫、调用和后扫。仅在扫描与归因阶段持有 `journal.lock`。外部程序运行时仍可并发做受管编辑，后扫从前扫记录的最后一条完整账本偏移读取并发变更，并忽略被扫描器排除的构建/依赖目录路径以避免误判删除。扫描根据修改时间、状态变更时间、inode、大小和权限五元组（含 1 秒 racy-git 时间窗保护）复用文件快照，并通过 `openat(O_NOFOLLOW)` 读取常规文件。
- **扫描限制**。默认按大小写无关规则排除 Git 元数据、常见密钥文件（如 `.env*`、`.envrc`、`.npmrc`、`.netrc`、`.aws`、`.pypirc`，保留 `.env.example`）、临时写入文件（`.kiln-write-*`）、状态目录、`.DS_Store` 和常见构建及依赖目录。超过 64 MiB 或无法读取的文件保留存在信息，无法确认的一侧用 `unknown` 标记，只有确认不存在才用空摘要。链接和无法进入的目录也会阻止相关路径被误判为新建。每次扫描最多保存 64 MiB 变更文本。二进制、超限、含已知密钥或任一版本不明的变更不能自动回滚。

多文件恢复没有文件系统级事务保证。工作区外部程序不遵守应用内的锁，事后扫描也无法隔离任意第三方写入。遇到冲突先保留现场，与修改者核对后再合并和验证。

## 构建与测试

依赖以 CMake 为准。使用 POSIX 轮询与小型参数解析器，FTXUI 负责终端布局，cpp-httplib 提供本机控制台；SHA-256 在 macOS 上使用系统 CommonCrypto，在 Linux 上链接 OpenSSL `libcrypto`。静态网页资源与默认配置编译进可执行文件。与运行时无关的测试使用 Python 标准库启动真实程序、伪终端、回环模型服务和 UDS。浏览器测试单独用 Playwright。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure --no-tests=error
python3 tests/dashboard.py build/kilncode
```

最后一项需要 Node.js、Playwright 和 Chromium。可用 `CHROMIUM_BIN` 指向系统 Chromium；macOS 未设置时会自动探测系统 Chrome / Chromium / Edge。测试不使用个人密钥。离线构建可通过 `FETCHCONTENT_SOURCE_DIR_FTXUI`、`FETCHCONTENT_SOURCE_DIR_HTTPLIB` 和 `FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON`（或 `-DJSON_INCLUDE_DIR=...`）提供与 [CMakeLists.txt](../CMakeLists.txt) 一致的源码目录。

| 套件 | 主要验证内容 |
| --- | --- |
| `kernel` | 上游档位、协议互转、分段 SSE、五次停机、日志修复、压缩、文件边界 |
| `collaboration` | 多终端、连续控制请求、跨项目回信、审批先决、锁与竞争写入、暂停和进程回收 |
| `swarm` | 异构并行、跨波次抢写、按执行者回滚、越权、超时、失败报告、返工编号与冷归档 |
| `extensions` | 加载与覆盖、常驻进程、钩子、模板与脚本生成 |
| `web` | 同源验证、订阅、裁决、后台续接和关闭 |
| `rollback` | 同名会话与执行者、旧账本、错序撤销、归档失败和中断补记 |
| `scans` | 跨租约归因、超限与不可读版本、目录和链接变更 |
| `sessions` | 会话中断、回执、收件钩子、待发消息和首次启动失败 |
| `wave_recovery` | 波次重建、并发取消、插件输出和任务风险 |
| `protocols` | 断流、自动发现、历史重建、审核预算和用量统计 |
| `dashboard` | 列表和实时状态乱序、断流草稿、审批、模型及档位联动和窄屏布局 |
