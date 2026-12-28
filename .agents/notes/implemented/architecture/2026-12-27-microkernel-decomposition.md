# Agent Note: 微内核拆分、显式角色与并发文件追踪

Status: implemented
Touches: src/core/**, src/corps/**, src/security/**, src/tools/**, src/swarm/**, src/harness/**, src/plugin/**, src/tui/**, src/event/**, tests/**, CMakeLists.txt

## Problem

首版实现中 `Corps` 类同时承担审批状态机、终端绘制、工具 schema 校验、并行波次调度和会话管理；执行者子进程通过覆盖 `config.commander` 伪装成指挥官；安全层混杂 ANSI/termios 控制并允许 `shell` 回落到 `allowed_tools` 白名单；文件追踪 `Harness::track` 在子进程执行期间长期持有全局 `mutations.lock` 排他锁，阻塞并发受管编辑。

## Decision

在不删除或重命名既有文件的前提下引入 `RoleKind`（`Commander` / `Executor` / `Auditor`）、`ApprovalBroker`、`PermissionGate`、`ToolDispatcher`、`WaveScheduler` 和 `ApprovalConsoleHooks` 边界；区分 `Settings::assign`（初始化/CLI/指定 Profile 重置默认推理档位）与 `Settings::choose`（热切换沿用兼容档位）；将终端 alt-screen 与键盘裁决移回 `src/tui/app_ui.cpp` 并在非 TTY 模式下直接跳过渲染。同时将 `Harness::track` 改为基于 `(mtime, size, mode)` 的增量扫描与短时 `journal.lock` 快照/并发归因，将 `seen_` 改为 256 容量真实 LRU，并以 `lines_with_offsets` 与 `MailItem` 消除 `_through` 污染和回复重复注入。

## Alternatives considered

- 按模块大规模搬移/重命名源文件路径会破坏治理树的变更面检查并放大审阅成本，因此保留既有路径并通过新增头文件和 `approval_broker.cpp` 完成职责拆分。
- 为每个子任务创建 git worktree 违背项目约定，因此维持同一工作区协作与并发 CAS/日志归因。

## Consequences

`src/security/` 不再依赖 `<termios.h>` 或终端转义；本地 `.kilncode/config.json` 无法将全局 `auto` 模式降级为 `full` 或扩张白名单；工作区钩子在 `auto` 模式下必须经独立审核/用户裁决；跨进程并发 `shell` 与 `edit_file` 不再互相阻塞。
