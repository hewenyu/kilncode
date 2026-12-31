# 实现边界与验证

[需求规格](requirements.md)保留了产品定义和推荐的技术选型。以下说明当前可执行文件的行为。

## 请求和事件

`src/core` 解析工作区、模型配置、显式角色（`RoleKind`）和每个角色的选择。`src/protocol` 提供可扩展认证注册表（`auth.{hpp,cpp}`）与基于进程级 `HttpClient` 连接池的 libcurl multi HTTPS/JSON/SSE 传输（`src/protocol/http_sse_client.cpp` 复用持久化 `CURLM*` + `CURL*`，`CURLMOPT_MAXCONNECTS = 8`、`CURLOPT_TCP_KEEPALIVE = 1`，并发调用降级为独立句柄，SSE 提前结束时执行至多 40ms 非阻塞尾流排空以完整回收 Keep-Alive/HTTP2 套接字），在网络等待期间轮询控制接口并支持 `should_preempt` 回调抛出 `SteeringPreempted` 即时抢占。两种协议经 `RequestInput`（`src/protocol/adapters_request.cpp`）构造请求并解码成相同的文本、用量和工具调用（Responses 解码拆入 `src/protocol/responses_decoder.cpp` 与 `adapters_internal.hpp`）：OpenAI Responses **不发送顶层 `instructions`**，改为按 Codex `ResponseItem` 顺序在 `input[0..2]` 输出内容哈希不可变 `developer` 基础指令（`id: "msg_<sha256[:24]>"`）、`developer` 策略层与 `user` 上下文层，窗口内变化以 `context_delta` 项追加在末尾，并携带 `store: false`、`prompt_cache_key`（会话 `session_id`）及（带工具时）`tool_choice: "auto"` 与 `parallel_tool_calls: true`；Anthropic Messages 将基础指令与开发者策略输出为带 `cache_control: {"type": "ephemeral"}` 的 `system` 文本块数组，将用户上下文与 `context_delta` 并入 `messages`。解码器提供 `ToolCallDoneSink`（`on_tool_call_done`），在 Responses `response.output_item.done` 与 Anthropic `tool_use` `content_block_stop` 时即时触发，仅对首个非只读调用之前、已过白名单/`full` 校验的纯只读内置调用异步预取至每步 RAII `ReadPrefetchMap`（上限 8，遇首个非只读调用即立写屏障，重试、抢占或认证错误时无条件 `drain_and_clear()` 丢弃）；其余工具均在收到完整结束标志后才执行。可重试故障（断流、超时、HTTP 408/429 及不含 501/505 的 5xx）最多有五次尝试。自动发现成功后同一次尝试内即可提交模型请求，因此可能累计六个 HTTP 请求（例如[发现三次、生成三次](../tests/protocols.py)），默认指数退避基准为 1、2、4、8 秒并施加 ±20% 随机抖动（封顶于 `max_delay_ms`，默认 16 秒）；若上游返回 `Retry-After`（秒数或 HTTP 日期）、`retry-after-ms` 或 SSE 限流重置时间，优先按其等待并单独受 `retry_after_max_ms`（默认 120 秒，范围 `0..300000`）封顶，且保留 `Retry-After: 0` 立即重试。HTTP `403` 默认按认证错误处理，但若携带 `Retry-After`、`cf-mitigated` 或显式限流/节流正文标记，则归类为可重试传输故障。流式阶段持续通过 Layer 0 `StreamProgress`（`src/core/telemetry.hpp`）上报阶段切换、首包及终帧用量、增量字节速率、重试倒计时、`tool_target`、`reasoning_tokens` 估算、`reasoning_summary` 与 `reasoning_summary_break`（顶层扫描器 `peek_json_string_field` 在 `<=16384B` 增量内提取 `read_file`/`edit_file` 的 `path` 与 `shell` 的 `command`；仅透传 `response.reasoning_summary_text.delta`/`.done` 与 `response.reasoning_summary_part.added`/`.done`，`thinking_delta`、`response.reasoning.delta`/`.done` 与 `response.reasoning_text.delta`/`.done` 仅用于阶段与 Token 估算，绝不写入摘要或展示正文），单步分项耗时 `StepTiming`（`request_sent_ms`/`ttfb_ms`/`first_thinking_ms`/`first_visible_text_ms`/`first_tool_arg_ms`/`thinking_ms`/`stream_ms`）写入 `assistant_output.timing`，并由 L2 执行者节流写入 `unit_state` 心跳。Responses 额外持久化并按原 `phase` 回放 `message.phase`（`commentary` 与 `final_answer`；流式切换自动补 `\n\n`，非交互且非 `headless` 的主会话把 `commentary` 与工具调用前中间文本仅写入 `stderr`，保持 `stdout` 只输出最终答复）。当输出因 `max_tokens` / `max_output_tokens`（含 `response.incomplete`）达到单次上限且无截断工具调用、已有非空正文时，保留部分答复并标记 `truncated=true` 提示继续；截断的工具调用或空正文仍拒绝执行。认证和参数错误直接返回。自动发现和模型调用共享重试次数。非交互或无头 CLI 退出码中 `0` 为成功、`1` 为一般错误、`3` 为五次尝试耗尽后停机、`130` 为中断；交互终端在五次尝试耗尽时记录 `corps_halted` 并停留在会话提示符供重发、切换 `/model` 或 `/quit`。交互终端提示失败尝试的草稿作废，网页按重试事件清除草稿。指挥官微内核按职责委托给 `ApprovalBroker`、`PermissionGate`、`ToolDispatcher`（分层提示词拼装拆入 `src/tools/prompt_builder.{hpp,cpp}`）、`WaveScheduler` 和 `ApprovalConsoleHooks`；并发只读批处理、预取映射与波次派发归入 `src/corps/tool_batch.{hpp,cpp}`，指挥官轮次阻塞项与 `/swarm` 复核追踪归入 `src/corps/turn_outcome.{hpp,cpp}`，交互斜杠命令与 UDS 控制分发（`Corps::command` / `Corps::control`）归入 `src/corps/control.cpp`，写前/流中/步间纠偏与中断交付归入 `src/corps/turn_steering.cpp`，向导辅助与环境变量探测归入 `src/corps/setup_helpers.cpp`，`src/tui/app_ui.cpp` 与 `src/tui/markdown.{hpp,cpp}` 负责欢迎区、状态、Markdown/diff 与审批界面。

交互输入的首次模型请求若因 HTTP 401 或 403 被拒绝，`turn_error` 用 `input_rejected` 标记该输入。原始请求仍能按当时的事件前缀重放。之后的请求、压缩摘要和上下文估算均排除该输入。已经获得过模型响应的工具轮次、续接任务和投递的协作任务保留原目标。

传输层跳过 UTF-8 BOM 和开头的空白，按第一个有效字节区分 JSON 对象与 SSE 流。即使空行单独到达，后续 JSON 仍按完整对象解码。

`src/protocol/responses_decoder.cpp` 将同一次调用的 `output_index`、`item.id`（或 `item_id`）和 `call_id` 关联起来，并同步追踪 `message` 槽位的 `phase`、`content_part.added`/`.done`、`output_text.done`、`refusal.*`、`response.incomplete` 与 `response.output_item.done` 预取回调。没有索引时仍按 ID 区分调用，无标识的参数增量只能交给唯一候选。完整终帧决定调用顺序。终帧只补充一部分已知调用时，先按流中的数字索引排序，再按出现顺序保留没有索引的调用。标识冲突、参数归属不明或部分终帧引入顺序不明的新调用时，本次尝试作废并重试。

若终帧带完整正文，已展示的增量必须是其前缀。前缀一致时只补发余下文字，终帧无正文时保留增量。两者冲突时撤销本次草稿并重试，本次响应的工具不会执行。相关断言见[协议测试](../tests/protocols.py)。

### 配置与交互终端

`src/core/yaml_config.cpp` 使用 libyaml 读写用户和项目的 `config.yaml`。内置设置保留权限、重试和并发上限，模型和角色初始为空。`src/core/providers.cpp` 在展开 `providers:` 自定义配置时，对 `protocol: responses` 默认补齐 `max_output_tokens = 32768` 与带 `summary: "auto"` 的推理档位（显式覆写或直写 `profiles:` 均保持各自设定）。首个提供商只保存选中的主力和执行模型。审核发起单独的无工具调用（不含 `tools`/`tool_choice`/`parallel_tool_calls`/`prompt_cache_key`），默认跟随主力。显式指定的 `roles.auditor` 保持独立。项目配置不能改写提供商。模型、推理强度、上下文窗口和压缩比例可以只在本次会话使用，也可以保存为默认值。窗口和比例属于模型配置，两个角色共用配置时一起变更。若用户选择期间角色切换导致共用关系改变，终端会要求重选。详见[模型配置](configuration.md)。

`src/corps/control.cpp` 处理 `/provider`、`/model`、`/window`、`/skills` 与 `/forge [--skill]`，斜杠菜单与 `/help` 置顶 8 个高频命令（`/model`、`/provider`、`/effort`、`/rollback`、`/compact`、`/clear`、`/swarm`、`/help`）。`/provider` 在显示目标地址后用隐藏字段接收凭据，按需向该地址查询模型目录；对于内置 OpenAI（`OPENAI_API_KEY`）与 Anthropic（`ANTHROPIC_API_KEY`、`ANTHROPIC_AUTH_TOKEN`）预设，`src/corps/setup_helpers.cpp` 的 `setup_detect_key_env()` 会探测有效环境变量并提示直接回车复用（仅保存 `key_env`，不落盘明文密钥）。`/model` 只查本地角色候选，可按多个词的交集筛选。从强度选择退回模型列表时恢复筛选词和高亮项。`--model` 优先匹配完整上游 ID，重名时要求用户限定提供商或明确指定配置。刷新或手动补录时每次为一个新模型设置窗口和压缩比例，确认后在写锁内复查服务地址、模型及协议。追加条目保留当前路由、工作区的候选约束和已有默认值。仅本次使用的密钥留在内存中。选择持久保存时，密钥以明文写入用户 YAML。命令行的 `--api-key-env` 只记录环境变量名。缺少模型或必需的凭据时，交互终端在创建任务前拦截输入。

`src/tui/terminal.cpp` 与 `src/tui/terminal_input.cpp` 在等待模型时通过传输轮询分批读取按键。完整行和正在生成的行共享对话区，输入框独立绘制。工具执行期间继续处理滚轮，通过 `Terminal::sync_tool_composer()` 与 `apply_typeahead_edit()` 非破坏性模拟 `input_ + screen->typeahead`，在底部实时展示工具期草稿框与待发队列预览（`ToolComposerState`），同时保持 `typeahead`/`saved_typeahead_` 完整供审批浮层暂存恢复，并在边界由 `drain_tool_typeahead()` 安全吸收已完成的输入行（完整支持 UTF-8 退格、删词/删行、左右光标移动及忽略无害方向/焦点序列，分别按 `Enter` 标记为 `QueueKind::Steer` 或按 `Tab` 标记为 `QueueKind::FollowUp`）。运行中按 `Shift+Tab` 切换 `auto`/`full` 模式时同步更新 `frame.route` 与 `queue_route_`，避免误触发队列暂停。进入审批浮层时将既有 `typeahead` 暂存到 `saved_typeahead_`（上限 4096 项）并清空待处理输入，审批只读取键盘裁决，关闭时丢弃审批期间杂键并恢复此前暂存输入。文件补全按当前 `@` 词元收集相对路径和协作者代号，最多检查 4096 个目录项，不读取文件正文，也不跟随符号链接。

**全屏生命周期**　`src/tui/screen.cpp` 的 `SessionScreen` 只在交互式前台持有终端。它在三条标准流都是 TTY 且 `TERM` 不是 `dumb` 时切入备用缓冲区。对话区采用无侧墙水平分隔布局（去除 `│` 边框以保证拖选复制干净），通过独立 `ErrBuf` 与 `partial_from_err_` 隔离 `stdout` 正文与 `stderr` 状态行（跨流写入前自动 `flush_partial_line()` 防止行内拼接）；助手回复经 `SessionScreen::append_assistant()`/`finish_assistant()`/`retract_assistant()` 接入 `src/tui/markdown.{hpp,cpp}` 的 `MarkdownRenderer`，增量渲染 ATX 标题、带语言栏的围栏代码块、延后对齐的管道表格、引用块、列表、分隔线与行内样式（配合 `ansi_cells`/`ansi_wrap` 在软折行时延续 SGR 样式，支持深浅底色并在 `NO_COLOR` 下保证零 ANSI 转义），命令输出进入有界回看区，编辑器和停靠式审批面板直接写入显示流。流式输出期间采用分频零卡顿重绘：首片可见文本 `0ms` 即时刷新，编辑态正文流式更新走 `stream_repaint`（彩色 33ms / 单色 250ms，只刷新正文区不打断底部输入框），脉搏走 `pulse_repaint`（50ms / 250ms），常规帧走 `repaint`（120ms / 1000ms）。已配置且终端够宽时欢迎页展示单行操作提示。启用鼠标按键上报和 SGR 坐标，接收 SGR 与旧式 X10 报文。滚轮按指针位置滚动正文或移动列表焦点。审批复用当前屏幕并保留上方近期对话上下文，期间忽略鼠标。终端（`src/tui/app_ui.cpp`）对 `apply_patch` 展示结构化审批卡（`format_apply_patch_approval()`：`[新增文件]`/`[修改文件]`/`[删除文件]`/`[移动至]`/`[包含删除文件]` 徽章与彩色 diff，上限 8 文件 / 10 diff 行且始终展示全部删除文件），对 `exec_command` 展示 `目录:` 与完整 `$ <cmd>`，对 `edit_file` 与 Web（`ui/app.js` / `ui/style.css`）展示 `[删除文件]`/`[整文件替换]` 徽章与多行 diff（终端最多 8 行 `- `/`+ `；Web 最多 60 行均衡彩色 diff 并折叠 `<details class="raw-args">` 原始 JSON）；当 `allow_whitelist === false` 时终端按三态精确提示禁白原因（`参数已截断` / `参数已脱敏` / `安全策略禁止加入白名单`），Web 同步禁用加白按钮。窗口大小变化时按显示单元重新折行，挂起、退出或后台移交前关闭鼠标上报并恢复终端，前台继续时重新启用。回看区只保留最近 2048 行、最多 512 KiB 的已完成文本，日志独立保存。

**执行进度与蜂群停靠栏**　`src/tui/dock.cpp` 与 `src/tui/activity.cpp` 通过 Layer 0 `TelemetrySnapshot`（`src/core/telemetry.hpp`）渲染输入框上方的常驻实时脉搏（语义阶段、`read_file`/`search_files` 期间显示 `正在探索`、思考阶段最新 `latest_reasoning_headline()` 与估算 `~<N> tok`、流式 `tool_target`、耗时、`↓ tokens`、`~tok/s`、缓存与上下文占比、限流重试倒计时）、分离式 `PendingInputPreview`（`append_pending_preview_rows()` 区分 `⚡ 中途引导` 与 `⏳ 排队消息`，每条最多 3 行 `  ↳ ` 折行预览）及下方的模式栏与多执行者蜂群停靠栏（`● main` 与各 `○ <成员>` 原始任务、实时活动标签 `读取`/`搜索`/`编辑`/`补丁`/`命令`、耗时、用量及 `+ N more`，空输入框按 `↓` 可聚焦管理）。`execute_shell`、`Child::communicate` 与 `PtyExecManager` 提供可选 `on_output` 回调，仅对非后台命令输出脱敏后的 stdout 末尾预览快照（512 字节 UTF-8 安全边界，扣留未完成行并支持脱敏缩短回退以防单行密钥跨块泄露，EOF 补刷无换行尾行），由 `SessionScreen::update_tool_preview()` 在宽度充足时并入脉搏栏。成员通过 `unit_state` 上报工具名、路径与遥测字段，调度器用 `tool_result` 配对并在结束或取消时收尾；Web 端 `ui/app.js` 消费 `unit_state` SSE 事件仅局部刷新 `#topology`，不重绘 `#view`、不打断输入草稿或审批弹窗。状态只反映可观察动作，不展示模型内部推理正文。

**详情与交付**　`Ctrl+O` 与 `Ctrl+T` 均可在同一屏幕中切换独立滚动的 `执行详情`，Esc 先返回编辑器；主力行下方展示紧凑分项耗时（`首字`/`思考`/`首工具参数`/`流式总计`）与上游提供的 `reasoning_summary_`（上限 2048 字节、UTF-8 安全截断；`record_reasoning_summary(delta, section_break)` 连续拼接增量并仅在 `reasoning_summary_part.added` 时分段，避免碎片换行）；相邻成功的 `read_file`/`search_files` 在对话区折叠为单条实时更新的 `• 已探索 · 已读 N 项 · 已搜 M 项 ...` 摘要行；成功的 `edit_file`/`apply_patch` 经 `format_diff_preview()` 在对话区直接内联展示最多 10 行彩色 `+`/`-` diff（多文件附文件头与溢出计数），同时经 `extract_plain_diff_detail()` 向 `Ctrl+O` 详情区提供完整 4 KiB 纯文本 diff；其他命令输出内联展示 3 行缩进预览；被中途引导跳过的工具在屏幕与详情中以中性灰 `↷ ... 已跳过（新引导）` 渲染而非报错红 `×`。当前轮最多保留 64 个主力工具事件，每项命令输出最多预览 4096 字节。成员只保留最近 8 次工具摘要。进入下一轮或清屏时释放主力工具预览。交付区（`src/tui/delivery.hpp`）使用变更账本和可识别的主力检查命令结果（支持安全的 `&&` 前缀链、前导环境变量赋值与现代测试/构建工具，包含 `node tools/verify-v1.mjs`、`node npm/test-launcher.mjs`、`npm run check`、`pnpm`/`yarn` 检查、`cargo`/`go build` 与 `make`/`ninja` 等，仍严格拒绝 `||`、管道、分号、重定向与子 Shell 掩盖退出码）。在 `Halted`、`Cancelled` 及异常出口上统一调用 `render_interrupted()` 打印已发生变更、检查结果与恢复提示；停机后输入 `继续`/`continue` 会延续本轮 `changes_` 与 `delivery_`。

**新对话**　Ctrl+L 仅清除当前视图。`/clear` 先终止当前进程托管的全部持久 PTY 会话并写入 `trigger=clear` 的无摘要压缩事件，重置任务快照、文件读取版本和缓存显示，再清空回看区。未交付的收件与公告作为注记保留。恢复时按同一事件重置旧快照。最近对话和默认上下文查询遵守这个边界，显式步骤和原始事件仍支持复查。

**分层指令、不可变 `WorldState` 尾部增量、流中即时纠偏与待发队列**　`src/tools/prompt_builder.{hpp,cpp}` 通过 `PromptLayers` 与 `build_prompt_layers()` 将提示词拆分为永久不可变的 `base_instructions`（身份与精炼约定、交互模式与克制约定——含代码审阅 `[P0]`/`[P1]`/`[P2]` 严重度优先、诊断只读不改、模糊破坏性请求先澄清、多步首调 1 句前言、大改前 2–4 行交底、保留既有文件与纠偏即转——以及工作区/Git/工具纪律）和 6 个细粒度 `WorldState` 段：开发者策略层 `developer_policy()`（`<permissions instructions>`、`# Role: Commander/Worker`、`/swarm` 波次提示与懒加载 `<skills_instructions>`）及用户上下文层 `user_context()`（`<environment_context>` 与置于末尾且声明较低优先级的 `# AGENTS.md instructions`）。`ToolDispatcher` 构造时一次性抓取静态 `WorkspaceEnvSnapshot`，并经 `Log::setup_layered()` 写入日志：仅在初始建立、基础指令或工具表改变、或压缩/清空后的新窗口首次请求前发射 `session_meta(kind="setup")`；窗口内已发请求后若权限模式、波次状态或 Skill 发生变化，不改写前缀，而是追加 `context_delta` 尾部增量事件以保持 Prompt Cache 前缀不抖动。运行中输入非空内容后按 **Enter** 压入 `QueueKind::Steer`，可随时经 `SteeringPreempted` 立即抢占在途模型流（每轮上限 `kMaxPreemptsPerTurn = 16`）：调用 `waiting.retract()` / `retract_assistant()` 撤回未提交草稿，不写入残缺 `assistant_output` 或未配对调用，而是经 `src/corps/turn_steering.cpp` 写入 `context_note(source="user_steering")`（`jsonl_store.cpp` 投影时包裹高优先级指令框架），将 `step` 回退一步并立刻重新推理；若已在工具派发前或工具循环间（含批次 `spawn_unit`）收到 `Steer`，则补齐剩余未执行调用的配对 `tool_result`（`status: "skipped_by_steering"`、`changed: false`、`duration_ms: 0`，不计入 `blocked`）后立即重推理。按 **Tab** 压入 `QueueKind::FollowUp`（最多 8 条，输入框上方通过 `PendingInputPreview` 与 `Steer` 分栏预览，与跨兵团收件箱独立），不会抢占在途流或拦截当前工具，只在步间或下一轮自然送出。外部客户端也可通过 UDS 发送 `{"op":"steer","content":"..."}`（上限 32 KiB，活跃且未暂停轮次可用，队列上限 16 条）触发相同的流中/步间纠偏。中止、失败或路由变化会暂停自动发送。用户可以从队尾取回编辑。仅进入队列时不会记录 `user_input`，进程退出后无法恢复未发草稿。

**任务菜单**　模型等待期间空行按 Ctrl+C 打开菜单。数字只移动焦点，Enter 确认。有待发消息或暂存草稿时禁用后台选项。后台继续运行时保持原任务，终端可以返回 Shell。原任务结束且会话离线后可用 `resume` 续接。按键和退出语义见[终端控制](control.md#输入与任务控制)。

### 状态目录与会话恢复

同一用户状态目录下，每个项目由真实根路径的 SHA-256 前 16 个十六进制字符标识。Git 子目录会回溯到最近的仓库根。其他目录以启动目录为根。不会创建额外的 Git 工作树。

```text
~/.kilncode/
  config.yaml
  plugins/
  workspaces/
    .names.lock
    <项目标识>/
      sessions/<代号>.jsonl
      sessions/<代号>.sub/wave-01-unit-1.jsonl
      file_journal.jsonl
      file_journal.pending    # 受管写入意图，或待补记批次的账本偏移和行数
      file_journal.pending.jsonl  # 归档或追加失败后暂存的扫描记录
      file_journal.pending.objects/<sha256>  # 扫描归档失败时暂存可恢复内容
      blackboard.jsonl
      objects/<sha256>
      run/<代号>.{meta.json,sock,lock,inbox.jsonl,whitelist.json,policy.lock,stderr.log}
      run/<代号>.wave-01/     # 活跃波次执行者的临时信箱目录，结案或恢复后清理
      run/leases/{journal.lock,scan.lock,<sha256>.lock,git-write.lock,pkg-install.lock,build-test.lock}
      swarms/<session_id>.{meta.json,lock,sock,whitelist.json,policy.lock}  # 无指挥官蜂群看板（与普通兵团隔离）
      swarms/<session_id>.wave-01/  # 无指挥官波次临时目录，结案或恢复后清理
```

会话是单写者追加日志。除规格列出的核心事件外，`model_request` 保存重建请求所需的参数，`context_note` 保存战情板、收件箱和钩子输入，`context_delta` 保存窗口内权限、角色、波次、Skill、环境或 `AGENTS.md` 变化产生的尾部增量（保持不可变前缀不抖动），`upstream_retry`、`unit_error`、`turn_error` 记录异常。基础指令或工具表改变，或在压缩/清空后的新窗口发出首个请求前，追加 `session_meta(kind="setup")`（携带 `base_instructions`/`developer_policy`/`user_context`/`world_state`/`tools`）。`kilncode context <代号> --step N` 据此重建当时的模型输入，不含 HTTP 密钥。原始日志含用户代码与提供方返回的不透明块，本机持久保存，控制订阅不推送 `provider_opaque`。

跨协议重建时只回填同协议、同 Profile、同模型且未关闭思考模式的不透明项。当压缩边界晚于最近一次 `session_meta(setup)` 时，`project_request()` 直接重投影该 `compaction` 事件保存的 `developer_policy` 与 `user_context` 新窗口快照。对于 Responses 协议，投影早于当前窗口最后一个有效 `user_input` 的已完成历史轮次时，会裁剪缺少非空 `encrypted_content` 的原始未加密 `type: "reasoning"` 项，同时保留当前轮多步工具循环内的推理项、跨轮加密 `encrypted_content` 推理项与 Anthropic 思考块，确保实时请求与 `kilncode context --step N` 保持一致。工具调用 ID 和结果 ID 成对映射，并在投影末尾经两遍式 `normalize_history`（先 `ensure_call_outputs_present` 为缺失输出插入 `aborted` 合成结果，再 `remove_orphan_outputs` 剔除孤立输出）保证调用/输出严格配对。恢复时先将不完整末行单独存为 `.partial` 并 `fsync`（含父目录同步），再补齐未完成调用的未知结果。模型需要重新核实工具的副作用。共享的变更账本、收件箱和战情板在写锁（`LOCK_EX`）内按最后一个换行定位已提交的边界，读取侧使用共享锁（`LOCK_SH`）和 `O_NOFOLLOW | O_CLOEXEC` 并限制单行上限。追加前先隔离残行，写入失败则截回该边界。读到已换行的损坏记录仍报告原始字节偏移，不跳过坏行；空闲轮询读取收件箱失败时只告警退避而不写伪造的 `turn_error`。

会话写入者在整个会话期间持有独占锁。历史查询按读取时的文件长度只解析以换行结束的记录，无须再次取锁。调用方显式区分会话与共享日志，即使兵团命名为 `blackboard` 或 `file_journal`，也能在存活的终端中运行 `/show`、`/context` 和 `/stats`。

续接时用快照的 `seq` 定位日志中尚未反映的事件。新任务从 `user_input` 开始，`assistant_output.final` 区分最终答复和带工具调用的中间响应。这样即使快照落后，已确认的答复也不会再次请求模型。启动失败时仅自动移除本次新建、文件标识未变且仍为空的日志。若启动事件已写入，首次快照却未发布，可在原项目内用 `show` 查阅，再用 `resume` 显式恢复。缺失快照且包含后续任务的历史保留供核对，程序不会猜测进度。

自动压缩优先参考提供方上报的用量，对未计量的新内容按文本估算（忽略 base64 `signature` / `encrypted_content` 密文）。事件写入时同步累计本地估算值。若上游缺失输入计数或上报值不到本地估算的四分之一，压缩和水位显示改用本地估算。这个阈值用于识别异常小的占位值，无法精确替代上游分词器。日志与统计始终保留上游原始用量。默认阈值为当前 Profile 的 80%（若尾部存在模型尚未看到的 `assistant_output` + `tool_result` 循环，自动压缩暂将触发门槛放宽至 `context_limit`，避免未消费的工具结果在步间被提前压掉引发抖动）。为保持上游 Prompt Cache 命中率，`src/event/compactor.cpp` 坚持阈值触发块压缩（不做逐轮滚动观测遮蔽）：压缩提取最近目标、去重后的已读文件与 `search_files` 账本（`Inspected files:`，窗口内保留最多 64 项并经 `payload["inspected_files"]` 跨压缩延续直至 `/clear`，折叠已配对的只读 `tool_call` 并用 `tool(target)` 标注 `tool_result`）、失败工具结果的头尾摘录（按 UTF-8 字符边界切分；对超 560 字节的 `tool_result` 摘要补充 `[status, seq#<seq>, <lines>L/<bytes>B]` 回查锚点）、执行者摘要、变更和结论，并保存当前 `world_state`/`developer_policy`/`user_context` 快照，追加本地摘要锚点，不发起额外模型请求。重建只使用最后一个锚点及其后的事件。摘要按本地 `estimate()` 估算 Token 数扣减预算，始终计入 `setup_tokens_`，完整记录仍可查阅。自动与手动压缩都保留当前任务及上一次模型答复后尚未送达的补充消息；目标尚未完成期间还会跨多次压缩将已注入的 `user_steering` 原文（带高优先级前缀）保护进 `notes`，目标完成后（`goal_completed`）再转入摘要（`Steering:` 前缀，上限 1500 字节），回放时将已完成目标留在摘要原时序位置。新任务不会使先到的留言失效。若任务、待发送消息和工具合计超过配置窗口，推理前会提示分批处理。`/compact` 主动追加锚点。

每次记录 `model_request` 前都会复核当前用量。若没有摘要预算且用量过高，或压缩后仍超过 `context_limit`，程序拒绝发送超限请求，提示拆分输入或选择更大窗口。手动压缩没有剩余预算时也会报错。

运行时单独缓存最新的指令和工具表。压缩提交后，内存中的事件数组从最近的锚点开始，快照的 `context.resident_events` 显示数组长度。磁盘事件序号保持连续，跨协议映射调用 ID 时仍用全局序号。查询 `tail_turns` 时可按最近 50 轮的起始字节偏移回读跨越锚点的完整轮次。续接仍需一次读入并校验完整日志，核对快照和未完任务，准备首个请求时再释放锚点之前的事件。相关断言见[会话测试](../tests/sessions.py)。

交互模式在持有会话锁和打开上游连接前创建前台等待进程。会话进程始终持有同一条网络连接，前台 PID 负责转发信号并等候退出。选择后台后，会话进程更新在线 PID，恢复终端、脱离控制终端，前台进程交还 shell。后台只执行当前回合，结束后自动下线。需要人工裁决的操作继续等待原有控制台或 RPC，权限不会提升。

## 进程与文件

每个指挥官拥有独立的 UDS、收件箱和日志。自动标签在本地从首条任务提取。关键状态快照（`.meta.json`）、持久白名单（`.whitelist.json`）与待确认账本（`file_journal.pending`）均由同目录唯一临时文件（`O_CREAT | O_EXCL`）原子替换，并在落盘前 `fsync` 文件及同步父目录；发现时同时校验 PID 和共享实例锁（`LOCK_SH`），单条损坏或正在清理的元数据文件会被隔离跳过，崩溃回收时同步清空 `pid`。收件箱通过精确行字节偏移与 `MailItem` 消费，避免 `_through` 污染与内联回复重复注入。一般消息在工具调用批次结束时注入。共享战情板在下一次推理前读取增量。战情板和文件租约按项目隔离，跨项目定向寻址共用同一用户的状态目录。

收件按投递方式确认。起轮指令要匹配 `user_input`，普通消息要匹配含正文的 `context_note`。同步等到的回复只有在 `corps_send` 的 `tool_result` 已含回执时才算内联送达，恢复时按对端和原请求编号配对。被拒绝的指令记下拒绝终态。回信投递失败保留待发记录，受理方按原消息编号去重。离线入队在代号锁内复核会话。订阅端可以单向关闭写入，完整断开的连接在空闲轮询时也会被回收。

指挥官用 `spawn_unit` 接收单个任务或 `units` 数组。同一回复里的多个独立单任务合成一波，整体校验，按原始调用 ID 逐项返回结果。若混有其他工具、嵌套批次、文件冲突或超出槽位，整批在启动前返回错误并说明如何重新派工。任务可用 `required_tools` 声明所需的文件读写和命令能力。指定 `files`（含空数组）的执行者没有 `shell`，空数组还会禁用编辑。缺少声明的能力时，提示指挥官自己执行相应步骤，不扩大预设权限。

派工工具和预设不能改写用户的执行角色。分派时固定当前执行模型和推理强度，整波共享，用户中途调整会在下一波生效。一批先校验槽位、模板、任务与上下文长度（单条 `task` 限 32 KiB、`context` 限 64 KiB）和写入集合，清空同波残留目录后再通过 `posix_spawn` 启动新的 `kilncode --internal-worker-fd <fd>` 进程（标准流重定向至 `/dev/null`），经非阻塞 socketpair 发送初始化 JSON（含密钥与配置，不经命令行或环境泄露）并汇报状态与裁决请求。执行者之间不共享历史。单成员管道断开或损坏帧仅隔离该成员，不连坐强杀健康兄弟执行者。已完成的派工随当前任务一起恢复，汇总时出现断流无需重跑整波。返工使用下一波全新编号。指挥官的 `/swarm` 要求至少完成一波成功派工，或逐一复核失败或报告不完整的波次。后续波次失败不会抹去已有成功记录，失败原因仍保留在报告中。

执行者从私有通道接收用户选定的执行配置的窗口、压缩阈值和密钥来源。重新加载文件后先核对模型及服务目标，再使用会话内的临时密钥。只在本次生效的值不写回用户文件。

调度器收到进程组登记消息时，从同一次系统查询取得进程组和父进程。短命令可能在消息处理期间正常退出，重复读取已经被回收的进程会误丢成员报告。真正发送中止信号前会重新检查进程组、启动时间和目标状态。

成员按本轮的波次与代号区分。分配事件只记录计划，实际启动由子进程确认，未启动和启动后中断分别统计。执行中与续接时都通过同一个转换函数把成员报告写入 `active_units` 和 `last_units`。`WaveOutcome` 区分尚未派工、失败、报告缺失、复核和成功。失败后的复核要在后续模型响应中用 `verify_wave` 指定波次，读实际文件或执行有输出的成功检查。目录列表、静默命令、公告和同批调用都不能作为证据。只有一个待复核波次且其中有成员成功时，仍兼容不带编号的文件复查。复核保留失败事实。程序可核对目标波次及检查结果，检查与任务的语义相关性仍需审阅。

派工事件带有调用编号、波次编号与成员代号。如果成员报告已经写入但外层调用没有提交结果，续接会根据原任务清单重建报告，同时清理残留 `run/<代号>.wave-*` 目录。缺少成员时列出 `missing` 并要求核实，避免强制重派。波次报告超 24 KiB 时按阶压缩，优先保留 `name`、`actor`、`ok`、`process_ok`、`upstream_failed` 与限量 `changes`/`risks`。执行者退出状态 `process_ok` 与任务结果 `ok` 分开记录。业务插件失败和 `shell` 失败按命令/参数独立记入 `risks`，只有同一插件同参数或同一 `shell` 命令重试成功才清除对应风险。

波次报告的每档压缩都从原始成员报告生成。`changes` 和 `risks` 的可见条数加上各自的 `*_omitted` 等于原始条数。若最终只保留计数，非空数组对应的 `*_count` 记录原始总数。正常结案与中断恢复使用相同的编码规则。

| 参数 | 边界 |
| --- | --- |
| `files: []` | 只读，可在波次内通信 |
| `files: ["src/a.cpp"]` | 只允许内置编辑工具写入列出的精确路径，不提供 Shell |
| 省略 `files` | 可使用常规编辑和 Shell，适合独立构建、调查等工作 |
| `max_turns`、`timeout_sec` | 可在默认上限内缩短本次派工时长 |
| `preset` | 提供执行者提示词和可选的工具限制，模型与强度由用户指定 |

执行顺序为前置钩子、权限判定与审批（`auto` 模式下工作区钩子同样需经授权；`src/security/exec_policy.{hpp,cpp}` 与 `src/security/permission_gate.cpp` 在放行路径使用严格 POSIX 词法分段器 `parse_safe_word_segments()`，在危险扫描路径递归解包 `sh`/`bash`/`zsh`/`dash`/`ksh`/`fish -c|-lc`、`sudo`、`env`、`trap`、`xargs`、`eval`、`command`、`exec`、`nohup`、`nice`、`timeout` 与 `find -exec` 至深度上限 `kMaxDangerWrapperDepth = 8`；`classify_shell_danger()` 对 `ForcedRm`/`DestructiveGit`/`DestructiveSystem`/`WrapperDepthExceeded` 直接短路跳过 LLM 审核器升级人工审批并置 `allow_whitelist = false`，对 `OutsideWorkspaceAccess` 阻断白名单直通并附 `danger_warning` 与 `workspace_root` 交由审核器核查；88 项 Codex 禁用白名单前缀 `kBannedPrefixes` 禁止对通用 Shell、解释器、包管理器 `run`、裸 `git` 及危险包装器加白；`summarize_apply_patch()` 复用 `parse_codex_patch()` 作为审批与执行的唯一真相来源并在含删除或畸形补丁时禁用白名单）、资源租约、实际工具、文件变更记录、后置钩子。等待审批前不会占有工具所需的重操作租约。对于连续 2 个及以上的无 `pre_tool`/`post_tool` 钩子、非插件、不含 `verify_wave`、参数校验通过且在 `full` 模式或已通过白名单放行的纯只读内置调用（`read_file`、`search_files`、`corps_list`、`corps_inspect`、`board_read`；L2 执行者仅限 `read_file` 与 `search_files`），`src/corps/tool_batch.{hpp,cpp}` 按每批上限 `kMaxParallelReadCalls = 8` 用 `std::async` 并发执行（优先复用流中预取到的 `ReadPrefetchMap` 结果），并在整步范围施加 `step_read_cap = min(output_limit * 2, max(8192, context_limit * 3 / 4))` 公平注水预算裁剪，再通过 `Harness::ReadCommit` / `commit_read()`（受 `seen_mu_` 保护）按原始 `call_id` 顺序确定性更新 256 项已读 LRU 并追加 `tool_result`；写入工具、`shell`/`exec_command`、插件与带钩子调用维持严格串行，并在执行前清空剩余预取建立写屏障。超 `output_limit`（24 KiB）的非 JSON 工具与 Shell 输出统一经 `clip_middle`（`src/core/common.cpp`，UTF-8 与换行边界感知的 50/50 头尾保留，插入 `... [truncated <bytes> bytes / <lines> lines] ...`）截断，保留开头上下文与尾部错误栈。Shell、`exec_command` 和插件用独立进程组。执行者通过现有通信通道登记和注销子进程组（`WNOWAIT` 钉住僵尸领头进程避免 PGID 复用）。取消时指挥官同时向执行者及其已登记的组发 SIGTERM，共用 1.5 秒宽限期，再对残留组发 SIGKILL。指挥官轮次阻塞项由 `TurnOutcomeTracker`（`src/corps/turn_outcome.{hpp,cpp}`）维护：忽略只读搜索/比对命令的 `exit 1`，在后续测试命令通过或 `apply_patch`/`edit_file` 同路径修复成功后自动清理旧阻塞项，并在只读诊断轮次结束时清空早于终答步骤的测试退出码失败（L2 执行者仍严格保留精确重试解除规则）。执行者失败的详细原因通过结构化结果回到指挥官。即使只有部分成员成功，派工报告仍能按 JSON 读取。Responses 在失败的对象中加入 `tool_status`，Messages 使用原生的 `is_error`。

**OS 工作区沙箱与 `UnifiedExec` 持久 PTY**　`src/harness/sandbox.{hpp,cpp}` 为 `shell` 与 `exec_command` 提供零外部依赖的内核级工作区写隔离（`auto` 模式默认 `SandboxMode::WorkspaceWrite`，`full` 模式默认 `DangerFullAccess`，可通过 `KILNCODE_SANDBOX=workspace|on|1|strict|off|0|full` 覆盖，`strict` 在缺少内核能力时 fail-closed）：Linux 端采用纯内核 `unshare(CLONE_NEWUSER | CLONE_NEWNS [| CLONE_NEWNET])` + `MS_REC | MS_PRIVATE` + `/proc/self/mountinfo` 标志保留只读重挂 + 私密 `/tmp`（工作区直接位于 `/tmp/<dir>` 时保持 `/tmp` 只读并改用私密 `/var/tmp`）+ 真实工作区读写绑定 + `.kilncode`/`.agents`/`.aws` 及 `.git` 只读覆挂（追踪最多 40 跳符号链接与 `.git` `gitdir:` 指针，缺省目录以引用计数 `PlaceholderHold` 占位并覆挂只读 `tmpfs`）+ `pivot_root(".", ".")` + `PR_SET_NO_NEW_PRIVS`（零 `bwrap` 依赖，父进程 `fork()` 前预计算异步信号安全 `SandboxPlan`）；macOS 端经系统自带 `/usr/bin/sandbox-exec` 施加默认拒绝 SBPL 策略（允许只读、PTY、`/dev/null` 与排除受保护元数据及符号链接/`gitdir:` 的工作区写入，拒绝删除工作区根目录与 `fcntl(80|110)`）。`allow_git_write` 严格仅由本地 `lease_for(command)` 推断的 `inferred == "git-write"` 决定，绝不信任模型传入的 `lease` 参数。`src/harness/pty_exec.{hpp,cpp}` 由 `ToolDispatcher` 托管 `PtyExecManager`（上限 64 会话、LRU 淘汰优先已退出会话并保护最近 8 个），提供 `exec_command`（支持真实 PTY 24×80 或管道模式、工作区内相对 `workdir`、`yield_time_ms` 250..30000 ms 与 `NO_COLOR=1`/`TERM=dumb`/`PAGER=cat` 确定性环境覆写）与 `write_stdin`（支持交互输入、`\x03` 向进程组发 `SIGINT` 及空字符串轮询 500..30000 ms，受限 `files` 的 L2 执行者隐藏）。后台抽水线程配 1 MiB `HeadTailBuffer`（512 KiB 头 + 512 KiB 尾 + 精确 `omitted_bytes`）按 Codex `Chunk ID`/`Wall time`/`Process exited|running`/`Original token count`/`Output:` 格式回传，并由 `CollectGuard` 在 `exec_command` 取消时回收新进程组、在 `write_stdin` 取消时保留持久会话；`/clear`、停机与退出时统一回收全部 PTY 会话；`auto` 模式下 `write_stdin` 仅放行已授权会话的空轮询，非空输入一律走审批且不可加白。

**无指挥官蜂群看板与全局只读总览**　`WaveScheduler` 通过纯虚接口 `WaveHost` 解耦，`Corps` 与 `src/swarm/swarm_board.cpp` 的 `SwarmBoardRunner` 共用同一执行者派发、进程组回收与安全护栏。无指挥官蜂群数据存放在 `swarms/<session_id>.*`（以规范 `session_id` 为唯一标识，支持自动起名与显式 `--name`，与 `run/` 严格分离），状态流转为 `open -> running -> stopped -> closed -> open`。写调度实行单线排他（`LOCK_EX|LOCK_NB` + 仅存哈希的 `lease_token_hash`），派发默认采用用户配置的执行模型与 `full` 权限并在波次结束后自动停跑；选择 `auto` 时通过 `board approve` 裁决，无人响应经 `approval_timeout_sec` 自动拒绝且等待期间不占租约。成员失败保留现场与失败原因，同仓与普通兵团共享 CAS 锁、文件账本与按成员 `rollback`，`clean` 与 `gc_objects` 同步保护 `swarms/` 记录与对象。外部可用 `kilncode board list/read`、普通指挥官可用只读白名单工具 `board_read`（对 L2 执行者完全隐藏并拒绝）与零推理命令 `/boards [--all]` 公开观测，全过程 `reap=false` 零盘写并脱敏。`kilncode overview` 启动独立回环服务 `web_overview` 与内置 `ui/overview.{html,css,js}`，仅挂载 `GET`/`HEAD`（其余方法一律返回 HTTP `405`），一屏呈现本机军团/兵团与纯蜂群态势。

内置 `read_file` 对目录返回排序后的清单，按大小写无关规则跳过 `.git`、`.env`、`.kiln-write-*` 等私有或临时条目；通过 `is_workspace_skill_relpath()` 与 `Files::checked(..., allow_skill_read=true)` 仅对只读路径放行工作区顶层 `.kilncode/skills/<name>.md`（`auto` 模式白名单免审，严格拒绝符号链接、目录、嵌套子目录及其他 `.kilncode/*` 文件，`edit_file` 与 `apply_patch` 写入侧一律禁止）。内置 `search_files`（`src/harness/file_search.{hpp,cpp}`）全程进程内通过 `openat(O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)` 执行只读正则/子串与路径 glob（支持 `**` 与单级 `{a,b}` 展开）检索，零外部子进程与零盘面扫描开销（深度限 64、文件数限 100000、单文件限 1 MiB、跳过二进制与构建/依赖目录、异常或超长正则自动回退字面量匹配），在 `auto` 模式下复用 `read_file` 白名单并参与并发只读批处理。普通文件的已读版本按 LRU 保留 256 个（线程安全锁 `seen_mu_` 保护）。已有文件须先读再改，单文件限 1 MiB 文本。内置 `edit_file` 用路径锁、纳秒级修改时间和 SHA-256 检查版本，支持 CRLF 匹配与同目录原子替换；`old_str` 0 命中或多次命中（含 CRLF 匹配）时给出精确诊断并列举最多 6 个命中行号，成功摘要附 `(+added/-removed lines)`。内置 `apply_patch`（`src/harness/apply_patch.{hpp,cpp}`，受限 `files` 的 L2 执行者隐藏）实现精确 Codex 补丁语法（`*** Begin Patch` ... `*** End Patch`、宽松 heredoc 剥离、`Add/Delete/Update/Move to` 与 `@@` 锚点）与 4 遍 Unicode 模糊定位 `seek_sequence()`（精确 -> 去尾空白 -> 去首尾空白 -> Unicode 标点/空白归一化），按字典序一次性加齐所有目标路径租约，先在内存完成全部 CAS 已读校验与替换计算，再持 `journal.lock` 经 WAL/账本逐项原子提交（重命名先写目标再删源，回滚可还原双方），单文件同样限 1 MiB 无 NUL 文本。防区检查在线实例锁并提示目录前缀归属。

已有路径按磁盘目录项规范化。派工时，两个仅大小写不同的名称若指向两个已存在的独立文件，可分别分配和回滚。若它们指向同一文件，或尚不能确认是两个独立文件，拒绝重叠分配。回滚按实际路径分组，不按操作系统名称推断卷的大小写规则。

### 文件归属与回滚

每次新建会话生成 `session_id`，写入会话事件、运行快照和账本。续接复用该值，同一波执行者继承指挥官的值。启动与 `clean` 依次取得命名锁和实例锁。清理保留实例锁文件，确认离线后才删除日志，最后移除元数据。等待锁期间若代号已经换代，续接会拒绝启动。

`kilncode journal <代号>` 按当前会话和执行者前缀过滤。CLI 省略代号时查全项目历史，包括已清理的会话。交互终端的 `/journal` 默认查当前兵团，也可指定代号。缺少会话标识的旧记录仅供查阅。旧会话首次续接时获得新标识，后续修改可以回滚。

`rollback` 倒序读账本，只用原始修改还原文件。每条撤销标记只覆盖它之前、同会话、同路径、同一 `rolled_back_turn` 且属于 `rolled_back_owner` 或其执行者的修改。例如指挥官将文件从 A 改为 B，执行者再改为 C。先撤执行者回到 B，再撤指挥官仍能回到 A。重试跳过已撤销的修改。净变化为零时记 `unchanged`，不计入恢复文件数。CLI 和终端只传目标轮次，本次回滚的操作编号由文件层统一生成。

- **受管修改**。内置编辑先取路径锁，再取 `journal.lock`。回滚从账本锁开始，核对所有目标的版本和快照后逐一恢复。两者都先归档可恢复的前后内容，核对已有对象，检查新对象的同步结果，按进程真实 `umask` 或回滚目标权限把变更与追加偏移原子写入工作区唯一的 `file_journal.pending`。临时文件在 `renameat`/`linkat` 前完成 `fchmod` 与 `fsync`，发布后同步父目录，再追加账本并移除待确认记录（事件发布在释放 `journal.lock` 之后进行，避免与只读查看形成跨进程死锁）。
- **只读查看与修复**。查看账本不改写待确认记录。若 JSONL 文件正被独占写入，`kilncode journal --json` 立即提示 `journal busy`，UDS `changes` 返回 `busy=true`，稍后重试。显式运行 `kilncode journal --repair --json` 或发起下一次写入或回滚时，程序在账本锁内核对已提交记录。受管写入若已经记账则去重，若磁盘内容和权限匹配后像则补记，仍匹配前像则清除未执行的意图。其他情况保留现场并报告冲突，阻止继续受管写入和回滚。修复不会重放文件操作。
- **扫描型修改**。Shell 和声明可写的插件取得各自的资源租约后，共用工作区的 `scan.lock`，串行执行前扫、调用和后扫。仅扫描与归因阶段持有 `journal.lock`。外部程序运行期间可以并发受管编辑。后扫从前扫记录的账本偏移开始，逐项比对并发修改的前后像，分别记录首尾及相邻修改之间的差异。晚于受管修改补记的前段差异用 `precedes_offset` 指向相邻受管记录的结束偏移。按父级回滚时，先按账本提交顺序过滤已撤销的修改，再按实际写入顺序逆推版本。扫描排除的路径不参与归因。执行中或执行结束后等待账本锁时收到取消，先完成归因，释放锁后发布变更，再处理取消。
- **扫描归档失败**。外部写入已经生效时，工具报告 `changed=true` 和错误。已提交的变更仍会发布。能写状态目录时，未提交的后续变更逐行写入 `file_journal.pending.jsonl`，同步后再将起始偏移和行数原子写入 `file_journal.pending`。归档失败的可恢复内容临时按摘要存放。先修复状态目录，再执行 `kilncode journal --repair --json`，核对后仅补写缺失记录。若连待确认记录也无法保存，须人工核对磁盘，勿直接重复命令。
- **扫描限制**。扫描按修改时间、状态变更时间、inode、大小和权限判断是否可复用快照，留出 1 秒时间窗口。通过 `openat(O_NOFOLLOW)` 按 64 KiB 分块读取，增量计算摘要。每次扫描最多保留 64 MiB 文本，二进制、超出单文件文本限制或未变化的内容会释放缓冲区。这个预算不包含路径、元数据和其他进程内存。超过 64 MiB 或无法读取的文件保留存在信息，无法确认的一侧标记 `unknown`，仅确认不存在时使用空摘要。链接和无法进入的目录也会阻止相关路径被误判为新建。二进制、超限、含已知密钥或任一版本不明的变更不能自动回滚。
- **排除项**。扫描按大小写无关规则排除 Git 元数据、常见密钥文件（如 `.env*`、`.envrc`、`.npmrc`、`.netrc`、`.aws`、`.pypirc`，保留 `.env.example`）、临时写入文件（`.kiln-write-*`）、状态目录、`.DS_Store` 和常见构建及依赖目录。

多文件恢复没有文件系统级事务保证。工作区外部程序不遵守应用内的锁，事后扫描也无法隔离任意第三方写入。遇到冲突先保留现场，与修改者核对后再合并和验证。

## 构建与测试

依赖以 CMake 为准。使用 POSIX 轮询与小型参数解析器，FTXUI 负责终端布局，cpp-httplib 提供本机控制台；SHA-256 在 macOS 上使用系统 CommonCrypto，在 Linux 上链接 OpenSSL `libcrypto`。静态网页资源与默认配置编译进可执行文件。与运行时无关的测试使用 Python 标准库启动真实程序、伪终端、回环模型服务和 UDS。浏览器测试单独用 Playwright。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure --no-tests=error
python3 tests/dashboard.py build/kilncode
```

最后一项需要 Node.js、Playwright 和 Chromium。可用 `CHROMIUM_BIN` 指向系统 Chromium；macOS 未设置时会自动探测系统 Chrome / Chromium / Edge。测试不使用个人密钥。离线构建可通过 `FETCHCONTENT_SOURCE_DIR_FTXUI`、`FETCHCONTENT_SOURCE_DIR_HTTPLIB`、`FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON`（或 `-DJSON_INCLUDE_DIR=...`）和 `FETCHCONTENT_SOURCE_DIR_LIBYAML` 提供与 [CMakeLists.txt](../CMakeLists.txt) 一致的源码目录。

| 套件 | 主要验证内容 |
| --- | --- |
| `kernel` | 上游档位、协议互转、分段 SSE、五次停机、日志修复、压缩、文件边界 |
| `collaboration` | 多终端、连续控制请求、跨项目回信、审批先决、锁与竞争写入、暂停和进程回收 |
| `swarm` | 执行模型与档位锁定、并行派工、跨波次抢写、按执行者回滚、越权、超时、失败报告、返工编号与冷归档 |
| `swarm_board` | 无指挥官多仓开板、单线接管互斥、自动停跑、`stop --all`、`resume`、同仓 CAS/回滚、`auto` 超时拒绝、第三指挥官 `board_read`/`/boards` 与 L2 隔离 |
| `overview` | 全局只读总览回环鉴权、非 `GET`/`HEAD` `405` 能力隔离、零盘写发现、SSE 限流与脱敏 |
| `extensions` | 加载与覆盖、常驻进程、钩子、模板与脚本生成 |
| `web` | 同源验证、订阅、裁决、后台续接和关闭 |
| `rollback` | 同名会话与执行者、旧账本、错序撤销、归档失败和中断补记 |
| `scans` | 跨租约归因、超限与不可读版本、目录和链接变更 |
| `sessions` | 会话中断、回执、收件钩子、待发消息和首次启动失败 |
| `wave_recovery` | 波次重建、并发取消、插件输出和任务风险 |
| `protocols` | 断流、自动发现、历史重建、审核预算和用量统计 |
| `protocols_telemetry` | 实时流式遥测、`Retry-After: 0`/长窗口封顶、数字 SSE 错误码、403 限流区分、`max_tokens` 部分保留与交互停机恢复 |
| `contracts` | 跨模块依赖、发布与文档约束 |
| `providers` | 新增 API 提供商、配置写入、协议与错误保留 |
| `catalog` | 目录增量、手填模型、临时密钥、并发修改、窄屏确认和项目候选限制 |
| `routing` | 命令行参数、模型切换、跨会话续接和并发选择 |
| `terminal` | 全屏绘制、滚轮与键盘翻页、只清屏、伪终端按键、窄屏、粘贴、历史草稿、文件与协作者补全、消息排队 |
| `activity` | 持续计时、并行分工、读操作折叠、失败首行、脱敏、详情与完成后的成员记录 |
| `cockpit` | 无侧墙对话、常驻实时脉搏、多执行者蜂群停靠栏、`Alt+B`/`Ctrl+J`/`@` 键位、停靠式审批、复合验证识别与步间引导注入 |
| `steering_and_feedback` | 流中 `Enter` 即时抢占、`Tab` 队列分离、UDS `steer` RPC、工具期 UTF-8 退格编辑与 `↷` 跳过展示、脱敏 Shell 实时尾行与中断交付 |
| `forge_and_skills` | 参数化 `shell_template` 聚类与安全生成、防 symlink `.kilncode/skills/*.md` 写入与懒加载索引 |
| `harness_alignment` | 分层 `instructions` 与单次 `setup` 稳定性、`.kilncode/skills/*.md` 读写正反例、`edit_file` 诊断与 `clip_middle`、审核器 `workspace_root` 约束、Responses 线缆/SSE/`phase`/`incomplete`/跨轮未加密推理裁剪/Keep-Alive 复用、并发只读批处理与 TUI 流式渲染 |
| `codex_parity_v2` | Codex `ResponseItem` 线缆与 `context_delta` 尾部增量、Anthropic `cache_control`、`normalize_history`、`apply_patch` 4 遍模糊定位与原子回滚、零扫描并发 `search_files`、步级读取预算与 `Inspected files:` 压缩、指挥官 `blocked` 卫生、`exec_policy` 0-Auditor 危险门禁与 88 禁用白名单前缀、OS 工作区沙箱与 `.git` 保护、持久 PTY `exec_command`/`write_stdin`、流中只读预取及 Markdown/diff/实时工具期输入 TUI |
| `terminal_exit` | 退出别名、审批忽略鼠标、前台与无前台进程组的中止、任务菜单、流中草稿、挂起恢复、慢终端缩放与终端还原 |
| `onboarding` | 空白配置、手写 YAML、缓存统计和后台续接 |
| `tui_session` | 首次连接、缺密钥、窄屏启动、取消后复用、管道输出 |
| `dashboard` | 交互控制台（列表/状态乱序、断流草稿、审批、模型档位联动、窄屏）与全局只读总览页（态势计数、模式分布、只读 DOM/405 隔离、SSE 与窄屏） |
