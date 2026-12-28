<div align="center">

<img src="docs/assets/kilncode.svg" alt="kilncode" width="207" />

[English](README.md) · **简体中文**

**用 C++20 编写的终端编程助手，支持多兵团协作、同目录并发派工与可回滚文件账本。**

[![最新版本](https://img.shields.io/github/v/release/hewenyu/kilncode?sort=semver&style=flat-square&label=最新版本)](https://github.com/hewenyu/kilncode/releases/latest)
[![npm](https://img.shields.io/npm/v/%40yuebanlaosiji%2Fkilncode?style=flat-square)](https://www.npmjs.com/package/@yuebanlaosiji/kilncode)
[![支持平台](https://img.shields.io/badge/平台-macOS%20%7C%20Linux%20%7C%20WSL-0969da?style=flat-square)](#安装)

</div>

你可以在一个项目里同时启动多个独立指挥官，也可以分别打开 CI、CD 项目，再用第三个终端零推理开销地查看进展、分派任务；无需额外 Git 工作树，也不需要常驻后台守护进程。

先让模型用读文件、改文件和 Shell 做事。使用一段时间后，从真实会话里找出反复出现的命令，把值得保留的流程提炼成个人插件。

## 核心特性

- **多兵团零推理协作**：每个指挥官拥有独立的 Unix 域套接字、收件箱和会话日志，可用 `/corps --all` 与 `/status` 零 Token 查本地与跨项目状态，用 `@代号` 和 `/msg` 发送持久指令或留言。
- **同目录两层并发派工**：通过 `/swarm` / `spawn_unit` 在原工作区并发派出一次性执行者，不建额外工作树；可限定精确写入路径，也可在 CAS 版本校验下自由协作。
- **版本校验写入与故障安全回滚**：内置编辑要求先读后写，按路径锁校验纳秒级修改时间与 SHA-256；受管编辑与扫描型修改统一记入账本，支持 `kilncode rollback` 按轮次或指定执行者安全撤销。
- **跨协议会话与显式思考档位**：在同一份本地规范 JSONL 日志上热切换 OpenAI Responses 与 Anthropic Messages，支持各模型独立思考档位、可扩展认证与 Fly.io Sprite Connectors 免密网关。
- **双权限模式与内置图形控制台**：仅保留 `full` 与 `auto`（白名单 + 独立审核模型 + 终端/网页先到先得裁决，审批先于资源租约）；`kilncode ui` 提供仅本机可访问的浏览器控制台。
- **从真实会话提炼插件**：合并主会话与执行者归档聚类重复命令（`kilncode candidates`），生成待审查插件（`kilncode forge`），运行中用 `/reload` 热加载。

## 安装

### 通过 npm 或 npx 安装（推荐）

支持 **macOS**（Apple Silicon / Intel）和 **Linux**（`x86_64` / `arm64`），需要 Node.js 18+；Windows 请在 WSL 中使用：

```sh
npm install -g @yuebanlaosiji/kilncode
kilncode --version
```

也可以免全局安装直接运行：

```sh
npx @yuebanlaosiji/kilncode --help
```

### 通过 curl 安装

直接从 [GitHub Releases](https://github.com/hewenyu/kilncode/releases/latest) 拉取对应平台单文件二进制，并对照 `SHA256SUMS` 校验 SHA-256 摘要：

```sh
os="$(uname -s | tr '[:upper:]' '[:lower:]')"
arch="$(uname -m)"
case "$arch" in x86_64) arch=amd64 ;; aarch64|arm64) arch=arm64 ;; esac
asset="kilncode-${os}-${arch}"
base="https://github.com/hewenyu/kilncode/releases/latest/download"
mkdir -p "$HOME/.local/bin"
tmpdir="$(mktemp -d)"
curl -fsSL "$base/$asset" -o "$tmpdir/$asset"
curl -fsSL "$base/SHA256SUMS" -o "$tmpdir/SHA256SUMS"
(cd "$tmpdir" && grep "  ${asset}\$" SHA256SUMS | (command -v sha256sum >/dev/null && sha256sum -c - || shasum -a 256 -c -))
install -m 0755 "$tmpdir/$asset" "$HOME/.local/bin/kilncode"
rm -rf "$tmpdir"
export PATH="$HOME/.local/bin:$PATH"
kilncode --version
```

> **macOS 说明**：通过 `npm`、`npx` 或 `curl` 安装不会附加浏览器隔离属性（`com.apple.quarantine`），下载后可直接运行，无 Gatekeeper 拦截弹窗。若通过 Safari / Chrome 手动点击下载二进制，首次运行前执行一次 `xattr -d com.apple.quarantine kilncode-darwin-*` 即可。Linux 预编译包要求 glibc >= 2.36（Debian 12+、Ubuntu 24.04+、Fedora、Arch 等）以及系统 `libcurl.so.4` / `libcrypto.so.3`。

### 从源码编译

需要 Linux 或 macOS、支持 C++20 的编译器和 CMake 3.25+；Linux 另需 `libcurl`、OpenSSL 和 `nlohmann/json`（下列命令适用于 Ubuntu 24.04 / Debian 12+）：

```sh
sudo apt-get install -y g++ cmake ninja-build libcurl4-openssl-dev libssl-dev nlohmann-json3-dev python3
git clone https://github.com/hewenyu/kilncode.git
cd kilncode
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure --no-tests=error
cmake --install build --prefix "$HOME/.local" --strip
export PATH="$HOME/.local/bin:$PATH"
```

macOS 只需安装 Xcode 命令行工具和 CMake（`brew install cmake ninja`），无需额外安装 OpenSSL 或 `nlohmann-json`：SHA-256 使用系统 CommonCrypto，缺失系统头文件时 CMake 会自动下载已固定摘要的 `nlohmann/json`、FTXUI 和 cpp-httplib。Python 只用于测试和 Python 插件，图形控制台随可执行文件一起编译安装。

## 快速开始

默认使用 `https://2api.i6dc.com` 和 `deepseek-v4.1-flash`。优先读取 `KILNCODE_API_KEY`；仅当通过 `KILNCODE_BASE_URL` / `KILN_BASE_URL` 或 `~/.kilncode/config.json` 显式配置了端点或认证时，未设置 `KILNCODE_API_KEY` 才会回退至 `ANTHROPIC_AUTH_TOKEN`。同时支持手动填写任意 URL、自定义请求头/查询参数以及 Fly.io Sprite Connectors 免密网关，见[认证与模型配置](docs/configuration.md)和[内置配置](config/defaults.json)。

在可信项目目录中运行下列命令（隐藏输入读取密钥，避免进入终端历史）：

```sh
read -rs KILNCODE_API_KEY
export KILNCODE_API_KEY
kilncode models
kilncode --name dev --mode auto
```

**不指定 `--mode` 时默认使用 `full`**，会直接执行模型的写入、Shell 和协作指令。`auto` 对白名单外操作调用独立审核模型，审核拒绝或不可用时再请你裁决。两种模式都使用当前系统用户权限，项目配置与插件必须可信；密钥放在环境变量中，不要写进配置或对话。

在会话里直接输入任务，也可以单次调用：

```sh
kilncode --commander flash-messages --commander-effort high \
  --executor flash --executor-effort low "检查刚才的修改并运行相关测试"
kilncode ls --all
kilncode resume dev
```

### 在终端里操作

首次启动未配置密钥时，按 ↑↓ 选择 `/login`、`/provider` 或 `/model`，按 Enter 打开，Esc 收起。用自己的网关时先选 `/provider`。核对 `/login` 显示的完整请求地址，只在隐藏输入框中粘贴密钥。它只用于当前进程中该配置的指挥官，退出即失效。执行者和审核者仍需配置环境变量。

输入 `/` 即可浏览命令，继续输入会逐字筛选。用 ↑↓ 选择、Tab 补全、Enter 确认、Esc 返回。`/provider` 依次选择提供商、模型和该模型支持的推理强度。`/model` 与 `/effort` 可直接进入相应步骤。底栏显示当前模型、推理强度、工作目录和估算的上下文余量。

在空输入框按 `?`，或编辑时按 Ctrl+G 查看快捷键。关闭后保留草稿。Alt+Enter 换行。支持括号粘贴的终端会把长文本折叠成行数提示，提交时展开原文。

```sh
kilncode --provider flash -m flash --effort high
kilncode -p flash-messages -c model_reasoning_effort=high
```

Ctrl+R 搜索本次输入历史，Enter 取回编辑。Ctrl+W 剪切上一个词，Ctrl+Y 粘回。等待模型回复时可以先写下一条，回到输入框后按 Enter 才发送。Esc 或 Ctrl+C 可中止模型请求，保留下一条草稿。工具运行时用 Ctrl+C 请求中止。

空输入框按 **Ctrl+C** 或 Ctrl+D 退出。有草稿时 Ctrl+C 先清空。也可以单独输入 `/exit`、`/quit`、`exit`、`quit`、`exit()` 或 `quit()`。退出后可按提示运行 `kilncode resume <代号>`。

`/provider` 的新增入口和 `kilncode provider add` 都会保存全局配置。在终端选「保存并使用」可立即切换当前会话。显式限定候选池的项目沿用项目配置。只需提供密钥所在的**环境变量名**。协议与候选池设置见[配置指南](docs/configuration.md)。

## 多兵团协作与并发波次

用三个终端分别启动，`-C` 后的路径换成本机项目目录（多个终端也可共用同一目录）：

```sh
kilncode -C ~/src/ci --name ci --mode auto
kilncode -C ~/src/cd --name cd --mode auto
kilncode -C ~/src/ci --name hub --mode auto
```

在 `hub` 中输入以下指令：前三条只读本机状态、不调用模型，`@ci` 让对方按自己的权限策略处理并回复，`/msg` 留消息（离线时排队）：

```text
/corps --all
/status ci
/status cd
@ci 这轮构建生成的制品名是什么？
/msg cd 等 CI 确认制品名后再发布
```

在任意终端内输入 `/swarm` 即可在当前目录并发派工（默认最多四名执行者）：

```text
/swarm 并行检查构建、测试、文档，分别写入三个报告文件，最后汇总
```

执行者可在波次内互相留言，不能继续派工，任务结束后留下结构化报告与变更账本。

随时可启动仅本机可用的图形控制台：

```sh
kilncode ui
```

打开打印的本机地址（含本次控制凭据，请勿转发），即可查看所有项目、各兵团执行者与文件差异，切换模型和思考档位，处理审批或续接历史兵团。关闭浏览器不会关闭后台兵团。

## 模型档位与插件提炼

`flash` 走 OpenAI Responses，`flash-messages` 走 Anthropic Messages。每个模型只提供自己声明的档位，支持自定义名称、锁定单档或不传推理参数：

```text
/models
/effort commander
/use commander flash-messages max
/effort executor low
/compact
```

切换模型时保留同名档位，否则采用新模型默认档。

从主会话与执行者历史中聚类重复 Shell 命令并生成个人插件：

```sh
kilncode sessions
kilncode stats
kilncode scripts
kilncode context dev --step 2
kilncode candidates
read -r HASH  # 粘贴上一步选中的命令哈希，回车
kilncode forge "$HASH" check_project
```

`forge` 只在 `~/.kilncode/plugins/check_project/` 生成脚本和清单，不自动执行。检查后在运行中的 TUI 输入 `/reload` 生效。详见[插件示例](docs/plugins.md)。

## 冲突处理与回滚

- 用 `kilncode journal dev` 核对当前会话的变更和补丁，`kilncode rollback dev` 撤销最近一轮尚未回滚的修改（也可指定 `dev/wave-01/unit-1` 与轮次号）。文件版本已变化或旧内容无法确认时会拒绝覆盖；撤销中断后可安全重试，只处理未完成路径。
- `kilncode clean dev` 只清理离线会话，不会撤销上一代的文件；重新使用同名代号不会误撤历史改动。
- 若内置编辑报告 `journal pending`，先修复状态目录写入问题，再运行 `kilncode journal --repair --json` 核对磁盘内容并补记已完成修改，避免直接重试。
- 内置编辑写前检查修改时间和 SHA-256；已有文件必须先读。给执行者分配 `files` 会限制其写入精确路径并移除 Shell。同一工作区内依赖扫描记账的 Shell 和可写插件排队执行，内置编辑仍可并行。
- 若编辑报告 `post_file_edit` 失败且 `changed=true`，先核对已保存文件，只处理失败的后置步骤，不要重复写入。
- 上游断流、超时、429 或 5xx 最多尝试五次，失败后保存现场并停机，不自动换模型；用 `kilncode resume dev` 续接，必要时显式指定 `--commander`。
- 会话、补丁和文件快照保存在 `~/.kilncode/workspaces/`，可能含源码、命令与工具输出，分享前先核查。

## 参考文档

| 主题 | 文档 |
| --- | --- |
| 实现边界、存储布局与测试套件 | [实现边界与测试](docs/architecture.md) |
| 模型配置、思考档位、认证与权限 | [模型配置与协议](docs/configuration.md) · [内置配置](config/defaults.json) |
| 本机 UDS 控制接口、事件流与控制台 API | [控制接口](docs/control.md) |
| 编写工具、钩子、预设与提炼插件 | [插件示例](docs/plugins.md) |
| v1 原始需求规格 | [需求原文](docs/requirements.md) |
| 第三方依赖与许可声明 | [第三方声明](THIRD_PARTY.md) |
