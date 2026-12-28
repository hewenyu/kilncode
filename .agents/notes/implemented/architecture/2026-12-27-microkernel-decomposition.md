# Agent Note: 微内核拆分、显式角色与并发文件追踪

Status: implemented
Touches: src/core/**, src/corps/**, src/security/**, src/tools/**, src/swarm/**, src/harness/**, src/plugin/**, src/tui/**, src/event/**, tests/**, CMakeLists.txt

## Problem

首版实现中 `Corps` 类同时承担审批状态机、终端绘制、工具 schema 校验、并行波次调度和会话管理；执行者子进程通过覆盖 `config.commander` 伪装成指挥官；安全层混杂 ANSI/termios 控制并允许 `shell` 回落到 `allowed_tools` 白名单；文件追踪 `Harness::track` 在子进程执行期间长期持有全局 `mutations.lock` 排他锁，阻塞并发受管编辑。

## Decision

在不删除或重命名既有文件的前提下引入 `RoleKind`（`Commander` / `Executor` / `Auditor`）、`ApprovalBroker`、`PermissionGate`、`ToolDispatcher`、`WaveScheduler` 和 `ApprovalConsoleHooks` 边界；区分 `Settings::assign`（初始化/CLI/指定 Profile 重置默认推理档位）与 `Settings::choose`（热切换沿用兼容档位）；将终端 alt-screen 与键盘裁决移回 `src/tui/app_ui.cpp` 并在非 TTY 模式下直接跳过渲染。同时将 `Harness::track` 改为基于 `(mtime, ctime, ino, size, mode)` 五元组的增量扫描（附 1 秒 racy-git 时间窗安全余量）。使用 `scan.lock` 互斥无法事先确定写集的操作，在前后两次扫描期间取得 `journal.lock` 核对受管变更。已读版本缓存 `seen_` 使用容量为 256 的 LRU。`lines_with_offsets` 与 `MailItem` 用于消除 `_through` 污染和回复重复注入。

## Alternatives considered

- 按模块大规模搬移/重命名源文件路径会破坏治理树的变更面检查并放大审阅成本，因此保留既有路径并通过新增头文件和 `approval_broker.cpp` 完成职责拆分。
- 为每个子任务创建 git worktree 违背项目约定，因此维持同一工作区协作与并发 CAS/日志归因。

## Consequences

`src/security/` 不再依赖 `<termios.h>` 或终端转义；未加入全局 `trusted_workspaces` 的 `.kilncode/config.json` 不能修改 `trusted_workspaces`、新增/删除 Profile、覆写 `base_url`/`endpoint_path`/`auth`/`api_key_env`/`api_key_envs`/`append_v1`、修改全局审核 Profile、改写 `roles.auditor` 或将指挥官/执行者导向全局候选池外或审核 Profile；全局 `auto` 与 CLI `--mode auto` 均会锁定项目白名单；工作区插件不会因全局同名 `allowed_tools` 跳过审核，且审核请求附带 `local` 标记、目录级指纹与截断脱敏后的脚本预览；工作区本地钩子默认 `mutates_files: true` 且在受限执行者下完全跳过；`shell` 执行期间允许并发 `edit_file`。`Corps::command` 已迁回 `src/corps/control.cpp`，使 `src/tui/app_ui.cpp` 专注终端绘制与裁决按键读取。前后两次扫描与受管写入仍竞争账本锁。不同租约的两个扫描型操作需要排队，否则仅凭目录差量无法确定各自的写入者。
