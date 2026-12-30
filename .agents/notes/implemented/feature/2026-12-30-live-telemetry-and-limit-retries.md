# Agent Note: 实时流式遥测与韧性限流重试

Status: implemented
Touches: config/defaults.json, CMakeLists.txt, docs/architecture.md, src/core/telemetry.hpp, src/core/common.hpp, src/core/types.hpp, src/core/config.cpp, src/protocol/**, src/corps/**, src/swarm/wave_scheduler.cpp, tests/protocols_telemetry.py

## Problem

1. 模型流式响应期间缺乏实时遥测：前端无法在首包阶段获得缓存命中率、当前语义阶段（思考/回复/构造工具参数）、实时输出速率与重试倒计时，L2 执行者也无法把这些指标汇总到调度器。
2. 限流与过载恢复存在多处盲区：`Retry-After: 0` 被误判为未设置，长窗口 `Retry-After`（如 60 秒 RPM/TPM 重置）被 16 秒退避上限截断，SSE 数字错误码（`429`/`503`/`529`）和带限流/WAF 信号的 HTTP `403` 未进入重试，输出达到 `max_tokens` 时直接丢弃已生成的全部正文，且交互终端在连续 5 次失败后会直接退出备用屏幕并结束进程。

## Decision

- **Layer 0 遥测原语**：在 `src/core/telemetry.hpp` 定义纯值类型 `StreamPhase`、`StreamProgress`（`Phase`/`Usage`/`Delta`/`RetryWait`，跨协议统一 `input_tokens` 为总输入 Token）与 `ProgressSink`，使 `protocol`（L1）发射、`corps`（L6）消费并汇总、`tui`（L2）读取时严格保持 8 层无环 DAG。
- **实时发射与 L2 心跳**：在 `complete()` 与 `exchange_model()` 加入可选 `ProgressSink`，于 Anthropic `message_start`/`message_delta` 及 OpenAI `response.completed`/`in_progress` 实时上报用量，在内容增量与重试等待循环中上报阶段、速率与倒计时（不泄露内部推理正文）；`Corps` 维护 `LiveTelemetry` 并通过节流 `unit_state` 帧把 `output_tokens`、`tok_s`、`cache_pct`、`phase`、`retry_sec` 上报给 `WaveScheduler`（经范围与白名单校验）。
- **韧性限流与过载重试**：将 `retry_after_ms` 改为 `std::optional<int>` 保留 `0ms` 语义；新增 `retry.retry_after_max_ms`（默认 `120000`，范围 `0..300000`）与退避上限解耦；扩展数字与文本 SSE 限流码分类及重置时长提取；仅在 `Retry-After`/`cf-mitigated`/明确限流正文出现时将 HTTP `403` 视为可重试（裸 `403` 仍抛 `AuthenticationError`）；在保留 180 秒保活重置的同时增加 600 秒无内容帧护栏。
- **部分答复保留与交互非破坏停机**：无截断工具调用且正文非空时，对 `max_tokens`/`max_output_tokens` 保留已生成正文并标记 `truncated=true` 提示继续；交互终端本地输入耗尽 5 次重试后记录 `corps_halted`、释放待决状态并留在会话提示符，非交互/无头 CLI 及无人值守跨兵团来信保持退出码 `3`（保障 `v1-fail-stop`）。
- **文件行数约束**：将 `request_body()` 拆出至 `src/protocol/adapters_request.cpp`，并新增独立测试套件 `tests/protocols_telemetry.py`，所有文件保持在 1000 行上限内。

## Alternatives considered

- **把 `StreamProgress` 放在 `src/protocol/protocol.hpp`**：会导致 `tui` 在后续渲染遥测时不得不反向依赖 `protocol`，破坏 `tui -> {core}` 的分层边界。
- **把 `max_delay_ms` 直接调高到 120 秒**：会让普通无头重试退避时间成倍拉长；引入独立的 `retry_after_max_ms` 既尊重服务端显式限流窗口，又不改变普通指数退避行为。
- **将所有 HTTP `403` 一律重试**：会导致权限错误或无效密钥白等五轮重试并破坏现有认证错误用例；仅对携带明确限流/WAF 信号的 `403` 重试更精准安全。

## Consequences

- 协议层与编排层在流式阶段即可提供实时吞吐、缓存命中、阶段状态与重试倒计时数据，为后续终端驾驶舱与蜂群停靠栏提供直接数据源。
- 常见上游 RPM/TPM 限流、数字 SSE 错误码、WAF 限流 `403` 与单次输出上限均可平滑恢复，交互会话不再因短暂上游故障丢失现场，同时保持无头停机契约和全部现有回归不变。
