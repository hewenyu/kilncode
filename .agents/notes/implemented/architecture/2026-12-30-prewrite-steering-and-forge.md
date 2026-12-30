# Agent Note: Pre-write decision contract, mid-turn steering, live telemetry, and parameterized forge

Status: implemented
Touches: CMakeLists.txt, src/core/telemetry.hpp, src/protocol/adapters.cpp, src/event/jsonl_store.cpp, src/event/compactor.cpp, src/harness/harness.hpp, src/harness/shell_runner.cpp, src/ops/forge.hpp, src/ops/forge.cpp, src/ops/history.cpp, src/plugin/registry.hpp, src/plugin/registry.cpp, src/tools/dispatcher.hpp, src/tools/bootstrap_tools.cpp, src/corps/commander.hpp, src/corps/commander.cpp, src/corps/control.cpp, src/corps/turn_steering.cpp, src/corps/setup_wizard.cpp, src/corps/setup_helpers.cpp, src/tui/screen.hpp, src/tui/screen.cpp, src/tui/activity.cpp, src/tui/dock.cpp, src/tui/delivery.hpp, src/tui/app_ui.cpp, src/tui/terminal.hpp, src/tui/terminal.cpp, src/tui/terminal_frame.cpp, src/main.cpp, ui/app.js, ui/style.css, docs/architecture.md, docs/plugins.md, README.md, README.zh-CN.md

## Problem

真实长任务运行暴露了四类核心摩擦：

1. **首次可感知反馈过晚**：模型构建大段工具参数或执行长 Shell 命令期间，界面缺少正在操作的目标路径/命令与脱敏输出尾行；单步分项耗时未落盘；非交互模式丢失工具调用前的关键说明文本。
2. **写前透明与纠偏成本高**：大范围 `edit_file` 之前模型缺少简短决策交底；运行中按 `Enter` 无法立刻打断后续待执行写入，只能排队等待或强行中止重来；终端与 Web 审批卡对 `edit_file` 只展示原始 JSON，难于一眼分辨删除、整文件替换和具体行差异。
3. **中断恢复与日常引导不够顺手**：`Halted`、`Cancelled` 或异常退出缺少部分交付与恢复摘要；内置 OpenAI/Anthropic 提供商向导未自动探测常见环境变量；高频斜杠命令淹没在完整列表中。
4. **个人插件闭环过窄**：`kilncode candidates` 只能对完全一致的命令行计数，无法聚类参数化工作流，也缺乏重复纠偏指令与重复脚本的发现手段和轻量按需 Skill 机制。

## Decision

在不打破既有 `full`/`auto` 双权限模型、8 层无环模块依赖图（[module-dependency-dag](2026-12-30-module-dependency-dag.md)）和可重建规范事件日志（[local-event-log](2026-12-27-local-event-log.md)）的前提下，落地六项互洽改进：

1. **L0–L2 流式目标、推理摘要与分项耗时遥测**
   - `src/core/telemetry.hpp` 在 `StreamProgress` 中新增 `tool_target` 与 `reasoning_summary`，新增 `StepTiming`，并在 `LiveTelemetry`/`TelemetrySnapshot` 中维护当前目标与分项计时。
   - `src/protocol/adapters.cpp` 通过轻量顶层 JSON 对象扫描器 `peek_json_string_field` 在流式参数增量期间提取 `read_file`/`edit_file` 的 `path` 与 `shell` 的 `command`（`<=16384B` 守卫，防嵌套键/伪造键误命中）。
   - 仅透传 `response.reasoning_summary_text.delta` 作为 `reasoning_summary`；`thinking_delta` 与 `response.reasoning_text.delta` 绝不写入摘要或展示正文。
   - `src/corps/control.cpp` 与 `src/corps/turn_steering.cpp` 记录 `request_sent_ms`、`ttfb_ms`、`first_thinking_ms`、`first_visible_text_ms`、`first_tool_arg_ms`、`thinking_ms` 与 `stream_ms`，写入 `assistant_output.timing` 并转发至 `SessionScreen::record_step_timing()`。

2. **Shell 实时脱敏尾行预览**
   - `src/harness/harness.hpp` 与 `src/harness/shell_runner.cpp` 为 `Child::communicate()` 和 `execute_shell()` 增加可选 `on_output` 回调，仅对非后台任务发射脱敏后的 stdout 末尾快照（上限 512 字节、UTF-8 安全边界）。
   - 采用未完成行扣留与脱敏缩短回退（50ms 节流全前缀重洗）避免单行密钥被 `read()` 分块切分后半截泄露，并在 `reap()` 后补刷无换行尾行。
   - `ToolHost::shell_output` 将预览转交给 `SessionScreen::update_tool_preview()`，在脉搏栏按终端宽度动态截断展示。

3. **写前决策契约、边界拦截式中途纠偏与抗中断交付**
   - `ToolDispatcher::instructions()` 增加四项轻量约定：简单问候免扫仓；大段 `edit_file` 前用 2–4 行交底关键决策与保留范围；拒绝并附带反馈后按新方向调整而非绕过；验证受阻时如实说明已检查项、未检查项与产物可用性；末尾追加懒加载工作区 Skill 索引。
   - 终端运行中 `Enter` 压入中途引导并提示立即注入，`Tab` 保留为排队；`Terminal::drain_tool_typeahead()` 在工具执行期间安全消费已完成输入行，审批浮层通过 `saved_typeahead_`（上限 4096 项）隔离审批杂键并恢复此前输入。
   - `src/corps/turn_steering.cpp` 在派发前和工具循环间（含批次 `spawn_unit`）调用 `consume_steering(true)`；一旦注入 `user_steering`，对本轮未执行的剩余调用写入配对的 `tool_result`（`status: "skipped_by_steering"`, `changed: false`, `duration_ms: 0`，不计入 `blocked`）后立即重推理。
   - `src/event/jsonl_store.cpp` 在投影请求时为 `context_note(source="user_steering")` 包裹高优先级指令前缀；`src/event/compactor.cpp` 维持阈值触发块压缩（不做逐轮滚动遮蔽），在目标未完成期间跨多次压缩保护 `user_steering` 原文进 `notes`（目标完成后摘录至 1500 字节），并为超 560 字节的 `tool_result` 摘要补充 `[status, seq#<seq>, <lines>L/<bytes>B]` 回查锚点。
   - 非交互模式下（非 `headless`、非执行者），带工具调用的中间说明文本仅写 `stderr`，保持 `stdout` 只输出最终确认答复。
   - `TurnDelivery` 扩充 12 项安全检查命令白名单（置于 `make test`/`make check` 之后的 `make`/`ninja` 及 `node tools/verify-v1.mjs` 等）；`Halted`、`Cancelled` 及异常出口统一调用 `render_interrupted_delivery()` 输出已有变更与验证摘要；`halted_turn_` 后发送“继续”/“continue”保留 `changes_` 与 `delivery_`。

4. **终端与 Web 端 `edit_file` 审批可视化及实时拓扑**
   - `src/tui/app_ui.cpp` 为 `edit_file` 审批卡显示 `[删除文件]`/`[整文件替换]` 警告徽章与最多 8 行 `- `/`+ ` diff。
   - `ui/app.js` 与 `ui/style.css` 对 `edit_file` 渲染最多 60 行均衡分配的彩色 diff、徽章及折叠 `<details class="raw-args">` 原始 JSON；当 `allow_whitelist === false` 时锁定禁用加白按钮（提交失败恢复时跳过 `data-locked="1"`）；并将 `unit_state` SSE 事件接回局部刷新 `#topology`，不重绘 `#view`、不丢失草稿或审批焦点。

5. **向导环境变量复用与高频命令置顶**
   - `src/corps/setup_helpers.cpp` 的 `setup_detect_key_env()` 仅对内置 OpenAI（`OPENAI_API_KEY`）与 Anthropic（`ANTHROPIC_API_KEY` / `ANTHROPIC_AUTH_TOKEN`）预设探测有效环境变量，提示直接回车复用（写入 `key_env`，不写入明文密钥）。
   - 斜杠命令与 `/help` 置顶 8 个高频命令（`/model`、`/provider`、`/effort`、`/rollback`、`/compact`、`/clear`、`/swarm`、`/help`），并补充 `/skills` 与 `/forge [--skill]`；欢迎页仅在已配置且终端宽度足够时展示单行提示。

6. **参数化 Forge 聚类与防 symlink 工作区 Skill 懒加载**
   - `src/ops/forge.{hpp,cpp}` 新增引号/转义/操作符感知的 `lex_shell` 与 `normalize_shell_template()`，保留命令词、环境前缀及选项名（`--opt=val` 仅参数化值侧），折叠单值常量槽，生成 `kind: "shell_template"` 候选；`stats` 新增 `repeated_steering`（`count >= 2`）；同时收集重复 `script` 候选。
   - 模板插件坚持保守默认 `mutates_files: true`，拒绝 `[REDACTED]` 与直接锻造 `script`，生成的 `run.py` 校验 `dict` 与全部 `str` 必填参数后用单次 `re.sub` + `shlex.quote` 替换（防命令注入与跨参数 `{{arg2}}` 二次展开）。
   - `kilncode forge --skill <hash> <name>` / `/forge --skill` 以 `O_CREAT|O_EXCL|O_NOFOLLOW (0600)` 写入 `.kilncode/skills/<name>.md`（极简 `Trigger` / `## Procedure` / `## Validation` / `## Recovery` 结构）。`Registry::reload()` 与 `skills()` 严格拒绝 `.kilncode`、`.kilncode/skills` 或 `.md` 符号链接（含悬空链接），跳过 >16 KiB 文件、最多索引 20 个，并与 `items_` 原子交换；`kilncode skills` / `/skills` 用于列出索引。

## Alternatives considered

- **在 `full` 模式下增设写前阻塞审批硬门禁**：会破坏 `full` 与 `auto` 的简洁二分契约并大幅拖慢可信批处理任务；改用提示词交底 + `auto` 审批 diff + 运行中 `Enter` 边界纠偏。
- **采用逐轮滚动观测遮蔽（rolling observation masking）缩减上下文**：每轮改写历史前缀会击穿上游 Prompt Cache 命中率，反而抬高长任务延迟与费用；保持阈值触发块压缩，仅补大输出 `seq#/lines/bytes` 回查锚点与 `user_steering` 保护。
- **在运行中按 `Enter` 时直接 abort HTTP/SSE 流**：半截流响应与未配对工具调用会破坏跨协议规范 JSONL，并触发无谓重试；改为工具派发前及工具循环间拦截，以配对 `skipped_by_steering` 收尾并立刻重新推理。
- **为参数化 `shell_template` 插件默认放宽 `mutates_files: false`**：动态参数与未审阅命令模板难以静态证明无副作用；保守默认 `mutates_files: true`，继续接受扫描与租约保护。
- **允许 `.kilncode/skills` 目录或 `.md` 文件为符号链接**：符号链接可能越界读取仓库外文件并破坏可信边界；写入与扫描两侧均通过 `symlink_status` 和 `O_NOFOLLOW` 拒绝。

## Consequences

- 长任务在参数流构建与 Shell 运行期即可看到目标路径/命令与脱敏输出预览，非交互管道同时保持 `stdout` 纯净。
- 运行中随时可用 `Enter` 在工具边界安全刹车并注入高优先级纠偏，而不损坏跨协议 `tool_call`/`tool_result` 配对或 Prompt Cache。
- `edit_file` 审批在终端与 Web 均可直读 diff 和高危徽章，降低误放行风险；异常退出后仍保留部分交付与恢复线索。
- 已知限制与代价：
  - 写前 2–4 行交底属于提示词软约定，模型在极端简单或紧凑输出下仍可能省略；硬边界仍由权限模式与 `auto` 审批保障。
  - `skipped_by_steering` 在 Anthropic Messages 协议下会投影为 `is_error: true`，依赖内容文案明确说明“因用户中途纠偏跳过”。
  - 流式 `on_output` 若遇跨多行的罕见密钥且被 `read()` 拆分，行缓冲仍可能先吐出首行；常规单行凭据不会跨块泄露。
  - 参数化模板拒绝换行、子shell、glob 与已有 `{{`/`}}`，且 `mutates_files: true` 使只读模板在执行时仍走串行扫描；工作区 Skill 索引上限 20 个/单文件 16 KiB，且不直接进入工具 Schema。
