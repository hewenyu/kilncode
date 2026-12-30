# 同机兵团与控制接口

## 查看和通信

每个 `kilncode` 进程负责一个长期存在的指挥官。启动不需要中心守护程序。自动分配的代号在同一个状态目录中唯一，`--name` 可以指定代号，后续用 `resume` 重新打开。免模型的控制请求和唤起对方推理的协作指令分开处理。

| 操作 | TUI | CLI |
| --- | --- | --- |
| 添加连接或更新密钥 | `/provider` | `kilncode provider add team --base-url https://api.example.com/v1 --model team-model --api-key-env TEAM_API_KEY` |
| 按角色选择模型和强度 | `/model`、`/effort` | `kilncode --provider team --model team-model --effort high` |
| 设置上下文窗口与压缩比例 | `/window` 选择角色，或输入 `/window commander`、`/window executor` | 编辑[模型配置](configuration.md) |
| 查询可用配置 | `/models` | `kilncode models` |
| 查看本项目 | `/corps` | `kilncode ls` |
| 查看所有项目 | `/corps --all` | `kilncode status --all --json` |
| 检查指定兵团 | `/status ci` | `kilncode status ci` |
| 发送协作指令 | `@ci 请汇报测试结果` | `kilncode send ci "请汇报测试结果"` |
| 紧急提醒 | `/urgent ci 暂停发布` | `kilncode send ci --urgent "暂停发布"` |
| 留言或复查 | `/msg ci 更新了部署契约`、`/inbox` | `kilncode show ci` |
| 声明、取消防区 | `/claim src/* include/*`、`/claim -` | `kilncode status ci` 可查看 |
| 共享简报 | `/post 制品格式已确定`、`/board` | 使用 `blackboard_post` 工具 |
| 公开蜂群看板（只读） | `/boards [--all]` | `kilncode board list [--all]`、`kilncode board read <session_id\|名称>` |
| 无指挥官蜂群调度 | — | `kilncode board open\|takeover\|dispatch\|complete\|approve\|stop\|close\|resume` |
| 全局只读态势总览 | — | `kilncode overview [--port 端口]` |
| 调度控制 | `/pause [代号]`、`/resume [代号]`、`/abort 代号` | 通过 `rpc` 发送 `control` |
| 账本与回滚 | `/journal [代号]`（无参默认当前兵团）、`/rollback [轮次]` | `kilncode journal [代号]`（无参查全项目）、`kilncode rollback 代号 [轮次]` |
| 插件与清理 | `/forge 哈希 插件名`、`/clean 代号`、`/clean --all` | `kilncode forge 哈希 插件名`、`kilncode clean 代号`、`kilncode clean --all` |

`/status`、`/corps`、`/boards` 和控制台浏览操作不会唤醒模型。模型可以调用 `corps_list(all=true)` 发现其他项目，`corps_inspect` 获取摘要，`corps_send` 发送协作指令，`board_read` 只读查询公开的无指挥官蜂群看板（`auto` 模式下默认白名单放行，对 L2 执行者完全禁用）。`wait_seconds` 最多等待 60 秒，按消息编号匹配回执。对方未及时回复时保留异步回信。回复和留言不会自动再唤起推理，避免对答循环。回信按原消息编号写入收件箱，即使发件人的控制连接暂时不可用也能投递。写入失败时保留待发内容，在续接时重试。停机后如用新任务替代旧任务，原发送方只会收到中断通知。暂停会中止当前任务并回收执行者，继续只恢复接收新任务。紧急消息立即提醒，需要停止工具时明确使用中止操作。

## 输入与任务控制

- **首次连接**　直接启动 `kilncode` 后按 Enter。先选服务预设（`OpenAI`、`Anthropic` 或自定义服务，内置预设跳过地址填写且提前确定协议），输入密钥并选择主力模型后即进入确认页；执行模型默认跟随主力、上下文窗口与压缩比例自动识别，确认页按需展开「单独配置执行模型」或「调整上下文窗口」，全程 4–5 屏完成。按 Esc 返回不会丢失无关已填项，确认前不会写入配置。
- **选模型与帮助**　在 `/provider` 的已有服务中刷新目录或手填 ID，自动套用建议窗口并支持「仅添加到列表」或「添加并立即切换」。`/model` 直达主力模型选择（内置 `⇄ 切换执行模型` 入口，亦支持 `/model executor`），按空格分隔多关键词交集筛选，从强度页按 Esc 返回保留筛选和高亮。`/help` 按「日常与模型 / 蜂群与协作 / 上下文与检查 / 文件与插件 / 调度与退出」五组分类展示。选定的执行模型与强度用于下一波全部成员，派工参数和预设无法替换。
- **全屏**　支持备用屏幕的终端默认独占显示。窗口变窄时先减少提示和装饰。启动时设置 `REDUCE_MOTION=1` 可跳过标志动效。退出、转入后台、Ctrl+Z 挂起都会交还原屏，运行 `fg` 回到挂起前的应用。管道、重定向和 `TERM=dumb` 不启用全屏工作区。
- **回看和复制**　把指针放在对话区，滚轮每格移动三行。回复生成和工具执行时也能回看，草稿和光标位置保留。若终端未转发鼠标事件，编辑时可用 PgUp、PgDn 翻页，End 回到最新一行。需要复制时，在支持的终端按住 Shift 拖选文字，再用终端的复制快捷键。
- **列表和审批**　指针位于命令或模型选择面板时，滚轮每格移动一项，在首尾停下。按 Enter 确认。审批面板保留上方近期对话上下文与水平分隔线（不再整屏清屏），忽略鼠标事件，输入裁决（`裁决 [1/2/3]`）后按 Enter 提交。
- **只清屏**　空闲时按 Ctrl+L 收起已显示的对话，模型仍然记得上一轮，未发草稿也会保留。此操作不会擦除 Shell 的滚动历史。无全屏时只显示提示。
- **开始新对话**　单独输入 `/clear` 或 `clear` 后回车。新请求从当前模型和工具配置开始，旧任务、摘要和工具观测不再随请求发出。还未交付给模型的协作留言会保留并提示。若有排队消息，先用 Shift+← 或 Alt+↑ 取回处理。代号、路由、权限、文件和回滚账本不变。两个清屏操作都不调用模型。
- **查看旧记录**　`/show` 可查看会话事件，`/context 1` 可查看第一个模型请求。Ctrl+R 仍可检索本进程的输入历史。删除指定离线历史用 `/clean 代号`，批量用 `/clean --all`，查看名单之后输入 `yes` 确认。输入 `/cle` 后按 Enter 只补全，核对完整命令后再按 Enter。

- **命令与草稿**　输入 `/` 逐字筛选，↑↓ 移动，Tab 补全，Enter 确认，Esc 收起。清理、退出、回滚和带必填参数的命令用前缀确认时只补全。空行按 `?`，编辑时按 Ctrl+G 查看快捷键。`Ctrl+J`、`Alt+Enter`、`Shift+Enter` 或行尾 `\`+Enter 换行，长粘贴折叠成行数提示，提交时还原原文。`Alt+B`/`Alt+F` 与 `Ctrl`/`Alt`+←→ 按词移动且不会误触发中止当前模型请求；无补全弹窗时按 `Shift+Tab` 可在 `auto` 与 `full` 模式间切换（全局或 `--mode auto` 锁定时拒绝降级为 `full`）。
- **实时遥测与蜂群停靠栏**　对话区采用无侧墙（无 `│`）水平分隔布局以便直接拖选复制；输入框上方常驻单行实时脉搏（语义阶段、耗时、`↓ tokens`、`~tok/s`、缓存与上下文占比及限流重试倒计时），下方显示模式提示栏与常驻多执行者蜂群停靠栏（`● main` 与各 `○ <成员>` 任务、耗时、用量及 `+ N more`）。空输入框按 `↓` 可聚焦停靠栏成员并按 Enter/`Ctrl+O` 查看详情；`Ctrl+O` 与 `Ctrl+T` 均用于展开思考耗时、工具 3 行预览与 `执行详情`。
- **文件与协作者**　在行首或空白后输入 `@` 加名称片段。←→ 保持在输入框内移动光标，`Shift+Tab` 或 `Ctrl+N` 在全部、文件、协作者间切换，↑↓ 选择，Enter 或 Tab 插入，Esc 保留原文。文件只插入相对路径，带空格的路径通常会加引号。补全跳过隐藏项、符号链接和常见构建目录。只有行首的 `@代号 指令` 会触发协作投递。
- **历史与剪切**　Ctrl+R 搜索当前进程的输入历史，Enter 取回编辑，Esc 返回原草稿。Ctrl+W 剪切上一个词，Ctrl+U 或 Ctrl+K 剪切到行首或行尾，Ctrl+Y 粘回（空闲时 `Ctrl+C` 清空草稿也会存入剪切板以便 `Ctrl+Y` 恢复）。
- **排队与步间引导**　等待模型或工具时输入下一条，按 Tab 加入队尾并在输入框上方可见预览（最多暂存八条）。多步工具轮次中，指挥官会在工具步骤之间自动取出队首补充指令注入上下文并显示 `↳ 已注入补充指令`；单步轮次则在本轮完成后按顺序发送。命令和协作指令须在空闲时执行。Shift+← 或 Alt+↑ 取回最近一条，重新排队或提交后恢复先前的草稿。当前轮中止、失败或路由改变时队列暂停，取回核对后再提交。退出进程会丢弃未发送内容。
- **中止和后台**　等待模型时，关闭弹窗后按 Esc 中止请求。输入框为空时 Ctrl+C 打开任务菜单，可选择取消任务、后台运行或退出。方向键或数字只移动焦点，按 Enter 执行，Esc 返回。还有排队消息或暂存草稿时无法转入后台。菜单会提示退出会丢弃未发消息。有草稿时 Ctrl+C 直接中止请求并保留草稿。工具执行期间 Ctrl+C 请求取消。
- **退出**　空闲时在一秒内连按两次 Ctrl+C，第一次会清空已有草稿。若取回的消息已清空但另有暂存草稿，按 Ctrl+D 先恢复草稿。普通空行按 Ctrl+D 可直接退出。`/exit`、`/quit`、`exit`、`quit`、`exit()` 或 `quit()` 单独成行时均在本地退出。待会话离线后运行 `kilncode resume <代号>` 续接。

`journal` 默认只读，遇到正在写入的账本会告知忙碌。确认状态目录可写后，用 `kilncode journal --repair` 补记。网页发消息和切换草稿时使用会话 ID，可防止兵团清理后重用代号时把旧草稿发送给新会话。

## 本机接口

以下命令假定已有名为 `ci` 的在线会话，且 `team` 是执行者可选的配置名。请按 `kilncode models` 的实际结果替换示例中的配置名和强度。

`kilncode ls --all --json` 返回每个兵团的 `socket` 绝对路径。使用 Unix Domain Socket，每行一个 UTF-8 JSON 帧。普通请求返回带 `ok` 的对象。`subscribe` 先返回 `subscribed`，之后持续推送事件。收到 `state` 时可用 `snapshot` 字段更新快照。掉线后重新订阅并拉取一次快照。

```sh
kilncode rpc ci '{"op":"snapshot"}'
kilncode rpc ci '{"op":"tail_turns","limit":3}'
kilncode rpc ci '{"op":"changes"}'
kilncode rpc ci '{"op":"switch_model","role":"executor","profile":"team","reasoning_level":"low"}'
kilncode rpc ci '{"op":"set_reasoning","role":"commander","reasoning_level":"high"}'
kilncode rpc ci '{"op":"control","action":"pause"}'
kilncode rpc ci '{"op":"control","action":"resume"}'
```

- `snapshot` 含 `routing`、`candidates`、`context`、`territory`、`active_units`、`last_units`、`changes` 和 `pending_approvals`。非法档位的 UDS 错误对象包含 `available_levels`，客户端 `rpc()` 抛出的 `RpcRejected` 亦完整保留该字段（直接 UDS 客户端可据此展示合法档位列表）。
- **按轮查看蜂群进度**　`active_units` 列出当前波次，`last_units` 保留同一轮已结束的所有波次。按 `turn_id`、`wave_index` 和 `actor` 区分成员。`model` 和 `reasoning_level` 记录派工时的执行设置，`route_source=user_executor` 表示来源是用户选择的执行角色。
- **核对实际启动**　`kilncode show ci --json` 中的 `subagent_spawn` 记录已分配任务，`wave_size` 是这波计划人数。子进程进入执行回合后才有 `subagent_started`。用 `subagent_result` 的 `started` 和 `status` 区分成功（`done`）、失败（`error`）、中断（`interrupted`）和未启动（`not_started`）。恢复时没有收到报告的成员单列为 `missing`。
- 同一 `session_id` 内按 `revision` 比较快照新旧。每次刷新都会递增，即使日志序号和毫秒时间戳都未变化。控制台用列表确认代号对应的会话，丢弃较旧的状态和上一会话迟到的状态快照。网页请求携带所显示会话的 `target_session_id`。Web 查找和在线接收者在执行前核对会话，不匹配时返回 HTTP 409。旧客户端可省略该字段。
- `subscribe` 除日志事件外还会推送 `state`、`offline`、`unit_state`、`urgent` 和 `blackboard` 控制事件。`text_delta` 含 `turn_id` 与从 1 开始的 `attempt`；收到指挥官的 `upstream_retry` 后丢弃本次显示的草稿，再从下一次尝试接收片段。
- `control` 支持 `pause`、`resume`、`abort_tool`。`shutdown` 只适用于后台兵团。已关闭的兵团需要 `kilncode resume <代号>`。关闭后仍可以 `send` 投递离线消息。交互终端支持 `/quit` 与 `/exit` 退出。
- `send_msg` 含 `from`、`content`、`priority` 和可选 `kind`。优先级为 `normal` 或 `urgent`。默认 `instruction` 会进入收件方的审核与任务循环，`note` 仅提供上下文，`reply` 用 `in_reply_to` 关联原始请求。发送方名称用于协作寻址，同一系统用户下的进程彼此信任。
- `sender_kind` 区分 `operator`（本机用户）与 `corps`（真实兵团，代号也可以是 `operator`）。`sender_session_id` 可限定回执归属，`target_session_id` 防止消息送达旧代号下的新会话。旧客户端省略发送方类别时保留对 `operator` 的旧解释。
- `queued` 表示收件箱追加已完成文件与目录同步。同步失败不会返回入队成功。若写入后同步失败，记录有可能仍在，重试应沿用消息编号。入队并不表示模型已经处理消息。
- `approval_requested` 的 `payload` 包含 `approval_id`、执行者、参数、目标和审核原因。取最新快照中的编号发 `{"op":"resolve_approval","approval_id":"…","decision":"reject","note":"请缩小范围"}`。裁决可为 `allow_once`、`allow_and_whitelist`、`reject`。第一份有效裁决生效，重复提交返回错误。

```python
import json, socket, subprocess

rows = json.loads(subprocess.check_output(["kilncode", "ls", "--all", "--json"]))
target = next(r for r in rows if r["corps_id"] == "ci" and r["online"])
with socket.socket(socket.AF_UNIX) as client:
    client.connect(target["socket"])
    client.sendall(b'{"op":"subscribe"}\n')
    for line in client.makefile():
        event = json.loads(line)
        print(event["type"], event.get("status", ""), flush=True)
```

## 无指挥官蜂群看板

无需在每个仓库启动 kilncode 指挥官时，可直接用 `kilncode board` 在 1 个或多个仓库开启无指挥官蜂群看板，由开发者本人或外部 Agent（如 Claude Code、Codex）担任总指挥官并调用 kilncode 已配置的执行模型并发干活：

```sh
# 在多个仓库提前开板（默认自动起名、遵循全局权限模式，未配置时默认 full、以 session_id 唯一标识）
kilncode board open --repo ~/src/api --repo ~/src/web --task "同步接口契约" --json

# 单线接管并派发零历史短平快成员（完成后默认自动停跑为 stopped）
kilncode board dispatch <session_id> --controller claude-main \
  --units-json '[{"name":"api","task":"更新响应字段","files":["src/api.ts"]}]' --json

# 公开只读查看全机看板（不抢锁、不写盘、自动脱敏）
kilncode board list --all --json
kilncode board read <session_id> --json

# 若主动启用 --mode auto 且触发拦截，可先查看脱敏详情再命令行裁决（无人响应按 --approval-timeout 自动拒绝）
kilncode board approve <session_id> <approval_id> --show
kilncode board approve <session_id> <approval_id> allow_once

# 一键停止并关闭所有活跃无指挥官蜂群（不影响运行中的普通兵团）
kilncode board stop --all --json

# 沿用既有 resume 逻辑按 session_id 续接（不重跑已完成波次）
kilncode resume <session_id>
kilncode board resume <session_id_1> <session_id_2> --json
```

- **确认执行模型**　开板选用的执行配置在续接和派工时都会核对。模型或服务变化时，先用 `kilncode models` 核对，再显式传 `--executor 配置名`，可同时传 `--executor-effort 档位`。临时清空提供商不会重置已有选择。
- **派工等待**　通过 `--units-file -` 读取标准输入时仍可停止看板。若此时看板被关闭、续接或接管，旧输入作废，需要重新派工。
- **中断恢复**　若调度进程意外退出，续接时按波次和成员核对日志，保留已提交的结果，缺失的结果标记为中断或未启动。查看成员报告和 `kilncode journal` 核对已写入的文件，外部命令自行改写的文件可能没有账本记录。
- **批量操作**　全停按保存的工作区定位，项目改名也能停止。批量续接先检查全部目标，包括重复名称与 ID。预检查失败不会开启任何一张板。执行期间个别写入失败时继续处理其余目标。批量命令部分失败返回 1，`--json` 中的 `failed` 给出原因，`retry` 列出尚待执行的有效 ID。修正错误后只重试这些目标，已成功的会话不用重跑。
- **接管和多波次**　`board takeover` 仅取得接管权。后续每次 `dispatch` 都需带同一 `--controller` 和 `--token`。如果下一波仍要继续接管，每次派工都要带 `--keep-open`。任意一次省略都会让本波结束后停跑，原令牌失效。也可在首次派工时直接加 `--keep-open` 获取令牌。结束接管用 `board complete`。接管和派工的 JSON 返回 `next_action` 指示下一步。
- **判断结果**　`board dispatch` 退出码为 0 表示全员成功，4 表示至少一人失败，1 表示请求或运行错误，130 表示中断。退出码 4 时仍可读取 `--json` 中的 `wave_result.ok` 和成员报告，先核对已写文件再重试。成员通过 `unit_send` 发给 `leader` 的消息在当前派工返回的 `wave_result.messages` 中查看，不进入公开看板。波次结果有容量限制，超出部分计入 `messages_omitted`，阻塞事项也应写入最终报告。
- **模型读取**　`board_read` 列表优先返回活跃看板，同一组内按最近更新排序。第一页从 `offset=1` 开始，后续使用返回的 `next_offset`，省略即到末尾。查询期间看板变化可能改变排序。指定 `target` 查看单板时不能传 `offset`。`limit` 控制每板最近报告数（默认 10，上限 20）。容量不足先省略路径，再保留最新完整报告。查看 `changes_omitted`、`reports_omitted` 和 `boards_omitted` 了解尚未展示的数量，计数以当前保留的数据为准。
- **只读与隔离**：任何外部命令、旁观者或普通指挥官（`/boards [--all]` 与 `board_read` 工具）均可安全只读公开看板；普通兵团的 `corps_send`、`/pause`、`/abort` 无法越界干预无指挥官看板或其他普通兵团内部波次。本机 0700 目录下的控制套接字（含 `board approve` 与 `board stop`）与普通兵团一致，默认信任同一系统用户下的本地进程；`lease_token` 用于单主控防重派协调，不用于隔离同用户进程。
- **账本与回滚**：同仓库下与普通兵团共享文件版本锁和 `file_journal.jsonl`，支持 `kilncode journal <session_id|成员>` 与 `kilncode rollback <session_id|成员>`。

## 图形控制台与全局只读总览

在终端输入 `/boards`，或从命令行运行 `kilncode board read 代号`，可以看到波次、成员、状态、任务和当前工具。执行中统计已经启动且尚未结束的成员，排队单列，结束后进入结果区。完成与失败数按当前保留的报告累计。再次输入命令可刷新快照。

网页搜索支持成员名、模型、工具和路径。列表先展示未结束的分配，再用剩余位置显示近期历史，全部活跃成员都会保留。重名的成员按波次识别。页面只同时发出一个快照请求，更新较早的结果不会覆盖较新的推送。同步失败或一段时间没有新快照时会标明延迟并保留上次数据。异常记录会单独跳过，顶部显示跳过数量，修复后自动恢复。

运行 `kilncode overview [--port 端口]` 可随时启动**内置全局只读态势总览页**（无需预先配置模型即可运行）。页面仅监听 `127.0.0.1`、仅允许 `GET`/`HEAD` 请求（任意非 `GET`/`HEAD` 请求即使携带有效 `X-Kiln-Token` 亦返回 HTTP `405`），后端使用只读无写盘发现（`reap=false`），无任何写控制或命令行执行入口，用于一屏查看本机运行中的军团/兵团与纯蜂群数量、模式分布（默认/兵团、多战团、纯蜂群与同仓共存）、指挥官动态及公开蜂群看板。总览页采用按键值（keyed）DOM 差异复用，未变化卡片在 SSE/轮询刷新时不重建节点以保留拖选与焦点，并在卡片头部提供纯本地剪贴板复制按钮（复制 ID 或审批命令行）。总览页与交互控制台均支持系统浅色/深色主题自适应（`prefers-color-scheme`），控制台在刷新状态时保留已展开的「文件变更」diff 折叠项。

需要交互式控制单个或多个普通兵团时，运行 `kilncode ui`，或指定 `--port 8321`。服务只监听 IPv4 环回地址，随机生成访问凭据。网址片段不会发给 HTTP 服务，页面读取后将其移入当前标签页的会话存储并清除网址片段。请使用启动时的完整链接。

控制台通过 `GET /api/corps` 扫描本机兵团，通过 `GET /api/events` 聚合 UDS 实时事件，通过 `POST /api/corps/<代号>` 发送上述操作。服务校验唯一 `Host`、`Origin`、`Sec-Fetch-Site`（仅接受缺省、`same-origin` 或 `none`），所有 API 请求使用常量时间比对 `X-Kiln-Token`。`/api/events` 同时最多允许 16 条并发 SSE 流（超出返回 HTTP `429`），多标签页通过 Web Locks 与 `BroadcastChannel` 共享单条连接以免耗尽浏览器连接或服务端线程。网页还支持 `journal`（按兵团真实工作区路径解析，兼容 `-C` 与相对 `KILNCODE_HOME`，待确认冲突时仍只读返回已提交记录）、`board`、`resume`，以及对历史兵团的 `tail_turns`（`limit` 限 `1..50`）。`resume` 启动与当前控制台同一个二进制的 `--headless` 进程，并将标准错误重定向至 `run/<代号>.stderr.log`（随 `kilncode clean 代号` 一并清理）以便排查启动失败；启动超时会终止并回收子进程组。通过 `-C` 从其他目录启动时，后台进程继承解析后的绝对状态目录。关闭网页或控制台服务后后台兵团仍在本机运行。用网页「关闭兵团」或 `kilncode rpc ci '{"op":"control","action":"shutdown"}'` 释放它。单次 CLI 调用通过 `kilncode run "任务"`、`kilncode -- "任务"` 或管道输入触发。可用 `--max-steps N` 步数上限（退出码 `0` 正常、`1` 错误、`3` 五次尝试后停机、`130` 中断）。
