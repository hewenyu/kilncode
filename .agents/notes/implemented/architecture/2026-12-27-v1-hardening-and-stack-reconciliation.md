# Agent Note: v1 安全并发加固与需求技术栈取舍

Status: implemented
Touches: CMakeLists.txt, config/defaults.json, src/**, npm/**, .kiln/workflows/**, docs/**

## Problem

[需求规格](../../../../docs/requirements.md)推荐了 `Asio`、`CLI11`、`spdlog`、`Catch2` 与 `vcpkg`，并设想了标签寻址、`urgent` 抢占与对象形态的 `provider_opaque`。实际落地并经全仓安全并发审计后，需对两项关键变化立据：一是 v1 相对原始需求的技术栈与行为收敛；二是针对凭据回退、白名单绕过、跨进程死锁、插件篡改与 CI/发版链路的系统性加固。

## Decision

1. **依赖与构建收敛**：不引入 `Asio`、`CLI11`、`spdlog`、`Catch2` 与 `vcpkg`，改用 POSIX `poll`、内置参数解析器、`libcurl` multi、哈希锁定 `FetchContent`（`FTXUI`、`cpp-httplib`、`nlohmann/json`）、macOS `CommonCrypto`（Linux 用 OpenSSL）及直接驱动真实 CLI 的 Python + Playwright 测试。`CMakeLists.txt` 合并单消费者 `kiln_common` 为单一 `kilncode` 目标，并在 macOS 查找 `CURL` 时屏蔽 `/opt/homebrew` 与 `/usr/local`，确保纯系统库链接。
2. **v1 行为取舍**：跨兵团寻址固定使用不可变 `corps_id` 而非会随任务变化的自动标签；`urgent` 消息立即提醒并在下一边界注入，不隐式抢占运行中工具（显式调用 `abort_tool` 中止）；`spawn_unit` 为同步波次，超限拒收时 `active_slots` 为空；`provider_opaque` 统一为 JSON 数组以承载多段思考与密文块。
3. **安全、并发与发布加固**：未显式配置端点时禁止将环境 `ANTHROPIC_AUTH_TOKEN` 发往默认代理 `https://2api.i6dc.com`；`shell_prefixes` 实施结构化参数与工作区路径校验；插件改用目录级常规文件指纹（拒绝目录内软链），受限执行者跳过全部工作区本地钩子；写入路径先释放 `journal.lock`/`scan.lock` 再发 IPC，只读 `journal_view()` 非阻塞且不被待确认冲突阻断；执行者进程组登记与查杀前校验后代关系；CI 启用 `-fno-sanitize-recover=all` 与 `UBSAN_OPTIONS=halt_on_error=1`，发版脚本与 npm 启动器统一严格 SemVer 校验与信号退出兜底。

## Alternatives considered

- **按需求引入 Asio / CLI11 / spdlog / Catch2 / vcpkg**：会显著增加外部依赖与双平台构建成本，且单元测试难以覆盖真实进程组、伪终端、UDS 与文件锁竞争。
- **保留单消费者 `kiln_common` 与默认 CURL 查找**：人为割裂四个目录，且装有 Homebrew `curl` 的 macOS 会链接非系统动态库。
- **对异常 `v*` 标签静默回退 `1.0.0`**：会导致二进制版本与 npm 包版本错位，甚至误发错误版本。

## Consequences

内核维持约九千行 C++20、零重型运行时和 macOS 纯系统库链接。后续若需扩展第 3 种协议、原生 Windows 或 MCP 动态工具发现，应另行立据演进抽象层，不破坏 v1 契约。
