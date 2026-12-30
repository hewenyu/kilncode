# Agent Note: 流态终端驾驶舱、常驻遥测脉搏与多执行者蜂群停靠栏

Status: implemented
Touches: CMakeLists.txt, docs/architecture.md, docs/control.md, src/core/telemetry.hpp, src/tui/**, src/corps/**, tests/cockpit.py, tests/support.py, tests/terminal.py, tests/terminal_extra.py, tests/activity.py, tests/tui_session.py

## Problem

既有终端界面存在若干影响高频心流体验的痛点：
1. 对话区带有 `│` 侧墙和盒式边框，导致终端原生拖选复制混入边框字符；审批界面整屏清空，遮挡了刚发生的对话上下文。
2. 等待模型或执行波次时状态条被隐藏或退化为静态“正在思考”，无法实时观测输出 Token、速率、缓存命中率、上下文占用与限流重试倒计时；多执行者进度未在底部常驻停靠，且会用单个文件名覆盖成员任务描述。
3. 输入与交互细节存在摩擦：`Alt+B`/`Alt+F` 词跳转被拆成孤立 `ESC` 误中止进行中的模型请求，`Ctrl+J` 误当提交而非换行，`@` 补全劫持左右方向键，排队消息要等到整轮结束才送达，以及 `cd build && ctest` 等常见安全验证链被交付摘要误判为“未验证”。

## Decision

在严格保持 8 层无环 DAG（`tui -> {core}` 零跨层包含）与单文件 ≤ 1000 行约束的前提下，升级交互终端驾驶舱：

- **Layer 0 遥测快照**：将 `LiveTelemetry` 迁入 `src/core/telemetry.hpp` 并扩展思考耗时、压缩状态、语义阶段标签与 `TelemetrySnapshot`，由 `Corps` 通过回调注入 `SessionScreen` 与 `Terminal`。
- **无侧墙流态对话与常驻驾驶舱（`src/tui/dock.cpp`、`screen.cpp`、`activity.cpp`）**：移除对话区 `│`/`╭`/`╰` 边框改用全宽 `─` 分隔；折叠思考耗时与 3 行缩进工具预览并同时支持 `Ctrl+O` 与 `Ctrl+T` 展开详情；在输入框上方常驻单行实时脉搏（语义阶段、耗时、`↓ tokens`、`~tok/s`、缓存与上下文占比、限流重试倒计时）；在输入框下方常驻模式提示栏与多执行者蜂群停靠栏（`● main` + `○ <unit>` 原始任务/耗时/用量 + `+ N more` + 空行 `↓` 管理聚焦）。
- **上下文保留式审批**：`SessionScreen::open_approval_pane` 保留上方 8–12 行近期对话上下文并在 `─` 分隔线下方渲染可读 `shell`/`edit_file` 卡片，保持 `裁决 [1/2/3]` 契约不变。
- **输入人体工学与步间引导**：`read_device_key()` 完整保留 2 字节 Meta 键和 CSI 词跳转序列，`Ctrl+J`（`\n`）换行、仅 `\r` 提交，`@` 补全释放 `←`/`→`（改用 `Shift+Tab`/`Ctrl+N` 切类），`Shift+Tab` 在非补全态切换 `auto <-> full`（保留全局/CLI `auto` 锁定防降级），空闲 `Ctrl+C` 清空草稿存入剪切板；多步工具轮次在 `step > 0` 开头取出排队消息注入 `user_steering` 上下文并回显确认；`/swarm` 交互轮次启用同一实时驾驶舱。
- **智能交付识别**：`TurnDelivery::check_name()` 支持安全的 `&&` 前缀链、前导 `VAR=val` 环境变量与现代检查器，同时严格拒绝 `||`、管道、分号、重定向和子 Shell 掩盖退出码。

## Alternatives considered

- **让 `src/tui/` 直接包含 `src/corps/commander.hpp` 读取遥测与权限状态**：会重新引入 `tui -> corps` 循环依赖，破坏 PR 2 建立的无环 DAG 门禁；改用 `core/telemetry.hpp` 值快照与回调函数即可零耦合完成。
- **彻底放弃备用屏幕切回普通行式输出**：会破坏滚轮回看、固定底栏停靠与既有 `terminal_exit.py` 契约；保留备用屏幕同时去除 `│` 侧墙兼顾了常驻停靠与干净拖选复制。
- **只支持 `Ctrl+O` 并移除 `Ctrl+T`**：会无谓破坏既有快捷键习惯和大量测试；同时绑定 `Ctrl+O` 与 `Ctrl+T` 零成本兼容两种直觉。

## Consequences

- 用户在等待模型、限流重试与多执行者并发期间可持续看见精确实时遥测与蜂群全貌，并能在多步工具执行中随时排队引导、安全使用词跳转和换行、且保留上下文完成审批。
- `tests/support.py` 的 `Window.send()` 改为发送真实回车 `\r` 以匹配 `Ctrl+J` 换行语义；新增 `tests/cockpit.py` 端到端回归套件持续门禁新体验。
