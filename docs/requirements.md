> [!NOTE]
> **历史文档（已由现行实现文档替代）**：本文档保留最初的 v1 产品需求与技术蓝图。当前可执行文件的行为、配置、控制接口及实际技术栈（CMake FetchContent、POSIX 轮询、cpp-httplib、libyaml 等）请以 [实现边界与验证](architecture.md)、[模型配置](configuration.md)、[同机兵团与控制接口](control.md) 以及 [v1 硬化与技术栈对齐决策](../.agents/notes/implemented/architecture/2026-12-27-v1-hardening-and-stack-reconciliation.md) 为准。

# kilncode 需求规格与 C++20 技术架构文档（v1.0）

- **项目名称**：kilncode（CLI：`kilncode`）
- **仓库地址**：`https://github.com/hewenyu/kilncode`
- **实现语言**：C++20（面向 POSIX：Linux / macOS）
- **文档定位**：产品需求规格说明书（PRD）与 C++20 微内核架构、协议契约及分阶段开发蓝图

---

## 1. 项目定位与核心原则

**kilncode** 是一个**微内核、插件可自进化、同工作区多实例协同**的终端 AI Agent 与个人 Harness 框架。核心理念是不在初期堆砌臃肿的内置工具，而是先以极简内核投入真实开发，再从落盘上下文中提炼高频脚本与工作流，逐步“烧制”固化为个人专属插件。

### 核心原则与明确边界（Non-Goals）

- **同工作区直接协同，严禁 `git worktree`**：所有 Agent 实例共享同一份本地工作目录与构建环境，不做目录拷贝或分支隔离，统一通过底层文件与资源 Harness 防踩踏。
- **微内核 + 插件外长**：内核只沉淀跨兵团共用、无法靠外部脚本安全兜底的基础设施；高频工具、护栏逻辑与角色模板全部外置为插件，支持每个使用者改造属于自己的 Harness。
- **高自由度与可控安全并重**：默认信任 Agent 的自主推进能力，不设计繁琐的常规逐条审批；仅保留“完全权限”与“白名单 + 独立风控审计模型（拒绝时弹窗交由用户裁决）”两档模式。
- **显式确定性优先**：不做后台静默 Fallback 切模型；上游连续重试 5 次失败即安全停机并保留现场，交由用户显式决策。
- **上游驱动的能力适配**：推理/思考等级完全由各上游模型 Profile 数据驱动声明，不在内核写死全局档位，避免不同厂商能力差异导致的兼容问题。
- **本地纯文件与可观测底座**：运行态、会话与协作账本全部以轻量本地文件（JSONL / JSON / Unix Domain Socket）落盘，并从底层契约起为未来的**实时可视化图形界面**预留状态订阅与交互控制能力。

---

## 2. 系统架构总览：两级分形与微内核边界

kilncode 采用严格的**两级分形架构**：对外是多个平级自治的长驻 TUI（兵团），对内每个兵团可按需拉起一次性执行分队（蜂群）。

| 层级 | 角色定位 | 生命周期 | 上下文特征 | 权限与通信边界 |
| :--- | :--- | :--- | :--- | :--- |
| **L1：兵团（指挥官）** | 独立 TUI 主 Agent，负责规划、用户交互、任务拆解与跨兵团协同 | **长驻**（支持关闭或停机后 `resume` 续接） | 连续完整会话，支持自定义上限自动压缩与手动切换模型/思考等级 | 拥有完整调度权限与跨兵团双向通信能力 |
| **L2：蜂群（执行者）** | 兵团内部派生的一次性子 Agent 分队，面向单一明确任务执行 | **用完即毁**（交付即销毁，新任务新开） | 零历史干净起步，仅接收任务简报与局部切片 | **严禁继续向下派生**，禁止跨兵团发指令 |

### 微内核职责边界（固定内置）

1. 双协议流式适配、分角色模型/思考等级路由与 5 次重试停机引擎
2. 权限与风控拦截层（`full` / `auto` 白名单 + 风控模型审计 + 跨端弹窗审批）
3. 协议无关的 Canonical Events JSONL 存储、Session Resume 与自定义阈值自动压缩引擎
4. 多兵团自动发现、UDS 双向通信、共享战情板与两级蜂群调度器
5. 同工作区文件与资源 Harness（CAS 乐观锁、变更账本、软阵地、全局重操作租约）
6. 极简引导工具集（Bootstrap Tools）、插件加载器与面向图形 UI 的实时观测控制接口

---

## 3. 核心功能需求规格

### 3.1 双协议引擎、分角色模型路由与上游声明式思考等级

- **双协议原生兼容**：底层同时支持 **OpenAI Responses API** 与 **Anthropic Messages API** 的流式 SSE 解析、工具调用、推理块（Reasoning / Thinking）与错误处理；上层 Agent 循环完全协议无关。
- **Profile 抽象**：每个模型配置项独立封装 `protocol`（`openai_responses` / `anthropic_messages`）、`model`、`base_url`、鉴权环境变量、自定义 `context_limit` / `compact_ratio` 及该模型专属的 `reasoning` 能力表，兼容官方 API、中转网关与本地兼容服务。
- **指挥官与执行者独立选型**：用户分别为 **L1 指挥官** 与 **L2 蜂群执行者** 维护独立的可选模型池、默认模型及默认思考等级（例如指挥官可选 A/B、默认 A；执行者可选 C/D、默认 C），支持完全异构混跑。
- **上游声明式思考等级（Profile-Driven）**：
  - 不在内核硬编码固定档位枚举；每个 Profile 自行声明其上游实际支持的有序档位列表 `levels` 及 `default`：
    - 支持多档位：声明实际开放的子集（如仅 `["high", "max"]`，或 `["off", "low", "medium", "high", "max"]`）。
    - 单一锁定档位：列表仅 1 项（如仅 `["high"]`），视为上游强制锁定该档，不可关闭或切换。
    - 不支持思考等级：`levels` 为空（或省略 `reasoning`），请求不附加任何推理参数。
  - 每个档位直接绑定合并到上游请求体的 JSON 片段（`wire`）；协议适配器仅负责深度合并 `wire` 并兜底协议硬约束（例如 Anthropic 启用 `thinking` 且含 `budget_tokens` 时，自动确保 `max_tokens` 严格大于 `budget_tokens` 并剥离不兼容的采样参数 `temperature` / `top_p`）。
  - **强校验与切换联动**：
    - 配置加载时校验所有默认值均在目标 Profile 合法 `levels` 内，否则直接报错提示。
    - 运行时单独修改思考等级（`/effort` 或图形界面点选）若不在当前模型 `levels` 中，本地直接拒绝并返回当前模型允许列表。
    - 切换模型（`/use` 或图形界面切换）时若未显式指定新档位：当前档位 ID 存在于新模型中则沿用，否则自动对齐到新模型的 `default`（不支持推理则置空）并在界面与事件中明确提示。
- **用户选择的优先级从高到低排列**
  1. TUI 或图形界面运行时手动切换（`/model`、`/use`、`/effort` 或下拉框点选）
  2. CLI 启动参数（`kilncode --commander {p1} --commander-effort {lv1} --executor {p2} --executor-effort {lv2}`）
  3. 配置文件默认项（仓库级 `.kilncode/config.yaml` 在允许范围内覆盖全局 `~/.kilncode/config.yaml`）
- **执行模型由用户决定**。候选列表用于用户选择。每一波全部成员使用派工时选定的执行模型和档位。工具参数与 `preset` 模板无法改写这两项。运行中切换从下一波生效。
- **跨协议热切换兼容**：同一会话切换至另一协议的模型时，引擎从 Canonical Events 重建上下文，自动跳过不兼容的 `provider_opaque` 字段、规范化 `tool_call_id`，并按目标协议实时重编译全部工具 Schema。
- **5 次重连重试 + Fail-Stop（不做自动 Fallback）**：
  - 遇到断流、超时、HTTP 429 或 5xx 异常时，按指数退避最多重试 **5 次**。
  - **第 5 次仍失败则停止执行，绝不静默切换其他模型**：
    - **L1 指挥官失败**：兵团状态切为 `halted`，级联取消所有活跃 L2 执行者，强制释放全部已占用的全局租约，在 JSONL 追加 `corps_halted` 事件并在 TUI 与图形界面标红告警。
    - **L2 执行者失败**：该执行者立即销毁并释放资源，将上游失败原因封装为结构化结果回报给 L1 指挥官。

### 3.2 多兵团独立 TUI、自动命名与 Session Resume

- **多实例并行**：用户在同工作区手动开启多个独立 TUI（兵团 1、兵团 2、兵团 3……），各自独立推进任务并共享同一份工作区运行时状态。
- **双段自动命名**：
  - **不可变代号**：冷启动瞬间从本地无碰撞词表自动分配短代号（如 `iron-fox`、`red-hawk`）作为 `corps_id`，永久绑定 Socket、日志与账本。
  - **动态任务标签**：收到首条用户指令后异步提炼 2–4 词任务标签附加在代号后（如 `iron-fox [auth-api]`），用于标题栏、图形节点展示与跨兵团自然语言点名。
- **Session Resume**：
  - 支持通过 `kilncode resume {corps_id}` 或未来图形界面一键续接已关闭或 `halted` 的历史兵团。
  - 恢复时沿用原 `corps_id` 与标签，从对应 `.jsonl` 最近一次 `compaction` 锚点重建上下文，重新注册 UDS 上线并同步离线期间积压的战情板增量与未读跨兵团消息。

### 3.3 兵团内一次性蜂群（深度与并发硬约束）

- **阅后即焚生命周期**：
  1. **派发（Spawn）**：指挥官组装自包含任务简报与局部上下文切片，分配扁平 ID（`{corps_id}/wave-{n}/unit-{m}`）。
  2. **执行（Run）**：执行者从零历史干净起步，按执行者配置路由协议、模型与思考等级，文件变更照常受底层 Harness 管控。
  3. **回报（Report）**：返回结构化结果（结论摘要、修改文件清单、遗留风险或拆分建议、成功状态）。
  4. **销毁（Teardown）**：立即释放运行时内存、上下文、子进程树与租约；**返工一律新开执行者，不复活旧实例**。磁盘旁路 `.jsonl` 永久保留做冷归档。
- **并发深度硬锁死为 2 层**：强制 `max_depth = 2`（仅允许 L1 指挥官 → L2 执行者）。内核编译执行者工具 Schema 时直接剥离 `spawn_unit` 与跨兵团写指令工具，从机制上杜绝 L2 继续向下派生。
- **单指挥官最大并发数可控**：支持按兵团配置最大同时活跃执行者数量 `max_concurrent_units`（默认 3–4 个）。超额派生时内核直接拒绝并返回当前活跃槽位清单，由指挥官决定等待回收或缩减波次规模。
- **执行护栏**：每个执行者带默认 `max_turns` 与超时时间；用户中断或暂停指挥官时，内核级联终止其下所有存活执行者并回收租约。

### 3.4 按兵团配置的权限模式、风控模型与跨端弹窗审批

权限策略**按兵团粒度独立配置**，仅设两档：

| 权限模式 | 行为机制 | 适用场景 |
| :--- | :--- | :--- |
| **`full`（完全权限 / Dangerous）** | 不拦截工具调用、Shell 命令与跨兵团指令，全自动无摩擦推进 | 日常主力开发模式，授予兵团完全自主权 |
| **`auto`（白名单 + 风控模型审计）** | 1. 命中用户自定义**白名单**直接放行；2. 未命中白名单的操作提交独立**风控审核模型（Audit Model）**进行行为审计；3. 审计通过自动放行；4. **审计拒绝则挂起操作并向 TUI 与图形界面同步弹窗，由用户裁决** | 自动化推进同时需要独立风控模型守住高危操作底线的场景 |

- **风控拒绝后的跨端审批闭环**：
  - 挂起时兵团（或对应执行者）切入 `awaiting_approval` 状态并生成唯一 `approval_id`，将待审动作、参数、目标路径与风控拒绝理由同步推送到 **本兵团 TUI** 与 **控制面实时事件流**。
  - 用户在 TUI 或未来图形界面任意一端点击即生效（先决有效，另一端弹窗自动关闭）：
    - **放行本次（`allow_once`）**：覆盖风控意见立即执行。
    - **放行并加入白名单（`allow_and_whitelist`）**：放行本次并将规则写入白名单，后续同类操作免审。
    - **拒绝执行（`reject`）**：阻止执行，将拒绝决定、风控理由与可选补充说明作为 `tool_result` 返回给 Agent 促使其调整方案。
  - **防死锁硬规则**：权限校验、风控审计与弹窗等待必须发生在全局资源租约申请**之前**，避免等待用户点击期间长期锁死 `build-test` 或 `git-write`。
- **跨兵团指令一致性**：接收方兵团按自身权限模式处理外部发来的协作指令（`full` 直接入队执行，`auto` 经白名单/风控审计及弹窗闭环）。

### 3.5 自定义上下文上限与 80% 自动压缩

- **上下文窗口**。每个 Profile 可设置 `context_limit`。终端提供 128K、256K、512K、1M 与自定义值，256K 对应 256000 个 token。主力和执行共用同一配置时共享窗口和压缩比例。
- **阈值自动触发压缩**：会话上下文占用达到 `context_limit * compact_ratio`（默认 `0.80`）时自动执行上下文摘要压缩，在 JSONL 中追加一条 `compaction` 锚点事件。
- **无损落盘 + 手动触发**：压缩绝不删除或改写历史 JSONL 原始事件，确保事后复盘原料完整；同时保留 `/compact` 手动触发。

### 3.6 跨 TUI 双向通信与共享战情板

- **去中心化自动发现**：每个兵团在共享运行目录监听 Unix Domain Socket 并原子写入 `.meta.json`（PID、代号、标签、权限模式、模型与思考等级、实时状态、防区、活跃蜂群），扫描时按 PID 存活校验自动清理僵尸节点。
- **指挥官对外收口**：跨兵团交互只在 L1 指挥官之间进行。
- **控制面与对话面分离**：
  - **控制面（零 Token 消耗）**：查询快照、拉取最近轮次摘要、查文件改动列表、只读透视活跃蜂群、提交审批裁决、暂停/恢复/中止、热切模型/思考等级、订阅实时事件流。
  - **对话面（双向消息注入）**：点对点发送协作指令进入对方 Inbox 并在对方 TUI 高亮来源，支持 `normal`（当前 Tool Call 边界安全注入）与 `urgent`（高优打断提醒）。
- **共享战情板（`blackboard.jsonl`）**：低频高信噪比广播流（契约定稿、阵地变更、公共缺陷、阻塞告警），各兵团每轮推理前自动挂载增量摘要。

### 3.7 同工作区文件与资源管理 Harness

- **乐观锁（CAS 校验）**：读文件记录 `mtime + sha256`，写前校验版本；冲突则拒绝盲写并在 `tool_result` 中返回 diff 与最近修改者 ID。
- **变更归属账本（`file_journal.jsonl`）**：记录每次文件增删改的 `(actor, turn_id, path, before_hash, after_hash, patch)`，支持按兵团或执行者独立审查与精准回滚；对 Shell 工具引发的旁路文件改动做执行前后扫描补录。
- **软阵地声明（Territory Claim）**：声明当前负责的路径 glob；其他兵团越界修改时触发 Harness 提醒并建议先通过电台沟通，不做硬阻断。
- **重操作全局租约（Resource Lease）**：基于 POSIX `flock` 对 `git-write`、`pkg-install`、`build-test` 提供轻量具名互斥锁。

### 3.8 微内核引导工具与插件化自进化体系

- **极简内置引导工具（Bootstrap）**：初期仅内置 `read_file`、`edit_file`、`shell`，以及调度原语（`corps_list`、`corps_inspect`、`corps_send`、`blackboard_post`、`spawn_unit`）。
- **双层插件目录**：全局 `~/.kilncode/plugins/` 与仓库级 `{workspace}/.kilncode/plugins/`（优先级更高），一目录一插件（`plugin.json` + 任意可执行脚本/二进制）。
- **双执行模式**：默认 **One-shot**（短命进程 `stdin/stdout` JSON，脚本零门槛转正）；按需 **Daemon**（长驻 JSON-RPC，懒启动闲置回收）。
- **三类扩展插槽**：`tool`（LLM 主动调用）、`hook`（`pre_tool` / `post_file_edit` / `pre_turn` / `on_corps_msg`）、`preset`（角色模板与可选工具限制；模型与思考等级由用户配置决定）。
- **上下文沉淀闭环**：新开兵团可扫描历史 `sessions/*.jsonl`（含 `.sub/`），聚类高频重复 Shell 脚本并直接生成插件目录，经 `/reload` 热加载即刻生效。

---

## 4. C++20 技术栈与工程结构

### 4.1 编译器、构建系统与依赖选型

原则：**现代 C++20、依赖克制、零重型运行时、跨 Linux/macOS 原生编译**。

| 模块 | 推荐方案 | 选型理由 |
| :--- | :--- | :--- |
| **语言与编译器** | C++20（GCC 12+ / Clang 16+） | 完整支持 `std::format`、`std::span`、`std::jthread`、`std::filesystem`、概念约束 |
| **构建与依赖管理** | CMake 3.25+ + vcpkg（Manifest 模式）或 FetchContent | 统一管理跨平台依赖，CI 与本地编译一致 |
| **HTTP / HTTPS / SSE 流式** | `libcurl`（Multi Interface + OpenSSL） | 原生支持 HTTP/2、TLS、系统代理（HTTP/SOCKS5）、SSE 长流式断线检测与超时控制 |
| **异步事件循环与 UDS IPC** | Standalone `Asio`（无 Boost 依赖） | 轻量头文件库，统一驱动 Unix Domain Socket、定时器、子进程异步管道与事件广播 |
| **终端界面（TUI）** | `FTXUI` | 现代声明式 C++ TUI 库，原生支持 Flexbox 布局、状态栏、模态审批弹窗与 UTF-8 宽字符 |
| **JSON 编解码** | `nlohmann/json` | 覆盖配置、双协议报文、JSONL 与插件通信，支持 JSON 深度合并 |
| **CLI 参数解析** | `CLI11` | 轻量单头文件，支持子命令（`kilncode` / `kilncode resume` / `kilncode status` / `kilncode ls`） |
| **文件指纹哈希** | OpenSSL `EVP_sha256`（复用 libcurl 依赖） | 无需引入额外加密库，直接满足文件 CAS 与账本哈希 |
| **进程控制与全局锁** | POSIX `posix_spawn` + `setpgid` + `flock` | 进程组级联查杀防孤儿进程；内核级文件锁崩溃自动释放，零死锁风险 |
| **诊断日志与单测** | `spdlog` + `Catch2` | 内部调试日志独立输出，不污染 TUI 与 Canonical JSONL |

### 4.2 源码目录结构（`kilncode`）

```text
kilncode/
├── CMakeLists.txt
├── vcpkg.json
├── docs/
│   └── requirements.md
├── src/
│   ├── main.cpp                       # CLI 入口（kilncode / resume / status / ls）
│   ├── core/
│   │   ├── config.hpp / .cpp          # 全局+仓库配置合并、Profile、思考等级校验、白名单
│   │   ├── types.hpp                  # 通用 ID、CorpsState、错误码
│   │   └── workspace.hpp / .cpp       # repo-hash 计算与运行时目录初始化
│   ├── protocol/
│   │   ├── provider.hpp               # ProviderAdapter 抽象接口 + 流式回调
│   │   ├── http_sse_client.hpp / .cpp # 基于 libcurl multi 的 SSE 流式客户端
│   │   ├── responses_adapter.hpp/.cpp # OpenAI Responses API 编解码 + wire 合并
│   │   ├── messages_adapter.hpp/.cpp  # Anthropic Messages API 编解码 + budget/max_tokens 兜底
│   │   └── retry_policy.hpp / .cpp    # 固定 5 次指数退避重试控制器
│   ├── event/
│   │   ├── canonical_event.hpp / .cpp # 统一内部事件定义与序列化
│   │   ├── jsonl_store.hpp / .cpp     # Append-only 读写、原子刷盘与 Resume 重建
│   │   └── compactor.hpp / .cpp       # Token 估算、80% 阈值触发与摘要锚点生成
│   ├── harness/
│   │   ├── file_harness.hpp / .cpp    # CAS 乐观锁、读快照、原子写、变更账本
│   │   ├── lease_manager.hpp / .cpp   # 基于 flock 的 build-test/git-write/pkg-install 租约
│   │   ├── territory.hpp / .cpp       # 软阵地 glob 匹配与越界提醒
│   │   └── shell_runner.hpp / .cpp    # posix_spawn 进程组管理、超时、旁路文件扫描
│   ├── security/
│   │   ├── permission_gate.hpp / .cpp # full / auto 模式路由与白名单匹配
│   │   ├── audit_client.hpp / .cpp    # 独立风控审核模型调用封装
│   │   └── approval_broker.hpp / .cpp # approval_id 挂起、TUI/GUI 跨端竞争裁决
│   ├── corps/
│   │   ├── naming.hpp / .cpp          # 无碰撞冷启动代号池 + 异步任务标签生成
│   │   ├── uds_server.hpp / .cpp      # UDS 控制面 RPC、对话面 Inbox、实时事件流 Pub/Sub
│   │   ├── uds_client.hpp / .cpp      # 发现其他在线兵团与点对点通信
│   │   ├── blackboard.hpp / .cpp      # 共享战情板追加写与增量游标读取
│   │   └── commander.hpp / .cpp       # L1 指挥官主推理循环与 Fail-Stop 状态机
│   ├── swarm/
│   │   ├── executor.hpp / .cpp        # L2 一次性执行者（深度=2硬剥离、用完即毁）
│   │   └── wave_scheduler.hpp / .cpp  # max_concurrent_units 槽位控制与级联取消
│   ├── plugin/
│   │   ├── manifest.hpp / .cpp        # plugin.json 解析与双层目录扫描
│   │   ├── oneshot_runner.hpp / .cpp  # stdin/stdout JSON 短命进程执行器
│   │   ├── daemon_manager.hpp / .cpp  # 长驻 JSON-RPC 插件按需启停与闲置回收
│   │   ├── hook_bus.hpp / .cpp        # pre_tool / post_file_edit / pre_turn / on_corps_msg
│   │   └── registry.hpp / .cpp        # 工具统一注册表、Schema 编译与 /reload 热加载
│   ├── tools/
│   │   └── bootstrap_tools.hpp / .cpp # read_file / edit_file / shell / corps_* / spawn_unit
│   └── tui/
│       ├── app_ui.hpp / .cpp          # FTXUI 主界面（对话流、状态栏、蜂群面板）
│       ├── approval_modal.hpp / .cpp  # auto 模式风控拦截审批弹窗组件
│       └── command_router.hpp / .cpp  # /use /effort /compact /reload /corps /pause 命令
└── tests/
    ├── protocol_test.cpp
    ├── reasoning_schema_test.cpp
    ├── file_harness_test.cpp
    ├── uds_ipc_test.cpp
    └── approval_broker_test.cpp
```

### 4.3 运行时文件布局（工作区外部）

所有运行态与会话文件存放在工作区外，避免污染项目 `git status`：

```text
~/.kilncode/
├── config.yaml                        # 全局配置（Profiles、思考等级表、候选池、风控模型、白名单）
├── plugins/                           # 全局个人插件目录
└── workspaces/
    └── {repo-sha256-16}/              # 按 git 根目录或工作区规范路径哈希隔离
        ├── run/
        │   ├── iron-fox.sock          # 兵团双向通信、审批控制与实时事件订阅 UDS
        │   ├── iron-fox.meta.json     # 原子覆盖写入：状态、模型/思考等级、上下文水位、防区、蜂群
        │   └── leases/
        │       ├── build-test.lock
        │       ├── git-write.lock
        │       └── pkg-install.lock
        ├── blackboard.jsonl           # 工作区共享战情板
        ├── file_journal.jsonl         # 全工作区文件变更归属账本
        └── sessions/
            ├── iron-fox.jsonl         # 兵团主事件流（Append-only，支持 Resume）
            └── iron-fox.sub/          # 扁平一级旁路日志（已销毁 L2 执行者冷归档）
                ├── wave-01-unit-1.jsonl
                └── wave-01-unit-2.jsonl
```

---

## 5. 核心配置、数据协议与 C++20 接口规范

### 5.1 配置文件格式（`~/.kilncode/config.yaml`）

首次启动没有预置模型。使用 `/provider` 创建自定义服务。详见[可直接编辑的 YAML 示例](configuration.md)。下列结构展示高级字段。

```json
{
  "profiles": {
    "model-high-max-only": {
      "protocol": "openai_responses",
      "model": "gpt-5-pro",
      "base_url": "https://api.openai.com/v1",
      "api_key_env": "OPENAI_API_KEY",
      "context_limit": 262144,
      "compact_ratio": 0.80,
      "reasoning": {
        "default": "high",
        "levels": [
          { "id": "high", "label": "High", "wire": { "reasoning": { "effort": "high" } } },
          { "id": "max",  "label": "Max",  "wire": { "reasoning": { "effort": "xhigh" } } }
        ]
      }
    },
    "model-high-only": {
      "protocol": "openai_responses",
      "model": "o-series-fixed-high",
      "base_url": "https://api.openai.com/v1",
      "api_key_env": "OPENAI_API_KEY",
      "context_limit": 200000,
      "compact_ratio": 0.80,
      "reasoning": {
        "default": "high",
        "levels": [
          { "id": "high", "label": "High (Fixed)", "wire": { "reasoning": { "effort": "high" } } }
        ]
      }
    },
    "claude-sonnet": {
      "protocol": "anthropic_messages",
      "model": "claude-sonnet-4-5",
      "base_url": "https://api.anthropic.com",
      "api_key_env": "ANTHROPIC_API_KEY",
      "context_limit": 200000,
      "compact_ratio": 0.80,
      "reasoning": {
        "default": "medium",
        "levels": [
          { "id": "off",    "label": "Off",    "wire": {} },
          { "id": "low",    "label": "Low",    "wire": { "thinking": { "type": "enabled", "budget_tokens": 2048 } } },
          { "id": "medium", "label": "Medium", "wire": { "thinking": { "type": "enabled", "budget_tokens": 8192 } } },
          { "id": "high",   "label": "High",   "wire": { "thinking": { "type": "enabled", "budget_tokens": 16384 } } },
          { "id": "max",    "label": "Max",    "wire": { "thinking": { "type": "enabled", "budget_tokens": 32768 } } }
        ]
      }
    },
    "fast-no-reasoning": {
      "protocol": "openai_responses",
      "model": "gpt-5-nano",
      "base_url": "https://api.openai.com/v1",
      "api_key_env": "OPENAI_API_KEY",
      "context_limit": 128000,
      "compact_ratio": 0.80
    },
    "audit-guard": {
      "protocol": "openai_responses",
      "model": "gpt-5-mini",
      "base_url": "https://api.openai.com/v1",
      "api_key_env": "OPENAI_API_KEY",
      "context_limit": 32768,
      "reasoning": {
        "default": "low",
        "levels": [
          { "id": "low", "label": "Low", "wire": { "reasoning": { "effort": "low" } } }
        ]
      }
    }
  },
  "roles": {
    "commander": {
      "default": "claude-sonnet",
      "default_reasoning": "high",
      "candidates": ["claude-sonnet", "model-high-max-only", "model-high-only"]
    },
    "executor": {
      "default": "fast-no-reasoning",
      "default_reasoning": null,
      "candidates": ["fast-no-reasoning", "claude-sonnet", "model-high-max-only"]
    },
    "auditor": {
      "profile": "audit-guard",
      "reasoning": "low"
    }
  },
  "swarm": {
    "max_depth": 2,
    "max_concurrent_units": 4,
    "default_max_turns": 25,
    "default_timeout_sec": 300
  },
  "retry": {
    "max_attempts": 5,
    "base_delay_ms": 1000,
    "max_delay_ms": 16000
  },
  "corps_defaults": {
    "permission_mode": "full",
    "whitelist": {
      "shell_prefixes": ["git status", "git diff", "rg ", "ls ", "cat ", "cmake --build"],
      "allowed_tools": ["read_file", "corps_list", "corps_inspect"],
      "allowed_paths": ["."]
    }
  }
}
```

### 5.2 Canonical Event JSONL 规范

每行一条独立 JSON 对象，强制 `O_APPEND` 单行写入，支持外部兵团或图形界面实时 `tail`：

```json
{
  "seq": 42,
  "ts_ms": 1798384801123,
  "corps_id": "iron-fox",
  "actor": "iron-fox",
  "parent_seq": 41,
  "type": "tool_call",
  "protocol_origin": "anthropic_messages",
  "profile": "claude-sonnet",
  "model": "claude-sonnet-4-5",
  "reasoning_level": "high",
  "token_usage": { "input": 18420, "output": 412, "reasoning": 3650, "cached": 12000 },
  "payload": {
    "call_id": "call_01HXYZ",
    "name": "edit_file",
    "arguments": { "path": "src/auth.cpp", "old_str": "...", "new_str": "..." }
  },
  "provider_opaque": {
    "thinking_signature": "Eq0BC..."
  }
}
```

**核心事件类型**
- 会话与模型：`session_meta`、`model_switch`、`compaction`、`corps_halted`
- 推理与工具：`user_input`、`assistant_output`、`tool_call`、`tool_result`
- 风控与审批：`audit_decision`、`approval_requested`、`approval_resolved`
- 协同与蜂群：`corps_msg_in`、`corps_msg_out`、`subagent_spawn`、`subagent_started`、`subagent_result`
- 文件 Harness：`file_mutation`

### 5.3 UDS 双向通信与图形界面观测协议（NDJSON）

每个兵团的 `{corps_id}.sock` 采用换行分隔 JSON（NDJSON）帧协议，同时服务于**跨 TUI 兵团协同**与**未来可视化图形界面**：

- **控制面请求（零 Token 消耗）**：
  - `{"op":"snapshot"}` → 返回兵团完整快照（含在线元信息、状态、上下文水位、当前路由、全部候选模型与各自合法思考等级、活跃蜂群列表、待审批弹窗列表、最近改动文件）
  - `{"op":"subscribe"}` → 长连接订阅该兵团实时事件流（状态变化、工具调用、蜂群派生/销毁、审批弹窗推送、流式摘要）
  - `{"op":"tail_turns","limit":5}` → 拉取最近 N 轮压缩摘要，供兵团 3 零 Token 摸清态势
  - `{"op":"resolve_approval","approval_id":"apr_01","decision":"allow_once","note":""}` → 从 TUI 或图形界面提交审批裁决
  - `{"op":"control","action":"pause|resume|abort_tool"}` → 暂停、恢复或中止当前工具
  - `{"op":"switch_model","role":"commander|executor","profile":"model-high-max-only","reasoning_level":"max"}` → 远程热切换模型（`reasoning_level` 可省略，自动按规则对齐）
  - `{"op":"set_reasoning","role":"commander|executor","reasoning_level":"high"}` → 仅修改思考等级，不合法时返回错误及允许列表
- **对话面请求（注入 Agent 循环）**：
  - `{"op":"send_msg","from":"red-hawk","priority":"normal|urgent","content":"..."}` → 进入目标兵团 Inbox，`normal` 在当前 Tool Call 边界安全注入，`urgent` 触发高优打断提醒。

**`snapshot` / `.meta.json` 路由与动态选项载荷（供图形界面免硬编码渲染）：**

```json
{
  "routing": {
    "commander": {
      "profile": "model-high-max-only",
      "protocol": "openai_responses",
      "reasoning_level": "high",
      "available_levels": ["high", "max"]
    },
    "executor": {
      "profile": "fast-no-reasoning",
      "protocol": "openai_responses",
      "reasoning_level": null,
      "available_levels": []
    }
  },
  "candidates": {
    "commander": [
      { "profile": "claude-sonnet",       "protocol": "anthropic_messages", "default_level": "medium", "levels": ["off", "low", "medium", "high", "max"] },
      { "profile": "model-high-max-only", "protocol": "openai_responses",   "default_level": "high",   "levels": ["high", "max"] },
      { "profile": "model-high-only",     "protocol": "openai_responses",   "default_level": "high",   "levels": ["high"] }
    ],
    "executor": [
      { "profile": "fast-no-reasoning",   "protocol": "openai_responses",   "default_level": null,     "levels": [] },
      { "profile": "claude-sonnet",       "protocol": "anthropic_messages", "default_level": "medium", "levels": ["off", "low", "medium", "high", "max"] },
      { "profile": "model-high-max-only", "protocol": "openai_responses",   "default_level": "high",   "levels": ["high", "max"] }
    ]
  }
}
```

### 5.4 插件清单规范（`plugin.json`）

```json
{
  "name": "ctest_summary",
  "kind": "tool",
  "description": "运行 CTest 并仅返回失败用例与精简错误栈",
  "exec": "./run.py",
  "mode": "oneshot",
  "harness": {
    "lease": "build-test",
    "mutates_files": false,
    "timeout_sec": 120,
    "default_whitelisted": true
  },
  "input_schema": {
    "type": "object",
    "properties": {
      "regex": { "type": "string", "description": "过滤测试名正则" }
    }
  }
}
```

- 当 `"kind": "hook"` 时，通过 `"hook_point": "pre_tool | post_file_edit | pre_turn | on_corps_msg"` 声明挂载点；`stdin` 收到上下文 JSON，`stdout` 返回 `{"action":"continue|block|inject","message":"..."}`。
- 当 `"kind": "preset"` 时，定义 `system_prompt` 和可选的 `allowed_tools`，供 L1 派生 L2 蜂群执行者时选用。

### 5.5 核心 C++20 接口骨架

```cpp
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

namespace kilncode {

enum class ProtocolKind { OpenAIResponses, AnthropicMessages };
enum class PermissionMode { Full, Auto };

enum class CorpsState {
    Idle,
    Thinking,
    ToolRunning,
    Auditing,
    AwaitingApproval,
    Paused,
    Halted
};

struct ReasoningLevelSpec {
    std::string id;          // 如 "off" / "low" / "high" / "max" / 任意上游自定义标识
    std::string label;       // TUI / GUI 展示名称
    nlohmann::json wire;     // 深度合并到上游请求体的 JSON 片段（可为空对象）
};

struct ReasoningSchema {
    std::string default_level;                  // 空字符串表示该模型不支持思考等级选择
    std::vector<ReasoningLevelSpec> levels;     // 空表示不支持；单元素表示锁定固定档位

    bool supported() const { return !levels.empty(); }
    bool is_fixed() const { return levels.size() == 1; }

    const ReasoningLevelSpec* find(std::string_view id) const {
        for (const auto& lv : levels) {
            if (lv.id == id) return &lv;
        }
        return nullptr;
    }

    // 切换模型时解析最终生效档位：支持沿用则保留，否则回落到新模型 default_level
    std::optional<std::string> resolve_on_switch(
        const std::optional<std::string>& current) const {
        if (!supported()) return std::nullopt;
        if (current && find(*current)) return *current;
        return default_level;
    }
};

struct ModelProfile {
    std::string name;
    ProtocolKind protocol;
    std::string model;
    std::string base_url;
    std::string api_key_env;
    uint32_t context_limit = 200000;
    double compact_ratio = 0.80;
    ReasoningSchema reasoning;
    nlohmann::json extra;
};

struct RoleRuntimeConfig {
    std::string profile_name;
    std::optional<std::string> reasoning_level; // nullopt 表示当前模型无思考等级
};

struct StreamDelta {
    enum class Kind { Text, Reasoning, ToolCallDelta, ToolCallDone, Usage, Done, Error };
    Kind kind;
    std::string text;
    std::string call_id;
    std::string tool_name;
    std::string args_fragment;
    uint32_t input_tokens = 0;
    uint32_t output_tokens = 0;
    uint32_t reasoning_tokens = 0;
    uint32_t cached_tokens = 0;
    bool retryable = false;
};

struct ProviderRequest {
    ModelProfile profile;
    std::optional<std::string> reasoning_level;
    uint32_t min_output_tokens = 4096;          // Anthropic 启用 budget_tokens 时的输出保底
    std::string system_prompt;
    nlohmann::json canonical_history;           // 适配器内部翻译为 Responses 或 Messages 报文
    nlohmann::json tool_schemas;                // 标准 JSON Schema，适配器内部编译
};

class ProviderAdapter {
public:
    virtual ~ProviderAdapter() = default;
    // 由上层 RetryPolicy 包装固定最多 5 次指数退避重连，失败则进入 Fail-Stop
    virtual bool stream_turn(
        const ProviderRequest& req,
        const std::function<void(const StreamDelta&)>& on_delta,
        std::stop_token st) = 0;
};

enum class ApprovalDecision { AllowOnce, AllowAndWhitelist, Reject };

struct ApprovalRequest {
    std::string approval_id;
    std::string corps_id;
    std::string actor;
    std::string tool_name;
    nlohmann::json arguments;
    std::string audit_reason;
};

class ApprovalBroker {
public:
    // 挂起当前执行者/指挥官，同时向 TUI 与 UDS 订阅者广播弹窗事件；先决有效
    ApprovalDecision wait_for_decision(const ApprovalRequest& req, std::stop_token st);
    // 可由 TUI 线程或 UDS 控制面线程调用
    bool resolve(const std::string& approval_id, ApprovalDecision decision, std::string note);
};

} // namespace kilncode
```

---

## 6. 交互指令与关键工程防坑指南

### 6.1 CLI 与 TUI 核心交互

- **CLI 常用命令**：
  - `kilncode`：在当前工作区启动一个新兵团 TUI（自动分配代号）。
  - `kilncode --commander {p1} --commander-effort {lv1} --executor {p2} --executor-effort {lv2} --mode full|auto`
  - `kilncode resume {corps_id}`：续接历史兵团会话。
  - `kilncode ls` / `kilncode status`：查看当前工作区全部在线与可 Resume 兵团态势。
- **模型选择**。`--model` 优先匹配完整上游 ID，`--profile` 明确指定本地配置。独立审核默认跟随主力，显式配置 `roles.auditor` 后使用指定配置。
- **全屏回看**。支持鼠标上报的终端可用滚轮浏览会话和选择列表。编辑时用 PgUp、PgDn 翻页，End 返回底部。退出、挂起或后台移交时恢复宿主终端。
- **TUI 斜杠命令**：
  - `/provider` 连接自定义服务，只保存选定的主力和执行模型。已有服务通过刷新或手填逐个添加模型，确认前先设置上下文窗口和压缩比例。
  - `/model` 在本地候选中按角色选择模型和档位，支持多词同时匹配，从强度页返回时保留筛选和焦点。
  - `/use commander {profile} [level]`、`/use executor {profile} [level]`：热切换模型及可选思考等级。
  - `/effort commander {level}`、`/effort executor {level}`：仅调整思考等级（带本地合法性校验）。
  - `/compact`：手动触发上下文压缩。
  - `/reload`：热重载全局与仓库插件目录。
  - `/corps`：查看同工作区其他在线兵团与战情板摘要。
  - `/pause` / `/resume`：暂停或恢复当前兵团调度。
- **TUI 状态栏与图形界面展示**：
  - 状态栏示例：`iron-fox [auth-api] | CMD: model-high-max-only(high) | EXEC: fast-no-reasoning(-) | CTX: 112K/262K | AUTO`
  - 未来图形界面中，切换模型下拉框时根据 `candidates` 动态联动思考等级控件：多档位展示下拉选项、单档位锁定显示（Fixed）、无档位自动置灰隐藏。

### 6.2 权限、审批与全局租约的严格执行顺序

所有工具（内置或插件）在 Harness 管道中必须严格按以下顺序执行，杜绝死锁与状态脏写：

1. **Hook 预处理**：触发 `pre_tool` Hook（参数校验或自定义拦截）。
2. **权限与风控门禁**：
   - `full` 模式直接放行。
   - `auto` 模式先查白名单；未命中则切入 `Auditing` 调用风控审核模型；风控拒绝则切入 `AwaitingApproval`，通过 `ApprovalBroker` 同步推给 TUI 与 UDS 订阅端阻塞等待裁决。
3. **申请全局租约（如声明了 `lease`）**：在审批通过**之后**才调用 `flock` 持有 `build-test` / `git-write` / `pkg-install` 锁，并用 RAII Guard 保证任何异常或取消均自动释放。
4. **文件 Harness 保护与执行**：文件写工具执行 CAS 校验；Shell 或 `mutates_files=true` 的插件执行前后扫描工作区变更补录 `file_journal.jsonl`。
5. **Hook 后处理**：触发 `post_file_edit`（如自动运行 `clang-format` / 编译检查并将报错拼回 `tool_result`）。

### 6.3 POSIX 进程组级联取消（杜绝孤儿进程）

无论是用户取消、L2 执行者超时，还是触发 5 次重试失败进入 `halted`：
- 拉起 `shell` 或 One-shot 插件时，通过 `posix_spawnattr_setflags(..., POSIX_SPAWN_SETPGROUP)` 将子进程放入独立进程组（PGID 等于子进程 PID）。
- 取消时直接 `kill(-pgid, SIGTERM)`，等待 1.5 秒未退出则 `kill(-pgid, SIGKILL)`，确保孙进程彻底清理，不残留占锁进程。

### 6.4 跨协议热切换时的上下文重建规则

从 Canonical Events JSONL 重建下一次请求体时，必须遵守三条规则：
1. **锚点截断**：仅从最近一条 `compaction` 事件开始往后拼接，降低重建开销。
2. **透传过滤**：仅当历史事件的 `protocol_origin` 与当前目标 `ModelProfile::protocol` 一致时，才回填 `provider_opaque`；跨协议时自动忽略透传字段，仅保留标准文本与工具调用/结果对。
3. **`tool_call_id` 归一化与配对修复**：若某次工具执行中途崩溃导致 `tool_call` 缺少对应 `tool_result`，在 `resume` 重建时自动补齐一条合成的失败 `tool_result`（标注进程中断），避免上游严格校验报错。

### 6.5 `.meta.json` 原子刷新防读半包

图形界面或其他兵团随时可能扫描 `run/*.meta.json`。写入时禁止直接覆盖原文件，必须写入同目录临时文件 `{corps_id}.meta.json.tmp` 后调用 `rename()` 原子替换，确保读取端永远拿到完整合法的 JSON。

---

## 7. 分阶段开发路线与验收标准

### Phase 1：单兵团可跑 + 可续接 + 可沉淀（MVP）

**开发顺序：**
1. `core/config` + `core/workspace` + `event/jsonl_store`（配置加载、上游声明式思考等级校验与 Canonical JSONL 落盘）
2. `protocol/http_sse_client` + `responses_adapter` + `messages_adapter` + `retry_policy`（双协议流式输出、`wire` 合并与 Anthropic 约束兜底、5 次重试、Fail-Stop 停机）
3. `harness/file_harness` + `harness/shell_runner` + `tools/bootstrap_tools`（CAS 乐观锁、文件账本、进程组安全 Shell）
4. `event/compactor` + `corps/commander`（自定义 `context_limit`、80% 自动压缩、`/compact`、`/use`、`/effort`、Session Resume）
5. `plugin/manifest` + `plugin/oneshot_runner` + `plugin/registry`（加载 `tool` 插件与 `/reload` 热重载）
6. `tui/app_ui`（FTXUI 基础对话流、流式渲染、状态栏显示模型/思考等级与上下文水位）

**Phase 1 验收标准：**
- 能用 OpenAI Responses 与 Anthropic Messages 各自跑通真实代码修改任务，并在同一会话内通过 `/use` 与 `/effort` 跨协议热切换无报错；对仅支持 `high/max` 的模型输入 `low` 会被本地拦截提示。
- 断网模拟 5 次重试后，兵团自动停机进入 `halted`、写 `corps_halted`、关掉重启 `kilncode resume` 可无损续跑。
- 写一个 20 行 Python 脚本放进 `~/.kilncode/plugins/`，敲 `/reload` 后模型立刻可调用该新工具。

### Phase 2：多兵团跨 TUI 协同 + `auto` 风控弹窗

**开发顺序：**
1. `corps/naming` + `corps/blackboard` + `harness/lease_manager` + `harness/territory`
2. `corps/uds_server` + `corps/uds_client`（控制面快照/摘要/事件流订阅/远程改模型与思考等级 + 对话面 Inbox 双向注入）
3. 补齐兵团原语工具（`corps_list`、`corps_inspect`、`corps_send`、`blackboard_post`）
4. `security/permission_gate` + `security/audit_client` + `security/approval_broker` + `tui/approval_modal`（`auto` 白名单、风控审核模型、TUI 与 UDS 跨端同步审批弹窗）

**Phase 2 验收标准：**
- 同工作区手开 3 个 TUI 终端（无 Worktree），兵团 3 能零 Token 看到兵团 1/2 状态、防区与改动文件，并能双向发消息协调改代码。
- 两个兵团同时改同一文件时 CAS 准确拦下并返回 diff + 修改者代号；同时跑构建测试时 `build-test` 租约有序互斥。
- `auto` 模式下触发高危命令被风控拦截后，TUI 弹出审批框且 UDS `subscribe` 同步推送 `approval_requested`；通过 UDS 控制面提交 `resolve_approval` 后，TUI 弹窗自动关闭并按裁决继续。

### Phase 3：两级一次性蜂群 + 完整 Harness + 图形界面接入

**开发顺序：**
1. `swarm/executor` + `swarm/wave_scheduler`（`spawn_unit`、深度=2 硬剥离、`max_concurrent_units` 槽位控制、用完即毁、扁平 `.sub/` 旁路日志、级联取消）
2. 独立 L1 / L2 模型与思考等级路由 + TUI 蜂群实时状态面板
3. `plugin/hook_bus` + `preset` 支持 + `plugin/daemon_manager`（完整 Harness 插件化改造能力）
4. 编写独立轻量观测聚合服务与可视化图形界面（直连工作区 `run/*.sock`，呈现全兵团拓扑、蜂群波次、上下文水位、按模型动态联动的思考等级选择器、可点击风控审批弹窗与历史兵团 Resume）

**Phase 3 验收标准：**
- L1 指挥官（Messages 协议）并发派出 3 个 L2 执行者（Responses 协议）并行作业，执行者 Schema 中完全不可见 `spawn_unit`，交付后内存与子进程即刻销毁、旁路 JSONL 完整留存。
- 图形界面打开后实时显示所有在线与历史可 Resume 兵团，可直接点击审批风控弹窗、动态切换模型与思考等级并拉起历史兵团。
