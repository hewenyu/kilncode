# Agent Note: 建立严格无环的模块分层依赖有向图（DAG）

Status: implemented
Touches: CMakeLists.txt, tests/contracts.py, src/**

## Problem

在早期快速迭代中，源码目录间逐渐形成了两条显著的循环依赖：
1. `core <-> protocol`：`core/types.hpp` 与 `core/config.cpp`、`core/providers.cpp` 反向依赖 `protocol/auth.hpp` 与 `protocol/protocol.hpp`，同时 `protocol` 依赖 `core`。
2. 跨越 `event`、`corps`、`tui`、`security`、`swarm`、`tools`、`web` 的六方耦合环：`corps/commander.hpp` 充当万能头文件，UDS 传输层混在 `corps/` 下，历史/清理/插件锻造命令混在 `event/history.cpp` 里，导致底层模块频繁反向包含 `corps/commander.hpp`、`tui/app_ui.hpp` 与 `tools/dispatcher.hpp`。

这种网状包含关系让局部改动难以界定影响面，也阻碍了并行模块化演进。

## Decision

将 `src/` 重构为严格自顶向下、零环路的 8 层模块依赖图，并在 `tests/contracts.py` 中新增 `test_module_dependency_boundaries` 静态门禁，对 `src/**/*.{hpp,cpp}` 的所有内部 `#include` 强制校验：

- **L0 `core`**：零非 `core` 内部依赖。承载基础类型、`AuthSpec` 与 URL/头校验（`core/auth_spec.{hpp,cpp}`）、纯 JSON Schema 校验（`core/schema.{hpp,cpp}`）以及 `ApprovalConsoleHooks`。
- **L1 `ipc` / `protocol` / `harness`**：仅依赖 `core`。将本地 UDS 传输与发现从 `corps/uds.{hpp,cpp}` 独立为 `src/ipc/uds.{hpp,cpp}`；将 `wire_transport` 与 `discover_models` 下沉回 `protocol/`。
- **L2 `event` / `plugin` / `tui`**：`event -> {core, protocol}`（保留纯日志与 `session_query.cpp`），`plugin -> {core, harness}`，`tui -> {core}`（通过 `Terminal::set_commands` 注入斜杠命令，切断 `tui -> corps`）。
- **L3 `security` / `ops`**：`security -> {core, ipc, protocol, harness, event, plugin}`；将 `history`/`clean`/`gc_objects`/`forge` 独立为 `src/ops/history.{hpp,cpp}`（`ops -> {core, ipc, harness, event, plugin}`），供 `corps` 与 `main.cpp` 共同向下调用。
- **L4 `swarm`**：`swarm -> {core, ipc, harness, event, plugin, security}`。将 `run_wave_worker` 迁入 `src/corps/worker_entry.cpp`，将进度渲染挂到 `WaveHost::render_progress()` 虚钩子，改用 `core/schema.hpp` 校验参数。
- **L5 `tools`**：`tools -> {core, ipc, harness, event, plugin, swarm}`。引入窄虚接口 `ToolHost`（`src/tools/dispatcher.hpp`），切断 `tools -> corps`。
- **L6 `corps`**：编排层，实现 `WaveHost` 与 `ToolHost`，统一向下调用 L0–L5。
- **L7 `web` / `cli`**：`web -> {core, ipc, harness, event, swarm}`（暴露独立 `src/web/server.hpp`）；`src/main.cpp` 作为顶层 CLI 入口组合各层。

## Alternatives considered

- **用前向声明掩盖循环依赖**：虽然能减少部分头文件传递，但实现文件间的双向耦合依然存在，且静态 `#include` 门禁无法成立。
- **将 `validate_base_url` 改为手写 URL 解析器以去掉 `core/auth_spec.cpp` 对 `libcurl` 的使用**：手写解析器容易与 `libcurl` 实际请求路径产生 SSRF 差异；保留 `CURLU` 在 `core/auth_spec.cpp` 可保证零行为漂移，同时彻底消除 `core -> protocol` 源码环。
- **保留 `corps/commander.hpp` 作为聚合头**：会继续纵容下层模块绕过窄接口直接耦合 `Corps` 内部实现。

## Consequences

- 源码内部 `#include` 图成为严格 DAG，任何新增的跨层逆向包含或未登记模块目录都会在 `contracts` 测试中立即失败。
- 每个模块拥有清晰单一的接口边界（`ipc/uds.hpp`、`ops/history.hpp`、`tools/dispatcher.hpp`、`web/server.hpp`），为后续协议遥测、TUI/Web 体验升级提供稳定解耦基础。
