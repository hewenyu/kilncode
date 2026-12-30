# 模型、思考档位、认证与权限

## 第一次使用

运行 `kilncode`，在空输入框按 Enter，或输入 `/provider`。首次启动没有预设网站和模型。`kilncode models` 返回空路由和两个空候选池。旧版配置文件留在原处，不会自动导入。

1. 选择服务预设：`OpenAI`（`https://api.openai.com/v1`，Responses）、`Anthropic`（`https://api.anthropic.com`，Messages）或对应的自定义服务预设。内置预设直接跳过 Base URL，自定义预设使用 HTTPS 或本机 HTTP（地址可含网关前缀与末尾 `/v1`，勿带 `/responses`、账号、查询参数或密钥）。协议在输入密钥前即已确定。
2. 在隐藏输入框粘贴密钥。本机免认证服务可以直接回车。向导按所选协议向该地址的 `/v1/models` 发送一次 GET（Responses 使用 Bearer，Messages 使用 `x-api-key` 与 `anthropic-version`，已有 `/v1` 不重复添加，不发送工作区内容）。返回 401/403 可重填密钥或手填模型 ID，服务未提供目录时也可手填。
3. 选主力模型（Responses 还会选推理强度，Messages 直接跳过）。执行模型默认跟随主力，上下文窗口与压缩比例自动套用服务上报值、`models.dev` 公开目录或 `200K / 80%` 建议值。
4. 在「确认提供商」核对地址、协议、主力/执行模型与自动识别的窗口阈值，直接选「保存并使用」或「仅本次密钥」即可完成（4–5 屏直达）；需要定制时可在确认页按需进入「单独配置执行模型」、「调整上下文窗口」、「切换协议」或「修改地址」（修改地址未改动 URL 时无损保留已选模型与协议）。退出向导不会发出推理请求。

「保存并使用」会在本机用户文件中明文保存 API 密钥，新写入的文件权限为 `0600`，同一系统账号运行的程序仍可读取它。不要将文件提交到仓库。选择「仅本次密钥」时，仅服务与模型设置落盘，下次使用 `/provider` 更新密钥。需要环境变量管理时，设置 `api_key_env` 代替 `api_key`。不需要登录。

## 服务新增了模型

打开 `/provider` 选择已有服务。在模型列表里输入「刷新」或「手动」定位对应操作。也可以用方向键移到列表末尾。长列表底部标出当前位置和总项数。筛选无匹配时按 Ctrl+U 清空筛选，回到初始项。长模型 ID 在屏幕上保留开头和末段，发送请求时使用完整 ID。

- 「刷新模型列表」只向选中的服务查询一次。从新发现的模型中选一个后自动套用智能上下文窗口默认值，在确认页可直接选「仅添加到列表」或「添加并立即切换」，也可按需进入「调整上下文窗口」。未选中的项不会写入配置，服务本次没有返回的旧模型仍然保留。
- 「手动添加模型」适合不支持模型目录的服务。输入一个完整 ID 后同样自动套用智能窗口默认值并确认添加（支持「仅添加到列表」、「添加并立即切换」或按需调整窗口），无需重填地址和密钥。
- 选择「仅添加到列表」时光标移到新增项且主力、执行模型与启动默认值保持不变；选择「添加并立即切换」时将当前会话主力切换到新模型。项目已限制候选时，新模型只加入用户配置。用「仅本次会话」更新过的密钥在同一服务的新模型上仍然可用。

## 可编辑的 YAML

用户文件为 `~/.kilncode/config.yaml`。设置 `KILNCODE_HOME` 可改变状态目录。示例中的地址、模型 ID 和密钥须自行替换。

```yaml
providers:
  team:
    base_url: "https://api.example.com/v1"
    protocol: responses
    api_key: "replace-with-your-key"
profiles:
  lead:
    provider: team
    model: "example/main"
    context_limit: 256000
    compact_ratio: 0.8
  worker:
    provider: team
    model: "example/small"
    context_limit: 128000
    compact_ratio: 0.7
roles:
  commander:
    default: lead
    default_reasoning: high
  executor:
    default: worker
    default_reasoning: low
```

同一服务下的模型共用地址和认证。向导保留完整的上游 ID。若 ID 含斜杠或小数点等字符，会生成易读的本地配置名，例如 `lab/coder.v2` 对应 `lab-coder-v2`。重名时添加数字后缀，使用 `kilncode models` 查看。省略 `candidates` 时，候选池由模型配置生成。限制候选池时可在角色下写 `candidates: [lead, worker]`。审核单独发起一次无工具请求。省略 `roles.auditor` 时，审核默认跟随当前主力模型。需要固定审核模型时，在 `roles` 下添加 `auditor: {profile: lead}`。此时切换主力会保留指定的审核配置。项目修改主力路由或模型定义时，隐式审核仍使用受保护的全局配置。仅收窄候选池不改变审核。可用 `kilncode models` 查看三个角色的实际路由。

### 上下文窗口

配置时先看服务返回的 `context_length`、`context_window` 或 `max_context_length`。若服务未提供有效上限，终端会用完整的模型 ID 在随程序分发的 [models.dev](https://models.dev/) 快照中查找 `limit.context`。大小写或后缀不同都不会套用其他型号的数据。公开记录有分歧时，只有超过半数有效记录一致才给出带提醒的建议值。不同部署的真实上限可能更低。查不到时，请按实际部署选一个预设或自定义数值。自动压缩默认 80%。选好后先核对，再保存。程序不会把私有模型名或密钥发给公开目录。

`/window` 列出角色和其余可选模型的窗口与压缩比例。输入模型名可以筛选和调整闲置模型，不会切换角色。有且仅有一个可选模型时直接进入设置。也可用 `/window commander` 或 `/window executor` 直达对应角色。菜单中的 128K、256K、512K、1M 分别对应 128000、256000、512000、1000000 个 token。可自定义 64 至 16000000 的整数窗口。比例可选 70%、80%、90% 或输入大于 0 且不超过 100 的百分比。在文件中使用 0 到 1 之间的小数，例如 `0.8`。选定后可核对折算值，例如 256K 的 80% 约为 204.8K。压缩在回合边界或准备请求时检查，工具、系统指令及预留输出也会占用空间。

底栏的缓存命中率来自最近一次成功请求中上游报告的 token 数。Responses 使用缓存读取量除以总输入，Messages 的分母包含普通输入、缓存写入与缓存读取。缺少统计时显示 `--`。上下文余量与缓存率是不同指标。

YAML 使用一个映射文档，支持嵌套、列表和注释。模型名、密钥或标识符可能被解释为数字或布尔值时请加引号。重复键、别名、合并键和多文档会被拒绝。交互保存会重新排版，不保留手写注释。用户文件支持读取符号链接，向导不会覆盖符号链接。写入使用独占锁和原子替换，配置文件最大 8 MiB。

[内置策略](../config/defaults.json)、用户文件、项目的 `.kilncode/config.yaml` 依次生效。项目文件不能设置 `providers` 或写入明文凭据。未经信任的项目只能在全局候选范围内收窄模型选择，不能重定向服务或替换审核配置。通过用户文件中的 `trusted_workspaces` 指定可信目录的绝对路径。保存在全局的本机密钥仍与服务地址绑定。

## 终端选择与临时覆盖

输入 `/model` 直达**主力模型**选择列表（列表内含 `⇄ 切换执行模型` 快捷项，也可直接输入 `/model executor` 切执行角色）。模型列表只展示本地已配置且该角色可选的模型。输入 `flash deepseek` 可查同时包含两个词的项，顺序不限。用 ↑↓ 或滚轮移动高亮，按 Enter 选模型，再选推理强度，最后选「仅本次会话」或「设为默认」。固定档或未声明档位的模型跳过强度选择。「当前」标记正在使用的值，「启动默认」是下次新会话使用的值，「模型预设」来自模型的档位定义。从强度页按 Esc 返回时保留模型筛选词和刚选的项，Ctrl+C 取消。已有会话恢复其记录的路由，新的启动参数可覆盖这次选择。切换只影响下一次推理。

| 启动参数 | 会话命令 | 作用 |
| --- | --- | --- |
| `--provider team` | `/provider team` | 限定提供商，优先沿用当前模型 |
| `-m example/main` 或 `--model example/main` | `/model example/main` | 优先匹配完整上游 ID，无匹配时才查本地配置名。重名时用 `--provider` 限定服务或用 `--profile` 指定配置 |
| `-p lead`、`--profile lead` 或 `--commander lead` | `/use commander lead` | 精确选择主力配置 |
| `--effort high` 或 `--commander-effort high` | `/effort high` | 设置主力推理强度 |
| `--executor worker --executor-effort low` | `/use executor worker low` | 指定执行配置和强度 |

也可使用 `-c model=lead -c model_provider=team -c model_reasoning_effort=high` 覆盖本次启动。发生认证拒绝时用 `/provider` 更新密钥，再按 Ctrl+R 找回任务。

## 新增自定义 API 提供商

在 `/provider` 中选择新增，或使用以下命令直接指定服务和模型。请先在运行环境中设置 `TEAM_API_KEY`。命令行只传变量名，避免将密钥写进 shell 历史。

```sh
kilncode provider add team --base-url https://api.example.com/v1 \
  --model team-model --api-key-env TEAM_API_KEY
kilncode models
kilncode --provider team
```

命令行支持 `--protocol responses` 或 `--protocol messages`。首次添加会初始化主力和执行角色，审核默认跟随主力。后续添加保留全局默认模型。交互向导在当前会话切换，项目已明确限制候选池时保留项目选择。

## 可扩展认证与接入方式（Provider Auth & Connectors）

以下片段展示高级模型配置，可以按需加入用户 YAML 的 `profiles` 并在 `roles` 中引用。这里用 JSON 流式语法表示嵌套映射。自定义认证请求头等敏感值用环境变量提供。

### 1. 手动填写 URL + API Key / 自定义请求头 / 查询参数（`kind: "api_key"`）

```json
{
  "profiles": {
    "custom-openai": {
      "protocol": "openai_responses",
      "model": "team-model",
      "base_url": "https://api.example.com",
      "api_key_env": "ANTHROPIC_AUTH_TOKEN",
      "max_output_tokens": 16384,
      "auth": {
        "kind": "api_key",
        "scheme": "bearer",
        "api_key_envs": ["ANTHROPIC_AUTH_TOKEN"],
        "headers": {"X-Client": "kilncode"},
        "header_envs": {"X-Org-Key": "MY_ORG_SECRET"}
      }
    },
    "custom-header-or-query": {
      "protocol": "anthropic_messages",
      "model": "my-model",
      "base_url": "https://gateway.example.com",
      "endpoint_path": "/custom/messages",
      "auth": {
        "kind": "api_key",
        "scheme": "header",
        "api_key_envs": ["MY_GATEWAY_KEY"],
        "header": "X-Api-Key",
        "prefix": ""
      }
    }
  }
}
```

- `scheme` 支持：`auto`（默认：Responses 或 `*_AUTH_TOKEN` / `*_BEARER_TOKEN` 环境变量用 `Authorization: Bearer`，其他 `anthropic_messages` API Key 用 `x-api-key`）、`bearer`、`x-api-key`、`header`（配合 `header` 与可选 `prefix`）、`query`（配合 `query_param`，默认 `api_key`）、`none`。
- `auth.headers` 添加固定请求头（禁止大小写重复）；`auth.header_envs` 从环境变量读取敏感请求头（自动加入进程 `unsetenv` 与含 URL 编码形式的脱敏集合）。禁止覆盖 `Content-Type`、`Host`、`Content-Length`、`Transfer-Encoding`，且拒绝控制字符（含 `\0`）。
- 匿名本机服务可设 `"auth": {"kind": "none"}` 或省略 `api_key_env`。

### 2. Fly.io Sprite Connectors 免密网关（`kind: "sprite_connector"`）

面向 [Fly.io Sprite Connectors](https://docs.fly.io/sprites/concepts/connectors) 等免落盘凭证代理：运行时无需把真实上游 API Key 放进环境，请求直接发往网关，由平台注入上游凭证。

```json
{
  "profiles": {
    "sprite-openrouter": {
      "protocol": "openai_responses",
      "model": "openai/gpt-5",
      "auth": {
        "kind": "sprite_connector",
        "provider": "openrouter",
        "connection_id": "conn_example",
        "gateway_url": "http://sprite.internal/v1/gateway",
        "append_v1": true
      }
    },
    "sprite-auto-discover": {
      "protocol": "anthropic_messages",
      "model": "claude-sonnet-4-5",
      "base_url": "auto",
      "auth": {
        "kind": "sprite_connector",
        "provider": "anthropic",
        "discover": true,
        "gateway_url": "https://api.sprites.dev/v1/gateway",
        "token_env": "SPRITES_TOKEN",
        "api_version": "2026-12-01"
      }
    }
  }
}
```

- **Sprites 2 内网网关**：默认 `http://sprite.internal/v1/gateway/<provider>/<connection_id>`（也可通过 `SPRITES_GATEWAY_URL` 覆盖，配置未显式指定 `gateway_url` 时优先生效）。仅在 `kind: "sprite_connector"` 下允许 `http://sprite.internal` 与 `http://*.internal`。
- **Sprites 1 / 自动发现**：设置 `"discover": true` 或 `"base_url": "auto"` 时，自动请求 `<gateway_url>/list`（或显式 `discovery_url`，支持查询参数）匹配 `connection_id`/`provider` 的 `gateway_base_url` 或 `base_url`（不接受模糊 `"url"` 字段）。发现结果必须与 `gateway_url` 同源（`scheme + host + port`），否则拒绝附带凭证并报错。
- 发现地址和发送模型请求共用五次尝试（支持 `Retry-After` 与抖动退避）。发现阶段的网络故障、HTTP 408/429 和 5xx（不含 501/505）会触发退避重试。发现成功后，本次推理重试时复用同一地址。其他 4xx、配置错误、响应超限和用户中断直接结束。
- 未配置 `token_env` 时不发送 `Authorization` / `x-api-key`，避免凭证泄漏。

## 只给出上游实际接受的选项

模型列表通常只包含 ID。向导为 Responses 提供 `auto`、`low`、`medium`、`high` 四档。默认 `auto` 不附加推理参数，适用于能力未知的服务。Messages 默认不附加推理参数。可在任一配置下显式设置 `reasoning` 表来限制选项或映射上游参数。

```yaml
profiles:
  lead:
    provider: team
    model: "example/main"
    reasoning:
      default: high
      levels:
        - id: high
          wire: {reasoning: {effort: high}}
        - id: max
          wire: {reasoning: {effort: xhigh}}
```

- `id` 是 CLI、TUI 和控制面使用的值，可以是上游自定义档位。`label` 只用于显示。`wire` 是合并到请求体里的 JSON 片段。比如上游只接收 `xhigh` 时，本地的 `max` 可以映射为 `{"reasoning":{"effort":"xhigh"}}`。
- 单档可省略 `default`，多档必须指定合法默认值。没有能力表时沿用上游默认行为。历史推理块只在同一协议、同一 Profile、同一模型内回填。合并后的 `reasoning.effort: "none"` 或 `thinking.type: "disabled"` 会关闭对应协议的推理块回填。
- 指挥官、执行者和独立审核都使用所选 Profile 的输出上限。开启推理时默认 `16384`，其余情况默认 `8192`。Profile 的 `max_output_tokens` 可改写这个默认值，再依次合并 `extra` 和选定档位的 `wire`。两者若指定协议原生字段，Responses 取 `max_output_tokens`，Messages 取 `max_tokens`。不要用这些配置替换会话、模型和工具定义。
- Responses 始终发送 `store: false`。如需指定 `include`，请使用字符串数组。程序按原顺序去重，并在开启推理时补齐 `reasoning.encrypted_content`。
- Messages 的 `thinking` 为 `enabled` 或 `adaptive` 时会剥离 `temperature`、`top_p`、`top_k`。`enabled` 且设置了 `budget_tokens` 时，最终 `max_tokens` 至少为思考预算加 `4096`（可通过 `extra.min_output_tokens` 调整这部分预留）。若当前用户轮次内已存在缺少 `thinking` / `redacted_thinking` 块的助手 `tool_use` 记录（例如中途跨协议或切换思考开关继续同一轮），本轮请求会自动降级关闭本次请求的 `thinking` 与 `output_config`，避免上游因格式不匹配报错；同轮次内伴随 `tool_result` 注入的 `context_note` 文本不会误判为新用户轮次。
- 角色候选池限定用户可选的模型。运行中手动选择优先于启动参数，启动参数优先于配置默认值。主力的调整从下次推理生效。每波派工使用用户当前选定的执行模型和档位，工具参数和模板均不能改写。调整执行角色只影响下一波。
- `/effort commander` 列出档位，`/effort commander low` 只改档位。`/use commander lead max` 同时改两项。切模型不填档位时保留相同 ID，否则使用目标模型默认值。配置不合法会在本机报错。
- 续接时会核对原角色的模型与服务。若同一个配置名指向了其他目标，请核对后用 `--commander` 或 `--executor` 明确选择。只调整推理强度不会确认更换服务。通过 `/window` 设为「仅本次会话」的值随该会话恢复，其他窗口使用最新配置。

## 兵团权限

`--mode full` 自动运行工具。`--mode auto` 先查白名单，未命中时发起独立审核。审核通过就继续，拒绝、无效返回或审核不可用会请求用户裁决。权限优先级为：命令行显式传入的 `--mode` > 全局 `permission_mode: "auto"`（锁定为 `auto` 并强制沿用全局白名单，忽略项目 `.kilncode/config.yaml` 对 `permission_mode` 与 `whitelist` 的覆盖，即使该项目位于 `trusted_workspaces` 中；未显式传入 `--mode` 的 `kilncode resume` 也不会将其降级为历史保存的 `full`）> 项目配置。审核会向配置的端点提交操作参数和任务描述。启用前先确认上游可以处理这些数据。

`kilncode stats --json` 按 Profile 和档位汇总用量。`responses` 包含普通模型响应和提供用量的独立审核响应，其中审核次数另列为 `audit_responses`。白名单放行和未返回用量的审核不会增加计数。

```json
{
  "corps_defaults": {
    "permission_mode": "auto",
    "whitelist": {
      "allowed_tools": ["read_file", "corps_list", "corps_inspect"],
      "allowed_paths": ["src", "docs/*"],
      "shell_prefixes": ["git status"]
    }
  },
  "swarm": {
    "max_depth": 2,
    "max_concurrent_units": 4,
    "default_max_turns": 25,
    "default_timeout_sec": 300
  }
}
```

路径规则只约束带 `path` 参数的工具（`allowed_paths` 中单星号 `*` 仅匹配单层路径段，`**` 跨层匹配）。`shell_prefixes` 仅是面向简单只读命令（如 `git status`、`git log`）的轻量词法过滤与直接执行（按空白拆分参数后直接 `execvp`，不经过 `/bin/sh`，也不构成操作系统沙箱）：拒绝 Shell 元字符、管道、重定向、大括号展开（`{}`、`,`）、换行与引号，拦截已知高危选项及其 `--` 前缀缩写（如 `-c`、`--exec`、`--upload-pack`/`--receive-pack`、`-o*`/`--output`、`find` 的 `-exec*`/`-ok*`/`-delete`/`-fprint*`、`git` 的 `-C`/`--git-dir`/`--work-tree`/`--no-index`、`rg` 的隐藏/忽略/符号链接/通配符/压缩搜索标志等），并校验类路径参数留在工作区内且不指向私有凭据文件（如 `.env*`、`..`、绝对路径或 `~`）。它不会解析脚本正文或子命令语义，请勿把解释器（如 `python3`/`node`/`sh`）、构建或任务运行器（如 `make`/`npm`/`cargo`）或宽泛的多子命令前缀加入 `shell_prefixes`。默认前缀表为空。`auto` 模式下超过 16 KiB 的 `shell` 命令默认拒绝；可执行工具或钩子参数被截断时不会由审核自动放行，也不允许加入持久白名单。TUI 用 `1` 放行本次、`2` 放行并保存规则、`3 原因` 拒绝（空行回车默认拒绝）。保存范围为本兵团和该操作的精确参数，插件还绑定整个插件目录的文件与清单指纹。规则在 `run/<代号>.whitelist.json`（含 `fsync` 落盘），停用兵团后可删除该文件撤销持久放行。

`auto` 不是操作系统沙箱。项目配置、钩子、可执行插件和 Shell 均能用当前用户权限工作。只在可信目录启动，避免将密钥或私密数据放在命令、插件输出和战情板中。
