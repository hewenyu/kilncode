# Agent Note: 可扩展认证接口与 Fly.io Sprite Connectors 接入

Status: implemented
Touches: src/core/**, src/protocol/**, config/defaults.json, docs/configuration.md, tests/kernel.py, tests/protocols.py, CMakeLists.txt

## Problem

内置配置此前只读取单个 `KILNCODE_API_KEY` 环境变量，并把鉴权头硬编码在 `http_sse_client.cpp` 中。用户同时希望零配置兼容 `ANTHROPIC_AUTH_TOKEN` 与 `KILN_BASE_URL`、支持手动填写自定义 API Key/URL/请求头/查询参数，以及为未来的平台免密网关（例如 Fly.io Sprite Connectors）和更多认证方式预留统一扩展点。

## Decision

在 `src/protocol/auth.{hpp,cpp}` 引入 `AuthSpec`、`AuthContext` 与 `register_auth_provider(kind, resolver)` 注册表，将鉴权逻辑从 `http_sse_client.cpp` 中解耦。首批内置三种认证模式：`api_key`（支持 `api_key_envs` 优先级回退、`bearer` / `x-api-key` / 自定义 `header` / `query` / `none`、静态 `headers` 与密钥 `header_envs`）、`none`（本地匿名服务）和 `sprite_connector`（支持 Sprites 2 内网网关 `http://sprite.internal/v1/gateway`、Sprites 1 网关 `https://api.sprites.dev/v1/gateway` 以及 `/list` 自动发现）。默认配置保留 `KILNCODE_API_KEY` 为首选，未显式配置端点或认证时，内置默认端点不会回退至 `ANTHROPIC_AUTH_TOKEN`。回退条件见[后续修订](2026-12-27-v1-hardening-and-stack-reconciliation.md)与[配置说明](../../../../docs/configuration.md)；显式置空 `KILNCODE_API_KEY=""` 仍严格报错，不触发静默回退。同时补充 OpenAI Responses `include: ["reasoning.encrypted_content"]`、推理输出上限抬升、空闲流超时和日志半写回滚。

同一次推理的自动发现和模型请求共用五次尝试。发现成功后复用选定的网关地址，下一次推理重新解析。配置错误及用户中断直接返回。非交互命令只在本轮完成且没有后续工具调用时输出最终答复，交互订阅通过 `text_delta.attempt` 和 `upstream_retry` 区分草稿。

独立审核和普通推理共用 Profile 请求参数，审核仍使用隔离的上下文及空工具表。合并 `extra` 与 `wire` 后再决定是否回填历史推理块，以及是否补齐 Responses 的 `reasoning.encrypted_content`。提供用量的审核响应按审核模型和档位计入统计。

## Alternatives considered

- 在 `http_sse_client.cpp` 里不断堆叠 `if/else` 分支难以维护，也无法让未来的 OAuth 或 IAM 认证通过注册接口接入。
- 允许配置里直接内联明文密钥容易导致凭证意外提交或泄露，因此继续禁止内联 `api_key` / `token` / `access_token`。
- 直接无条件覆盖 `KILNCODE_API_KEY` 会破坏现有空密钥报错负例，因此采用“未设置才回退、显式置空不回退”的语义。
- 让发现过程单独重试会叠加等待时间，已经选定网关后再次发现还可能把同一请求的重试发到不同地址。

## Consequences

所有通过 `auth` 引用的环境变量及其 URL 编码形式都会被自动纳入 `unsetenv` 与按长度降序脱敏集合（含 JSON 对象键名）。`http_sse_client.cpp` 不再包含遗留鉴权头回退分支，避免 `scheme: "query"` 泄露额外 `Authorization` 头。新增认证协议只需注册一个 `AuthResolver`。Sprite Connectors 的内网 HTTP 放行仅限于 `kind: "sprite_connector"` 且主机为 `sprite.internal` 或 `*.internal`，`/list` 自动发现仅接受与网关同源的 `gateway_base_url` / `base_url`。重试遵循 `Retry-After` 与抖动退避，覆盖 HTTP 408/429/5xx（排除 501/505）。
