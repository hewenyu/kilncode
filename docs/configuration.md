# 模型、思考档位、认证与权限

## 选择模型

直接运行 `kilncode models`，可以同时看到两个角色当前的模型、思考档位、认证类型（`auth_kind` / `auth_source`）和各自的候选池。内置模型优先读取 `KILNCODE_API_KEY`（若显式置空 `KILNCODE_API_KEY=""` 则直接报错，不会静默回退）。仅当用户通过 `KILNCODE_BASE_URL` / `KILN_BASE_URL` 或全局 `~/.kilncode/config.json` 显式配置了端点或认证时，未设置 `KILNCODE_API_KEY` 才会回退读取 `ANTHROPIC_AUTH_TOKEN`；面向内置默认地址 `https://2api.i6dc.com` 且未显式配置端点时，不会将环境中的 `ANTHROPIC_AUTH_TOKEN` 自动发往默认代理。

| 配置名 | 协议 | 用途 | 内置档位 |
| --- | --- | --- | --- |
| `flash` | OpenAI Responses | 指挥官、执行者的默认项 | `off low high max`，默认 `high` |
| `flash-messages` | Anthropic Messages | 在任一候选池中手动选择 | `off low high max`，默认 `high` |
| `audit` | OpenAI Responses | 独立无工具审核请求 | 不附加思考参数 |

三者默认指向 `https://2api.i6dc.com` 的 `deepseek-v4.1-flash`。审核配置独立，默认使用同一个上游模型。需要不同的审核模型时，增加一个 Profile 并修改 `roles.auditor.profile`。

配置按[内置默认值](../config/defaults.json)、用户 `~/.kilncode/config.json`（支持 dotfiles 符号链接）、项目 `.kilncode/config.json` 的顺序合并（若项目配置与全局配置解析为同一文件，例如在 `$HOME` 下运行，则跳过重复的项目层合并）。对象按字段覆盖，数组整体替换，`null` 删除继承的字段。全局配置可通过 `trusted_workspaces`（绝对路径数组，加载时规范化比对）声明可信项目根目录；**未列入全局 `trusted_workspaces` 的项目配置**禁止：修改 `trusted_workspaces`、增删 Profile、修改当前全局审核 Profile、覆盖 `provider`/`base_url`/`endpoint_path`/`auth`/`api_key_env`/`api_key_envs`/`append_v1`，以及改写 `roles.auditor` 或将 `roles.commander`/`roles.executor` 导向全局候选池之外或全局审核 Profile。每个模型的 `reasoning` 能力表整体替换。更换模型名或协议时会清除原能力表。

可以用 `KILNCODE_HOME` 指定独立的状态目录。`KILNCODE_BASE_URL`（或别名 `KILN_BASE_URL`）、`KILNCODE_MODEL`（或 `KILN_MODEL`）和 `KILNCODE_PROTOCOL`（或 `KILN_PROTOCOL`）调整内置默认值。当 `KILNCODE_PROTOCOL=anthropic_messages` 时，`audit` Profile 会同步切为 `anthropic_messages`。自定义模型建议用独立 Profile，避免同时改动审核模型。支持 HTTPS，上游根地址可带 `/v1`，也可用 `endpoint_path` 覆盖请求路径或用 `append_v1: false` 关闭自动补 `/v1`。仅本机服务（或 `sprite_connector` 的 `*.internal` 内网网关）可以使用 HTTP。无鉴权的本机模型可省略 `api_key_env`。

## 终端选择与临时覆盖

未设置密钥时，空输入框下方提供连接菜单。直接输入 `/login` 也能打开隐藏输入框。先检查将接收请求的提供商和地址，使用自建网关时请先用 `/provider` 选对端点。单独提交 `/login` 后再粘贴密钥，避免将它写入命令参数、任务或配置。此操作仅设置当前进程中指挥官所选 Profile 的临时凭据，优先于该 Profile 的环境变量，直到替换或退出。切换到其他 Profile、发起蜂群或审核时不会复用它。续接会话需重新配置或预先设置环境变量。

该输入框只支持 API Key 认证。保存不会发起验证请求，首次提交任务时才访问端点。缺少密钥时，终端在记录用户任务前提示补充凭据。按 ↑ 或 Ctrl+R 可重新编辑未发送的内容。一次性 CLI 请求仍按原规则报错。

交互任务的首次请求收到 HTTP 401 或 403 时，用 `/login` 更换凭据，或用 `/provider` 选择正确的端点，再按 Ctrl+R 取回任务。被拒绝的输入仍可在本地历史中查看，不会自动带进之后的模型请求或压缩摘要。如果这一轮已经执行工具，系统会保留原始目标和工具结果。

输入 `/provider`，选择提供商、模型、推理强度，最后一步确认时一次性切换指挥官。每一步都可按名称筛选，↑↓ 移动，Esc 返回上一步，在第一步取消。`/model` 从模型开始，`/effort` 只调强度。只有一个档位或不传推理参数时，确认模型后直接完成。若选择期间网页已切换配置，旧菜单会提示重新选择。执行者继续使用 `/use executor` 与 `/effort executor`。

| 启动参数 | 会话命令 | 生效规则 |
| --- | --- | --- |
| `--provider team` | `/provider team` | 限定指挥官的候选池。优先沿用该提供商下的当前配置，否则使用池内第一项 |
| `-m flash` 或 `--model flash` | `/model flash` | 优先按 Profile 名匹配，其次按唯一上游模型名匹配。同名冲突须指定提供商或 Profile |
| `-p flash`、`--profile flash` 或 `--commander flash` | `/use commander flash` | 精确选择 Profile。不可与 `-m` 同时使用 |
| `--effort high` 或 `--commander-effort high` | `/effort high` | 必须是目标模型支持的档位 ID |

同一网关的多个 Profile 可使用相同的 `provider` 名称分组。省略时使用 Profile 名。未获信任的项目不能改写提供商归属。`-c` 或 `--config` 可重复指定 `model`、`model_provider`、`model_reasoning_effort`，例如 `kilncode -c model=flash -c model_reasoning_effort=high`。这里只支持这三个键，配置文件继续使用 JSON。启动参数不会重写全局默认值，`resume` 可重新覆盖会话选择。

## 可扩展认证与接入方式（Provider Auth & Connectors）

所有 Profile 通过统一的 `auth` 契约接入（禁止在配置文件中内联明文 `api_key`、`token` 或 `access_token`）。内核已在 `src/protocol/auth.hpp` 提供 `register_auth_provider(kind, resolver)` 注册接口，方便后续继续接入 OAuth、IAM 或企业凭证代理。

### 1. 手动填写 URL + API Key / 自定义请求头 / 查询参数（`kind: "api_key"`）

```json
{
  "profiles": {
    "custom-openai": {
      "protocol": "openai_responses",
      "model": "deepseek-v4.1-flash",
      "base_url": "https://2api.i6dc.com",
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

网关的模型目录可能只返回模型名。kilncode 按用户确认的 Profile 发送请求，既不枚举全局档位，也不靠逐档试错来猜上游能力。内置表依据 [DeepSeek 思考模式文档](https://api-docs.deepseek.com/guides/thinking_mode)编写。网关接受参数只说明请求成功，服务端实际分配多少推理预算仍由上游决定。

下面的配置将 Responses 限制为 `high/max`，Messages 锁定 `high`，另新增一个完全不附加思考参数的 `plain` Profile 并显式指定 `roles.auditor`。由于示例新增了 Profile 并配置了审核角色，请将其放入全局 `~/.kilncode/config.json` 试用；若需放入项目 `.kilncode/config.json`，请先在全局 `~/.kilncode/config.json` 的 `trusted_workspaces` 数组中加入该项目的绝对根路径。

```json
{
  "profiles": {
    "flash": {
      "reasoning": {
        "default": "high",
        "levels": [
          {"id": "high", "label": "高", "wire": {"reasoning": {"effort": "high"}}},
          {"id": "max", "label": "最高", "wire": {"reasoning": {"effort": "xhigh"}}}
        ]
      }
    },
    "flash-messages": {
      "reasoning": {
        "default": "high",
        "levels": [
          {"id": "high", "label": "高", "wire": {"thinking": {"type": "enabled"}, "output_config": {"effort": "high"}}}
        ]
      }
    },
    "plain": {
      "protocol": "openai_responses",
      "model": "deepseek-v4.1-flash",
      "base_url": "https://2api.i6dc.com/v1",
      "api_key_env": "KILNCODE_API_KEY",
      "context_limit": 131072,
      "compact_ratio": 0.8
    }
  },
  "roles": {
    "commander": {"default": "flash", "default_reasoning": "max", "candidates": ["flash", "flash-messages", "plain"]},
    "executor": {"default": "plain", "default_reasoning": null, "candidates": ["plain", "flash-messages"]},
    "auditor": {"profile": "audit"}
  }
}
```

- `id` 是 CLI、TUI 和控制面使用的值，可以是上游自定义档位。`label` 只用于显示。`wire` 是合并到请求体里的 JSON 片段。比如上游只接收 `xhigh` 时，本地的 `max` 可以映射为 `{"reasoning":{"effort":"xhigh"}}`。
- 单档可省略 `default`，多档必须指定合法默认值。没有能力表时沿用上游默认行为。历史推理块只在同一协议、同一 Profile、同一模型内回填。合并后的 `reasoning.effort: "none"` 或 `thinking.type: "disabled"` 会关闭对应协议的推理块回填。
- 指挥官、执行者和独立审核都使用所选 Profile 的输出上限。开启推理时默认 `16384`，其余情况默认 `8192`。Profile 的 `max_output_tokens` 可改写这个默认值，再依次合并 `extra` 和选定档位的 `wire`。两者若指定协议原生字段，Responses 取 `max_output_tokens`，Messages 取 `max_tokens`。不要用这些配置替换会话、模型和工具定义。
- Responses 始终发送 `store: false`。如需指定 `include`，请使用字符串数组。程序按原顺序去重，并在开启推理时补齐 `reasoning.encrypted_content`。
- Messages 的 `thinking` 为 `enabled` 或 `adaptive` 时会剥离 `temperature`、`top_p`、`top_k`。`enabled` 且设置了 `budget_tokens` 时，最终 `max_tokens` 至少为思考预算加 `4096`（可通过 `extra.min_output_tokens` 调整这部分预留）。若当前用户轮次内已存在缺少 `thinking` / `redacted_thinking` 块的助手 `tool_use` 记录（例如中途跨协议或切换思考开关继续同一轮），本轮请求会自动降级关闭本次请求的 `thinking` 与 `output_config`，避免上游因格式不匹配报错；同轮次内伴随 `tool_result` 注入的 `context_note` 文本不会误判为新用户轮次。
- 角色候选池是硬边界。优先级从高到低依次为单次派工、派工模板、运行中手动选择、启动参数、配置默认项。指挥官调整下一次推理，执行者调整下一波派工。已发出的请求继续按原配置解码。
- `/effort commander` 列出档位，`/effort commander low` 只改档位。`/use commander flash max` 同时改两项。切模型不填档位时保留相同 ID，否则使用目标模型默认值。配置不合法会在本机报错。

## 兵团权限

`--mode full` 自动运行工具。`--mode auto` 先查白名单，未命中时用 `roles.auditor` 单独审核。审核通过就继续，拒绝、无效返回或审核不可用会请求用户裁决。只要全局配置为 `permission_mode: "auto"`，或命令行显式传入 `--mode auto`（且 `kilncode resume` 未显式指定 `--mode` 时不会将全局 `auto` 降级为 `full`），程序都会锁定权限模式为 `auto` 并强制沿用全局白名单，忽略项目 `.kilncode/config.json` 对 `permission_mode` 与 `whitelist` 的覆盖（即使该项目位于 `trusted_workspaces` 中亦然）。审核会向配置的端点提交操作参数和任务描述。启用前先确认上游可以处理这些数据。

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

路径规则只约束带 `path` 参数的工具（`allowed_paths` 中单星号 `*` 仅匹配单层路径段，`**` 跨层匹配）。`shell_prefixes` 仅放行匹配前缀的简单命令，会对前缀后的参数做结构化安全校验：拒绝 Shell 元字符、管道、重定向、换行与引号，拦截已知高危选项（如 `-c`、`--exec`、`--upload-pack`/`--receive-pack` 含 `=` 形式、独立或紧贴的 `-o*`/`--output`、`find` 的 `-exec`/`-execdir`/`-ok`/`-okdir`/`-delete`/`-fprint*`、`git` 的 `-C`/`--git-dir`/`--work-tree`/`--no-index` 等），并校验类路径参数留在工作区内且不指向私有凭据文件（如 `.env*`、`..`、绝对路径或 `~`）。默认前缀表为空。TUI 用 `1` 放行本次、`2` 放行并保存规则、`3 原因` 拒绝（空行回车默认拒绝）。保存范围为本兵团和该操作的精确参数，插件还绑定整个插件目录的文件与清单指纹。规则在 `run/<代号>.whitelist.json`（含 `fsync` 落盘），停用兵团后可删除该文件撤销持久放行。

`auto` 不是操作系统沙箱。项目配置、钩子、可执行插件和 Shell 均能用当前用户权限工作。只在可信目录启动，避免将密钥或私密数据放在命令、插件输出和战情板中。

## 新增自定义 API 提供商

在交互终端输入 `/provider`，选择「+ 新增 API 提供商」。依次填写名称、API 地址、模型 ID 和密钥环境变量名，选择协议。填写时按 Enter 或 Tab 前进，按 Esc 或 Shift+Tab 返回上一步。必填项留空时保留已填内容，确认页可选「返回修改」。默认选中「取消」。选择「保存」会写入全局配置并保留当前模型，选择「保存并使用」还会切换本次会话的指挥官。

确认前可随时取消。初次添加不会猜测上游支持的推理档位，需指定档位时按本页示例补充 `reasoning` 表。

以下命令为团队网关创建名为 `team` 的 Profile。请将地址与模型名换成网关提供的值，并在启动 KilnCode 的环境中设置 `TEAM_API_KEY`。

```sh
kilncode provider add team --base-url https://api.example.com/v1 \
  --model team-model --api-key-env TEAM_API_KEY
kilncode models
kilncode --provider team
```

默认使用 Responses。要改用 Messages，在新增命令末尾加 `--protocol messages`。`--api-key-env` 只接受环境变量名，首字符须为英文字母或下划线，其余字符还可用数字。保存时不会连接上游，也不会保存该变量的值。地址支持 HTTPS 和本机 HTTP，不能包含用户名、密码、查询串或片段。

新增命令在全局配置中添加同名提供商与 Profile，并追加到指挥官和执行者的候选池。默认模型与审核配置保持原样。在交互终端中创建的提供商可以立即选择。其他运行中的进程仍需重新启动。项目显式配置的候选池优先，项目限定指挥官候选池时不会提供「保存并使用」，请将新名称加入对应项目候选池并重新启动。

若名称已被占用、全局配置损坏、写入后会超过 8 MiB 或 `config.json` 是符号链接，命令会退出并保留原文件。使用符号链接管理配置的用户仍可在链接指向的源文件中手动维护 Profile。
