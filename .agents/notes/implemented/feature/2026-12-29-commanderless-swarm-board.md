# Agent Note: 无指挥官蜂群看板模式，而非为多仓库各自启动独立指挥官

Status: implemented
Touches: CMakeLists.txt, config/defaults.json, src/core/**, src/corps/**, src/swarm/**, src/security/**, src/harness/**, src/event/**, src/plugin/**, src/tools/**, src/tui/**, src/web/**, src/main.cpp, ui/overview.*, tests/swarm_board.py, tests/board_*.py, tests/overview.*, tests/overview_*.py, tests/batch_context.py, tests/dashboard.py, tests/contracts.py, docs/**, README.md, README.zh-CN.md

## Problem

原有 kilncode 采用[兵团与蜂群的层级边界](../architecture/2026-12-27-corps-and-waves.md)：每个仓库须先启动独立的 kilncode 指挥官，跨项目协作依赖多个指挥官之间互发消息。当开发者想同时修改多个关联仓库，或让订阅制第三方 Agent（如 Claude Code、Codex）担任顶层规划大脑、同时调用 kilncode 里配置的执行模型并发干活时，每个仓库额外拉起一层指挥官启动与协调过重，外部 Agent 缺少安全的并发派工与精要看板入口，人类也缺少一屏只读看清本机军团/兵团与纯蜂群态势的视图。

## Decision

终端和只读网页都使用同一份脱敏的成员状态，按波次区分同名执行者。只限制历史预览条数，执行中和排队成员始终可见。总览逐条校验，跳过无法解析的记录并报告数量。轮询复用正在进行的请求，按快照版本判断新旧。内置上下文表只建一次索引，精确匹配和用户手动覆盖顺序不变。

调度退出码与成员汇总结果一致。发给 leader 的消息只交给当次派工调用方，公开看板和实时旁观事件不展示消息正文。是否保留接管权由每次派工决定，返回值和帮助明确下一步。模型读取列表按活跃度分页，输出接近预算时先省略重复路径并记录省略数量，保留可解析的身份、状态和最近报告。

多个成员同时更新时，主循环每轮先读取各成员有上限的一批事件，再响应快照和刷新屏幕。这样即使主控一度让出 CPU，同时到达的查询也能看到已排队的工具切换，控制请求仍有机会在每轮得到处理。

看板的执行目标在续接和派工时重新核对。等待标准输入期间释放看板锁，重新加锁后验证原始元数据。停止按发现时记录的工作区定位，避免依赖已经移动的仓库。批量续接先取得非阻塞锁、验证路由和状态，再分别写入，部分失败显式返回可重试的会话。恢复以父日志中的波次和成员为准，用文件账本补充已发生的改动，只补缺失的终态，保存快照后清理对应波次的临时目录。

在保持原有普通兵团隔离边界完全不变的前提下，新增独立的**无指挥官蜂群看板模式**与**内置全局只读态势总览页**：

- **独立存储与统一标识**：在每个工作区状态目录下新增 `swarms/`（与普通兵团 `run/` 严格分离），以规范 `session_id` 作为唯一标识，不另造并行 ID 体系。支持默认自动起名（`next_id()` 在 `.names.lock` 下跨 `run/` 与 `swarms/` 去重）与单仓显式 `--name`。普通 `discover()`、`corps_list`、`corps_send` 与 `kilncode ui` 仍只管理普通兵团，避免跨模式串扰。
- **`WaveHost` 解耦与安全护栏继承**：在 `src/swarm/wave_scheduler.hpp` 提取纯虚接口 `WaveHost`（无 `friend` 后门），由 `Corps` 与 `SwarmBoardRunner` 共同实现。无指挥官蜂群成员经同一 `posix_spawn(--internal-worker-fd)` 路径拉起，零历史背景、交付结构化精要汇报即退场、受两层上限约束不可继续派工、强制锁定用户配置的执行模型与推理档位（忽略任务级路由覆盖提示）。默认 `full` 权限，可选 `--mode auto`（采用独立 `swarms/<session_id>.whitelist.json`、先审批后占租约、命令行 `board approve` 裁决及 `approval_timeout_sec` 无人响应自动超时拒绝）。同仓库共享 `file_journal.jsonl`、`objects/` 与 `run/leases/*`，与并发成员及普通兵团共同受 CAS 版本冲突拦截、按成员 `rollback` 及 `clean`/`gc_objects` 保护；成员失败时保留现场并将原因写入看板，不静默回滚。
- **四态生命周期与单线排他接管**：状态机流转为 `open -> running (claimed/running/awaiting_approval) -> stopped -> closed -> open`。`board dispatch` 默认任务完成后自动停跑（`stopped`）不空转，仅 `--keep-open` 或显式 `board takeover` 维持同一接管者的独占租约（`LOCK_EX|LOCK_NB` + SHA-256 `lease_token_hash`，绝不公开输出）。拒绝第二接管者抢管或运行中热交接，同时保持 `board list`/`board read` 公开无锁零盘写只读。支持 `board stop --all` 一键中止并关闭所有活跃无指挥官蜂群（不触碰普通兵团），并由 `kilncode resume <session_id>` 与 `board resume` 沿用既有路由指纹校验续接历史看板而不重跑已完成波次。
- **只读观测工具与终端斜杠命令**：
  - `board_read`（仅限 L1 指挥官，加入 `reserved_tool` 与 `config/defaults.json` 只读白名单）：
    - **输入**：`{all?: boolean, target?: string, limit?: integer(1..20)}`。
    - **输出**：经 `sanitize_swarm_public` 脱敏与限长的精要 JSON（零盘写 `reap=false`，不含 `lease_token_hash`、`socket`、`pid`、`pending_approvals` 审批编号、`provider_opaque` 或原始工具参数）。
    - **权限**：严格只读，在 `auto` 模式下免审批直接放行，不唤醒任何指挥官；对 L2 执行者完全隐藏，强制调用返回 `denied`。
    - **失败条件**：参数类型或 `limit` 越界、非法看板 ID 或不存在的 `target` 返回明确错误。
  - 交互终端新增零推理斜杠命令 `/boards [--all]`，只读展示本仓或全机公开蜂群看板。
- **内置全局只读纯前端总览页（`kilncode overview`）**：将 `ui/overview.{html,css,js}` 直接编译进二进制，通过独立回环服务 `web_overview`（仅挂载 `GET /`、`/overview.{css,js}`、`/api/overview`、`/api/overview/events`）提供能力级只读隔离：任意非 `GET`/`HEAD` 请求即使携带有效 `X-Kiln-Token` 亦一律返回 HTTP `405`；后端发现使用 `reap=false` 零盘写；前端零 `<form>`/`<textarea>`/`<select>` 与写控制按钮，一屏展示运行中军团/兵团与纯蜂群数量、模式分布（默认/兵团、多战团、纯蜂群与同仓共存）、指挥官动态与公开蜂群看板。

## Alternatives considered

- **为每个仓库分别启动独立 kilncode 指挥官再互发消息**：多仓库协调和上下文开销偏重，且第三方订阅制 Agent 无法直接调度本地安全执行者。
- **照搬常驻休眠成员、上下文分叉与独立 Git 工作树**：违背同工作区直接协作原则，并放大非订阅模型的上下文与运维成本。
- **允许运行中热交接或多头共管同一蜂群**：外部总指挥官的计划不在 kilncode 内，并发调度会引发双头冲突和脏状态；单线排他接管配合停跑/关闭后按 `session_id` `resume` 更清晰可靠。
- **在 `kilncode ui` 上挂载总览路由或塞入写控制**：共用控制凭据无法从能力层保证只读隔离，也会扩大交互控制台的复杂度与误操作面；拆出独立 `kilncode overview` 只读入口并锁死 `GET`/`HEAD` 更安全克制。
- **复用普通兵团 `run/*.meta.json` 存放无指挥官看板**：会让 `corps_list`、`@peer` 补全与 `kilncode ui` 混淆两种模式，破坏普通兵团隔离边界。

## Consequences

- 外部 Agent 与开发者可零指挥官启动多仓并发安全执行，同时保留原有普通兵团模式、`kilncode ui` 与 v1 全部验收契约不受影响。
- 新增 `swarms/` 目录后，`next_id()`、`file_harness` 归属解析、`clean` 与 `gc_objects` 均需同时感知 `run/` 与 `swarms/`；`tests/contracts.py`、`tests/swarm_board.py`、`tests/overview.py` 与 `tests/dashboard.py`（Playwright）持续锁死只读隔离、单线排他、L2 禁权与 CAS 护栏。
- 外部总指挥官异常退出未调用 `board stop --all` 时，由单成员 `timeout_sec`、`max_turns`、`max_concurrent_units` 与 `approval_timeout_sec` 兜底止损。

批量上下文匹配测试交替执行已知与未知 ID 的测量，用子进程 CPU 时间中位数比较。CTest 单独调度这组基准以避免同机其他工作负载影响，性能比例和超时限制保持不变。
