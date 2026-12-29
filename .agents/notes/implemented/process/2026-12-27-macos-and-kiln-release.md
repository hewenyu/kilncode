# Agent Note: macOS 原生依赖收敛、APFS 大小写保护与 Kiln 多平台发布

Status: implemented
Touches: AGENTS.md, CMakeLists.txt, src/core/workspace.cpp, src/harness/**, tests/**, tools/verify-v1.mjs, tools/ctest.sh, npm/**, .kiln/**, .github/workflows/verify.yml, README.md, README.zh-CN.md, THIRD_PARTY.md, docs/architecture.md

## Problem

在 macOS（Apple Silicon、默认大小写不敏感 APFS）上构建与分发 `kilncode` 暴露出四类问题：
1. `src/core/workspace.cpp` 仅调用 OpenSSL 计算 SHA-256，导致 macOS 默认构建缺少 `-DOPENSSL_ROOT_DIR` 即失败，产出的 Mach-O 二进制动态绑定 `/opt/homebrew/opt/openssl@3/lib/libcrypto.3.dylib`，无法直接分发给未安装 Homebrew `openssl@3` 的用户，也无法在 `darwin/arm64` 上交叉编译 `x86_64`。
2. `CMakeLists.txt` 强制从系统头路径查找 `nlohmann/json.hpp`，未安装 Homebrew `nlohmann-json` 的 macOS 机器（含 `darwin/arm64` 构建机）无法开箱配置。
3. 大小写不敏感的 APFS 上，`.ENV`、`.Git/config`、`.KILNCODE/config.json` 等变体绕过了大小写敏感的私密路径拦截；同一文件的大小写别名会分裂路径锁、已读版本与账本；Finder 自动生成的二进制 `.DS_Store` 会污染工作区扫描并阻塞 `rollback`。
4. 仓库缺少多平台预编译二进制与 npm 入口包发布链路，用户只能本地从源码编译；`tests/dashboard.cjs` 在 macOS 上也未自动探测系统 Chrome。

## Decision

在 macOS 上改用系统 `CommonCrypto`（`<CommonCrypto/CommonDigest.h>`）计算 SHA-256，移除 macOS 对 OpenSSL 的构建和运行期链接依赖，使产物只链接 `/usr/lib/{libcurl.4,libc++.1,libSystem.B}.dylib` 并支持在 `darwin/arm64` 宿主机同时产出 `arm64` 与 `x86_64` 二进制；Linux 仍使用 `OpenSSL::Crypto`。`CMakeLists.txt` 优先查找系统 `nlohmann/json.hpp`（包含 Homebrew 路径提示），缺失时回退到固定 SHA-256 摘要的 `FetchContent` 头文件压缩包，并允许通过 `-DKILNCODE_VERSION=...` 注入发布版本号。

在 `src/harness/files.cpp`、`src/harness/file_harness.cpp` 与 `src/core/workspace.cpp` 中对私密名称检查与 macOS 状态目录包含判断统一做 ASCII 小写折叠；`Files::checked` 在确认非符号链接后，对磁盘已有路径段取 `fs::canonical(...).filename()` 以统一大小写别名；工作区扫描跳过 `.DS_Store`。`tests/dashboard.cjs` 在 macOS 上未设 `CHROMIUM_BIN` 时自动探测系统 Chrome / Chromium / Edge。

删除 GitHub Actions 工作流 `.github/workflows/verify.yml`（保留验收台账 `.github/acceptance-v1.json`），将全部持续集成迁移至 `.kiln/workflows/ci.yml`（覆盖 `dsh-osc` 治理检查、Linux/macOS 构建与 CTest、`tools/verify-v1.mjs` 验收回放以及 macOS Chrome 面板测试）与 `.kiln/workflows/release.yml`、`.kiln/merge.yml`、`.kiln/runtimes.{toml,lock}`，使用 Kiln 构建 `darwin/arm64`、`darwin/amd64`、`linux/arm64`（Debian 12 容器以兼容 glibc 2.36+）与 `linux/amd64` 发布二进制并上传至 GitHub Releases 与 `SHA256SUMS`。同时在 `npm/` 提供无第三方依赖的 Node 启动器与构建期暂存脚本（源码仓库不提交 `package.json`），由 Kiln `release.npm` 先发布四个平台二进制包 `@yuebanlaosiji/kilncode-{darwin,linux}-{arm64,amd64}`，再发布主命令包 `@yuebanlaosiji/kilncode`。交互终端下，npm 的 POSIX 入口通过 Node 解析平台包路径，再用 `exec` 将原生 CLI 放在同一 PID 上。这样，终端前台进程组和只向启动器 PID 发送的 `SIGINT`、`SIGWINCH` 都直接到达界面。管道模式继续使用 Node 异步 `spawn`，转发信号并保留退出状态。

## Alternatives considered

- 在交互模式下把收到的每个 `SIGINT` 转发给子进程。前台进程组可能已经收到同一个信号，延迟转发会把一次中止变成紧接着退出。使用 POSIX `exec` 也能支持尚未提供 `process.execve` 的 Node 18。
- 在 macOS 静态链接 Homebrew `libcrypto.a`：仍要求每台 macOS 开发机和构建机准备双架构 OpenSSL 静态库，不如直接复用系统 `CommonCrypto`。
- 仅在仓库内新增 `package.json` 并用 `pnpm pack` 打包：会给纯 C++ 仓库引入冗余的 Node 依赖清单，干扰治理检查与工具链锁文件推导；改由构建期 `npm/stage-package.mjs` 生成临时清单交给 Kiln `PackNpm` 确定性打包更轻量。
- 用 `spawnSync` 编写 npm 启动器：无法在 `SIGINT` 下保持包装进程存活等待交互 TUI 自行处理 `Ctrl+C`，会造成终端会话孤儿进程。

## Consequences

macOS 上仅需 Xcode 命令行工具和 CMake 即可编译运行，发布的 macOS 二进制不依赖 Homebrew 动态库。CI 与发版完全由 Kiln 自托管 Runner 承接，不再运行 GitHub Actions。带 `v*` 标签推送（或通过合并队列自动打标）会同时产出 GitHub Releases 资产与 npm 跨平台 CLI 包。Linux 预编译包面向 Debian 12 / Ubuntu 24.04+（glibc >= 2.36）并依赖系统 `libcurl.so.4` 与 `libcrypto.so.3`。

Kiln 仅保留失败步骤的末尾 50 行。构建和发布执行相同的 CTest 参数，失败时在末尾重列失败用例名并透传退出码，不复制断言值或终端记录。

Linux OCI 运行器的 2 个 CPU 同时执行两组 CTest，避免三组启动密集型测试在 ASan 构建中互相争抢。每组 120 秒不变。参数校验与其他 CLI 功能测试共用进程启动时限，断言仍要求错误退出、明确诊断、不产生模型请求。
