# Agent Note: 可扩展认证接口与 Fly.io Sprite Connectors 接入

Status: implemented
Touches: src/core/**, src/protocol/**, config/defaults.json, docs/configuration.md, tests/kernel.py, CMakeLists.txt

## Problem

内置配置此前只读取单个 `KILNCODE_API_KEY` 环境变量，并把鉴权头硬编码在 `http_sse_client.cpp` 中。用户同时希望零配置兼容 `ANTHROPIC_AUTH_TOKEN` 与 `KILN_BASE_URL`、支持手动填写自定义 API Key/URL/请求头/查询参数，以及为未来的平台免密网关（例如 Fly.io Sprite Connectors）和更多认证方式预留统一扩展点。

## Decision

在 `src/protocol/auth.{hpp,cpp}` 引入 `AuthSpec`、`AuthContext` 与 `register_auth_provider(kind, resolver)` 注册表，将鉴权逻辑从 `http_sse_client.cpp` 中解耦。首批内置三种认证模式：`api_key`（支持 `api_key_envs` 优先级回退、`bearer` / `x-api-key` / 自定义 `header` / `query` / `none`、静态 `headers` 与密钥 `header_envs`）、`none`（本地匿名服务）和 `sprite_connector`（支持 Sprites 2 内网网关 `http://sprite.internal/v1/gateway`、Sprites 1 网关 `https://api.sprites.dev/v1/gateway` 以及 `/list` 自动发现）。默认配置保留 `KILNCODE_API_KEY` 为首选，未设置时自动回退至 `ANTHROPIC_AUTH_TOKEN`；显式置空 `KILNCODE_API_KEY=""` 仍严格报错，不触发静默回退。同时补充 OpenAI Responses `include: ["reasoning.encrypted_content"]`、推理输出上限抬升、空闲流超时和日志半写回滚。

## Alternatives considered

- 在 `http_sse_client.cpp` 里不断堆叠 `if/else` 分支难以维护，也无法让未来的 OAuth 或 IAM 认证通过注册接口接入。
- 允许配置里直接内联明文密钥容易导致凭证意外提交或泄露，因此继续禁止内联 `api_key` / `token` / `access_token`。
- 直接无条件覆盖 `KILNCODE_API_KEY` 会破坏现有空密钥报错负例，因此采用“未设置才回退、显式置空不回退”的语义。

## Consequences

所有通过 `auth` 引用的环境变量都会被自动纳入 `unsetenv` 与按长度降序脱敏集合（含 JSON 对象键名）。新增认证协议只需注册一个 `AuthResolver`。Sprite Connectors 的内网 HTTP 放行仅限于 `kind: "sprite_connector"` 且主机为 `sprite.internal` 或 `*.internal`。
