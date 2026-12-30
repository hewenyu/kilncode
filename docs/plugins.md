# 把反复出现的脚本做成工具

## 从自己的历史开始

在项目根目录依次运行 `kilncode stats`、`kilncode scripts` 和 `kilncode candidates`。前者按模型配置与档位统计用量，后两者能查到原始脚本、任务、执行者、请求步骤和成功次数。

```sh
kilncode scripts ctest
kilncode candidates --json
kilncode context dev/wave-01/unit-1 --step 2
```

同一项目的主会话和执行者归档都参与统计。候选表按完整 Shell 命令的 SHA-256 前 16 个十六进制字符分组，至少出现两次才展示。同一命令中的路径、参数或者空格不同会分开统计。生成前先检查是否含敏感值、临时目录和对当前项目的假设。

```sh
kilncode forge 这里填候选哈希 project_check
```

上述命令创建 `~/.kilncode/plugins/project_check/`，不会运行脚本或覆盖同名目录。至少要有一次成功记录，已脱敏的命令不能生成。生成的是固定命令，参数化、错误处理和结果摘要可以随后再写。启动兵团时会自动读取可用插件。已运行的兵团输入 `/reload` 即可刷新。若清单校验失败，原注册表仍可用。

## 安装示例

一个插件占一个目录。全局目录为 `~/.kilncode/plugins/`，仓库目录为 `.kilncode/plugins/`。工具与钩子清单中 `name` 相同时，以项目目录为准；不可信工作区的 `preset` 不能静默覆盖同名全局预设（使用本地预设派工时向审批附带本地来源、清单与指纹）。禁止覆盖内置工具及内部保留名 `corps_msg_in`。只装了解并信任的程序，特别要检查仓库内的自动钩子。

```sh
mkdir -p .kilncode/plugins
cp -R examples/plugins/ctest_summary .kilncode/plugins/
cp -R examples/plugins/reader .kilncode/plugins/
kilncode plugins
```

[CTest 工具](../examples/plugins/ctest_summary/plugin.json)演示了可选的正则过滤、资源租约和输出截断。[入口脚本](../examples/plugins/ctest_summary/run.py)保留 JSON 诊断摘要。失败或无测试时脚本以非零状态退出，执行者会把未解决的检查计入风险。可在构建完成后单独验证。

```sh
printf '%s\n' '{"regex":"^kernel$"}' | examples/plugins/ctest_summary/run.py
```

[reader 模板](../examples/plugins/reader/plugin.json)只开放读文件与波次内通信。每波执行者都使用用户选定的执行模型和推理强度。要切换它们，先在 `/model` 选择执行角色并确认，下一波生效。

## 进程约定

工具的 `exec` 必须指向插件目录内的可执行文件（拒绝指向目录外的符号链接）。进程工作目录为项目根目录。若入口要读同目录资源，用脚本自身的路径定位。程序应只把协议数据放在标准输出。程序崩溃、超时、非零退出码或非法 JSON 都会成为失败结果。

| 类型 | 输入 | 返回 |
| --- | --- | --- |
| `tool`，`oneshot` | 标准输入读一个参数对象 | 标准输出写一个 JSON 值后退出 |
| `tool`，`daemon` | 每行一个 JSON-RPC 2.0 请求，方法默认为 `manifest.method`（未指定时为插件名） | 每行返回一个匹配 `id` 的 `result` 或 `error`，及时刷新 |
| `hook`，`oneshot` | 标准输入读一个含 `actor`、`hook_point` 和该事件数据的对象 | `{"action":"continue"}`、`{"action":"inject","message":"…"}` 或 `{"action":"block","message":"…"}` |
| `hook`，`daemon` | 每行一个 JSON-RPC 2.0 请求，`params` 为含 `actor`、`hook_point` 与该事件数据的对象，方法默认为 `manifest.method`（未指定时为插件名） | 每行返回 `result` 为上述 `action` 对象的 JSON-RPC 2.0 响应，及时刷新 |
| `preset` | 无进程。清单定义 `system_prompt` 和可选的 `allowed_tools` | 只作用于本次派工，不能选择模型或强度 |

- 标准输出用来传递 JSON，解析上限为 1 MiB；进入模型上下文的 JSON 超过 24 KiB 时压缩为带 `truncated: true`、`bytes` 与 最多 16384 字节（转义后超限时缩短） `preview` 的摘要对象。诊断信息写到标准错误，超过 16 KiB 时工具事件带 `stderr_truncated=true`，不会截断有效的协议响应。
- `harness.timeout_sec` 控制单次运行时间。常驻插件（`tool` 或 `hook`）首次调用时启动，`harness.idle_sec` 默认为 60 秒。插件指纹对整个插件目录内的所有常规文件按相对路径排序做确定性组合哈希（拒绝目录内符号链接）并包含 `plugin.json`：任意辅助脚本或清单改动都会使已保存白名单与审批钉扎失效、触发 TOCTOU 拒绝，并令 `daemon` 插件在下次调用前自动重启。超时、协议错误、重载和所属兵团退出都会清理相应进程。
- `harness.lease` 可为 `git-write`、`pkg-install`、`build-test`。修改文件的插件要声明 `mutates_files: true`。工作区本地工具与钩子始终扫描改动（不采信其自声明的 `mutates_files: false`）；全局工具默认扫描改动，全局钩子默认不扫描。全局安装的工具可声明 `default_whitelisted: true`。项目覆盖不会自动继承全局放行。
- `hook_point` 可为 `pre_turn`、`pre_tool`、`post_file_edit` 或 `on_corps_msg`。前置钩子可以阻止后续操作；`post_file_edit` 仅在工具实际执行并产生改动后触发，`pre_tool` 钩子应只做检查而非在审批前修改文件。后置钩子作用于已经完成的改动，失败不会抹掉已写入的文件。工具结果保留 `changed=true`、原操作状态 `operation_status`、路径列表 `changes` 和后置错误 `hook_error`。先检查后处理，避免重复编辑。
- 可写的 `on_corps_msg` 钩子按每条消息单独记账。可用 `corps_msg_in.operation_id` 对照账本中的 `turn_id`，再按该编号回滚。由指令触发的新任务有自己的轮次。
- 传入 `files`（受限或只读执行者）后移除 Shell、**全部工作区本地工具插件**和可能改文件的全局插件，跳过声明 `mutates_files: true` 的全局钩子，并**跳过全部工作区本地钩子**（不采信工作区工具或钩子自声明的 `mutates_files: false`）；`auto` 模式下的钩子审批请求附带脱敏后的事件输入数据。全局只读插件还需要由模板明确允许。`allowed_tools` 不能给执行者增加递归派工或跨兵团发令权限。
