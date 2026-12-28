# 同机兵团与控制接口

## 查看和通信

每个 `kilncode` 进程负责一个长期存在的指挥官。启动不需要中心守护程序。自动分配的代号在同一个状态目录中唯一，`--name` 可以指定代号，后续用 `resume` 重新打开。免模型的控制请求和唤起对方推理的协作指令分开处理。

| 操作 | TUI | CLI |
| --- | --- | --- |
| 为指挥官当前配置设置临时密钥 | `/login` 后在隐藏输入框输入 | 按配置设置密钥环境变量 |
| 选择提供商、模型与强度 | `/provider`、`/model`、`/effort` | `kilncode --provider flash -m flash --effort high` |
| 查询可用配置 | `/models` | `kilncode models` |
| 查看本项目 | `/corps` | `kilncode ls` |
| 查看所有项目 | `/corps --all` | `kilncode status --all --json` |
| 检查指定兵团 | `/status ci` | `kilncode status ci` |
| 发送协作指令 | `@ci 请汇报测试结果` | `kilncode send ci "请汇报测试结果"` |
| 紧急提醒 | `/urgent ci 暂停发布` | `kilncode send ci --urgent "暂停发布"` |
| 留言或复查 | `/msg ci 更新了部署契约`、`/inbox` | `kilncode show ci` |
| 声明、取消防区 | `/claim src/* include/*`、`/claim -` | `kilncode status ci` 可查看 |
| 共享简报 | `/post 制品格式已确定`、`/board` | 使用 `blackboard_post` 工具 |
| 调度控制 | `/pause [代号]`、`/resume [代号]`、`/abort 代号` | 通过 `rpc` 发送 `control` |
| 账本与回滚 | `/journal [代号]`（无参默认当前兵团）、`/rollback [轮次]` | `kilncode journal [代号]`（无参查全项目）、`kilncode rollback 代号 [轮次]` |
| 插件与清理 | `/forge 哈希 插件名`、`/clean [代号]` | `kilncode forge 哈希 插件名`、`kilncode clean [代号]` |

`/status`、`/corps` 和控制台浏览操作不会唤醒模型。模型可以调用 `corps_list(all=true)` 发现其他项目，`corps_inspect` 获取摘要，`corps_send` 发送协作指令。`wait_seconds` 最多等待 60 秒，按消息编号匹配回执。对方未及时回复时保留异步回信。回复和留言不会自动再唤起推理，避免对答循环。回信按原消息编号写入收件箱，即使发件人的控制连接暂时不可用也能投递。写入失败时保留待发内容，在续接时重试。停机后如用新任务替代旧任务，原发送方只会收到中断通知。暂停会中止当前任务并回收执行者，继续只恢复接收新任务。紧急消息立即提醒，需要停止工具时明确使用中止操作。

空输入框按 Ctrl+C 或 Ctrl+D 退出。编辑中 Ctrl+C 清空草稿，快捷键帮助中先收起面板。模型请求期间用 Esc 或 Ctrl+C 中止，可以预写下一条草稿，回到输入区后再按 Enter 发送。工具执行时用 Ctrl+C 请求中止，已提交的文件写入会留下记录。单独输入 `exit`、`exit()`、`quit` 或 `quit()` 也会本地退出。作为一次性 CLI 参数时这些词仍是正常任务。

Ctrl+R 搜索当前进程中的输入历史，Enter 恢复选中项继续编辑，Esc 返回原草稿。Ctrl+W、Ctrl+U、Ctrl+K 分别剪切上一个词、到行首、到行尾的内容，Ctrl+Y 粘回最近剪切的内容。

输入 `/` 可以浏览命令，逐字输入筛选，Tab 补全，Esc 收起。对清理、退出、回滚或尚需填参数的命令，按前缀确认只会补全。空行按 `?` 或编辑中按 Ctrl+G 可以打开快捷键。支持 Alt+Enter 换行，能发送对应键序列的终端也可用 Shift+Enter。长文本仅在终端发送括号粘贴标记时折叠。底栏估算上下文余量，窗口太窄时逐项省略。

`journal` 默认只读，遇到正在写入的账本会告知忙碌。确认状态目录可写后，用 `kilncode journal --repair` 补记。网页发消息和切换草稿时使用会话 ID，可防止兵团清理后重用代号时把旧草稿发送给新会话。

## 本机接口

`kilncode ls --all --json` 返回每个兵团的 `socket` 绝对路径。使用 Unix Domain Socket，每行一个 UTF-8 JSON 帧。普通请求返回带 `ok` 的对象。`subscribe` 先返回 `subscribed`，之后持续推送事件。收到 `state` 时可用 `snapshot` 字段更新快照。掉线后重新订阅并拉取一次快照。

```sh
kilncode rpc ci '{"op":"snapshot"}'
kilncode rpc ci '{"op":"tail_turns","limit":3}'
kilncode rpc ci '{"op":"changes"}'
kilncode rpc ci '{"op":"switch_model","role":"executor","profile":"flash","reasoning_level":"low"}'
kilncode rpc ci '{"op":"set_reasoning","role":"commander","reasoning_level":"high"}'
kilncode rpc ci '{"op":"control","action":"pause"}'
kilncode rpc ci '{"op":"control","action":"resume"}'
```

- `snapshot` 含 `routing`、`candidates`、`context`、`territory`、`active_units`、`last_units`、`changes` 和 `pending_approvals`。非法档位的 UDS 错误对象包含 `available_levels`，客户端 `rpc()` 抛出的 `RpcRejected` 亦完整保留该字段（直接 UDS 客户端可据此展示合法档位列表）。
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

## 图形控制台

运行 `kilncode ui`，或指定 `--port 8321`。服务只监听 IPv4 环回地址，随机生成访问凭据。网址片段不会发给 HTTP 服务，页面读取后将其移入当前标签页的会话存储并清除网址片段。请使用启动时的完整链接。

控制台通过 `GET /api/corps` 扫描本机兵团，通过 `GET /api/events` 聚合 UDS 实时事件，通过 `POST /api/corps/<代号>` 发送上述操作。服务校验唯一 `Host`、`Origin`、`Sec-Fetch-Site`（仅接受缺省、`same-origin` 或 `none`），所有 API 请求使用常量时间比对 `X-Kiln-Token`。`/api/events` 同时最多允许 16 条并发 SSE 流（超出返回 HTTP `429`），多标签页通过 Web Locks 与 `BroadcastChannel` 共享单条连接以免耗尽浏览器连接或服务端线程。网页还支持 `journal`（按兵团真实工作区路径解析，兼容 `-C` 与相对 `KILNCODE_HOME`，待确认冲突时仍只读返回已提交记录）、`board`、`resume`，以及对历史兵团的 `tail_turns`（`limit` 限 `1..50`）。`resume` 启动与当前控制台同一个二进制的 `--headless` 进程，并将标准错误重定向至 `run/<代号>.stderr.log`（随 `kilncode clean` 一并清理）以便排查启动失败；启动超时会终止并回收子进程组。通过 `-C` 从其他目录启动时，后台进程继承解析后的绝对状态目录。关闭网页或控制台服务后后台兵团仍在本机运行。用网页「关闭兵团」或 `kilncode rpc ci '{"op":"control","action":"shutdown"}'` 释放它。单次 CLI 调用也支持显式 `run` 子命令与 `--max-steps N` 步数上限（退出码 `0` 正常、`1` 错误、`3` 五次尝试后停机、`130` 中断）。
