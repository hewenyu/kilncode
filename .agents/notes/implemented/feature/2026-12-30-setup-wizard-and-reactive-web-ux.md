# Agent Note: 精简配置向导与响应式浅深色 Web 界面

Status: implemented
Touches: docs/configuration.md, docs/control.md, src/corps/setup_wizard.cpp, src/corps/control.cpp, ui/**, tests/catalog.py, tests/onboarding.py, tests/routing.py, tests/swarm.py, tests/terminal.py, tests/terminal_extra.py, tests/overview.cjs, tests/dashboard.cjs

## Problem

1. **首次配置与高频切换步骤冗长**：旧 `/provider` 向导强制要求先手填地址再以 OpenAI Bearer 探测 `/v1/models`，Anthropic 用户不仅无法直接用原生协议探测，还要逐屏填写执行模型与上下文窗口（合计 8–12 屏）；`/model` 每次必先经过角色选择；`/help` 平铺 35 条命令难以扫视。
2. **Web 总览与控制台刷新破坏操作连续性**：`ui/overview.js` 每次 400ms–3s 刷新调用 `grid.replaceChildren()` 全量重建卡片，导致文字拖选和焦点频繁丢失；`ui/app.js` 刷新状态时收起用户已展开的 diff；两套网页均缺少系统深色主题适配和便捷只读复制按钮。

## Decision

- **预设优先的 `/provider` 向导与快捷 `/model`（`src/corps/setup_wizard.cpp`、`src/corps/control.cpp`）**：
  - 新增第 1 步「选择服务预设」（`OpenAI`、`Anthropic`、自定义 OpenAI Responses、自定义 Anthropic Messages），在输入密钥与探测 `/v1/models` 之前确定协议，内置预设跳过地址填写。
  - 地址编辑非破坏性回退；默认执行模型跟随主力、上下文窗口与压缩比例自动采用服务上报值 / `models.dev` / `200K · 80%`，确认页提供按需展开的「单独配置执行模型」与「调整上下文窗口」，将常见首次接入压缩至 4–5 屏。
  - `/model` 直达主力模型选择并提供 `⇄ 切换执行模型` 与 `/model executor`；服务新增模型支持「仅添加到列表」与「添加并立即切换」；`/help` 归纳为 5 个功能分类。
- **键值复用总览、只读复制、diff 展开记忆与自适应主题（`ui/*`）**：
  - `ui/overview_render.js` 与 `ui/overview.js` 引入 `reconcileCards()` 按 `cardKey` 与内容指纹增量更新卡片，未变化卡片保持同一 DOM 节点引用（零 `innerHTML`，严格满足只读契约）。
  - 在总览卡片头部/元数据区提供纯本地剪贴板复制按钮（`复制 ID` / `复制命令`，严格不进入 `.readonly-alert.waiting` 且不含任何写操作文案）。
  - `ui/app.js` 用 `openDiffs` 集合记忆「文件变更」中用户展开的 `<details>`，刷新时不折叠；`ui/index.html`、`ui/style.css`、`ui/overview.html`、`ui/overview.css`、`ui/overview_cards.css` 统一启用 `color-scheme: light dark` 与 `@media (prefers-color-scheme: dark)` 令牌。

## Alternatives considered

- **在网页引入前端框架（如 React/Preact）解决卡片重建**：会破坏零外部前端运行时依赖与单文件内嵌架构；一个 40 行的原生 `reconcileCards()` 即可零依赖实现同等的 DOM 节点复用且保持零 `innerHTML`。
- **把 `/provider` 预设做成独立配置文件或隐藏命令行参数**：仍无法改善首次启动交互体验；放在向导第 1 步既照顾直接用官方 API 的用户，也保留自定义网关的完整能力。

## Consequences

- 新用户接通 OpenAI / Anthropic 从 8–12 屏降至 4–5 屏，`/model` 与 `/help` 日常操作摩擦显著下降。
- Web 总览与控制台在实时推送下保持拖选、焦点与展开的 diff 稳定，并支持系统浅深色主题，全部由 `ctest` 与 Playwright `tests/dashboard.py` 持续门禁。
