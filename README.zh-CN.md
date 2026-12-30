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
- **双权限模式、无指挥官蜂群看板与内置网页视图**：仅保留 `full` 与 `auto`（白名单 + 独立审核模型 + 终端/网页先到先得裁决，审批先于资源租约）。支持通过 `kilncode board` 在多仓库免指挥官直派零历史执行者（单线排他接管 + 公开只读看板），通过 `kilncode overview` 打开内置全局只读态势墙，或用 `kilncode ui` 启动交互式本机控制台。
- **从真实会话提炼插件与技能**：合并主会话与执行者归档聚类精确及参数化命令（`kilncode candidates`）与重复纠偏指令（`kilncode stats`），生成待审查插件（`kilncode forge`）或轻量按需技能（`kilncode forge --skill`、`kilncode skills`），运行中用 `/reload` 热加载。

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

macOS 只需安装 Xcode 命令行工具和 CMake（`brew install cmake ninja`），无需额外安装 OpenSSL 或 `nlohmann-json`：SHA-256 使用系统 CommonCrypto，缺失系统头文件时 CMake 会自动下载已固定摘要的 `nlohmann/json`、FTXUI、libyaml 和 cpp-httplib。Python 只用于测试和 Python 插件，图形控制台随可执行文件一起编译安装。

## 快速开始

KilnCode 首次启动时没有预选的提供商、模型或 API 地址。在可信项目目录中运行 `kilncode --name dev --mode auto`，按 Enter 打开连接向导。也可以随时输入 `/provider`。

1. 填写提供商的 Base URL，核对目标地址后在隐藏输入框中粘贴密钥。对于内置 OpenAI 与 Anthropic 预设，若环境中已存在 `OPENAI_API_KEY`、`ANTHROPIC_API_KEY` 或 `ANTHROPIC_AUTH_TOKEN`，直接回车即可复用而不写入明文密钥。向导会使用该密钥请求模型列表。若上游没有模型目录，可手动输入模型 ID。
2. 选择主力模型和推理强度。执行者可沿用主力设置，也可单独选模型和强度。向导只保存选中的模型。
3. 逐个核对模型的上下文窗口。优先显示服务返回的上限，其次用完整 ID 匹配内置的 models.dev 目录。私有部署可选择预设或手填。自动压缩默认 80%。两个角色使用同一模型时只需设置一次。核对后确认保存。可选择仅本次使用密钥。选择持久保存时，密钥会以明文写入本机的 `~/.kilncode/config.yaml`，文件权限为 `0600`。

**升级提示**　旧版 `config.json` 不会自动导入。请通过向导重新设置，或按[配置指南](docs/configuration.md)编写 YAML。`KILNCODE_HOME` 可指定独立的状态目录。

**权限**　省略 `--mode` 时默认使用 `full`，允许直接执行命令、写文件和处理协作指令。`auto` 对白名单外的操作发起一次独立的无工具审核，默认跟随当前主力模型。可用 `roles.auditor` 单独指定审核模型。审核拒绝或不可用时转交人工裁决。两种模式均使用当前系统用户权限。

### 从命令行配置

如需通过环境变量提供密钥，请在运行前设置 `TEAM_API_KEY`。以下示例中的网关地址和模型 ID 需换成提供商给出的值。`--api-key-env` 接受变量名。首个提供商会为指挥官和执行者设置默认配置。

```sh
kilncode provider add team --base-url https://api.example.com/v1 \
  --model team-model --api-key-env TEAM_API_KEY --protocol responses
kilncode models
kilncode run --provider team --model team-model --mode auto "检查最近的修改"
```

Anthropic Messages 接口使用 `--protocol messages`。`--model` 优先匹配完整上游模型 ID，再查本地配置名。遇到重名时，可用 `--provider` 限定服务，或用 `--profile` 指定本地配置。若上游支持，可用 `--effort high` 或 `-c model_reasoning_effort=high` 覆盖本次推理强度。

### 在终端里操作

支持全屏的终端默认进入独立画面。退出、挂起或转入后台时，原来的命令和输出都会恢复。启动标志出现后即可输入。设置 `REDUCE_MOTION=1` 可关闭启动动效，`NO_COLOR=1` 使用单色显示。管道、重定向或 `TERM=dumb` 环境不启用全屏工作区。

输入 `/` 即可浏览命令（`/model`、`/provider`、`/effort`、`/rollback`、`/compact`、`/clear`、`/swarm`、`/help` 等 8 个高频命令置顶），继续输入可筛选。用 ↑↓ 选择、Tab 补全、Enter 确认、Esc 返回。底栏显示模型、推理强度、目录、估算的上下文余量和最近一次响应的输入缓存命中率。当前配置暂无可用数据时显示「缓存 `--`」。窄屏会精简字段。

| 操作 | 按键或命令 |
| --- | --- |
| 只清屏 | 空闲时按 Ctrl+L，保留草稿和模型上下文。 |
| 开始新对话 | 单独发送 `/clear` 或 `clear`，保留代号、配置、文件和旧记录。`/show` 可查看历史。`/clean` 用于删除离线会话历史。 |
| 回看输出 | 在对话区滚动鼠标滚轮，或用 PgUp、PgDn 翻页。End 回到最新一行。支持原生选取的终端可按住 Shift 拖选文字后复制。 |
| 添加模型 | 在 `/provider` 中选服务，刷新列表后选一个模型，或手填一个 ID。设置窗口和压缩比例，核对后再添加。 |
| 切换模型 | 在 `/model` 中选角色、本地已配置的模型和推理强度。用空格分隔多个词，列表只显示全部匹配的项。滚轮移动高亮，Enter 选择。从强度页按 Esc 返回会保留筛选。 |
| 调整上下文 | `/window` 可筛选任意候选模型，单独调整窗口和压缩比例。两个角色共用配置时只需设置一次。确认时可选仅本次会话或设为默认。 |
| 引用文件或协作者 | 输入 `@` 和名称片段，←→ 切换分类，↑↓ 选择，Tab 或 Enter 插入。文件只插入相对路径。行首的 `@代号 指令` 会发送给对应协作者。 |
| 编辑草稿 | 空行按 `?`，编辑时按 Ctrl+G 看快捷键。Alt+Enter 换行。长粘贴折叠为行数提示。Ctrl+R 查历史，Ctrl+W 剪切上一个词，Ctrl+Y 粘回。 |
| 运行中纠偏或排队 | 回复或工具执行期间输入内容后按 **Enter** 立即注入中途引导（在执行前安全拦截后续未跑调用，不损坏日志），按 **Tab** 排队待发。Shift+← 或 Alt+↑ 取回最近一条。审批浮层会保留此前预输入的按键。中止、失败或切换路由后自动发送会暂停。 |
| 看并行进度 | 底栏显示阶段、实时工具目标或脱敏 Shell 尾行预览、已用时间和等待人数。成员行把负责的文件和当前动作分开，结束后留下结果。 |
| 看执行详情 | 按 **Ctrl+O** 或 **Ctrl+T** 查看单步分项耗时（首字、思考、首工具参数、流式总计）、上游提供的推理摘要、成员分工、近期工具和主力命令输出。用滚轮、方向键或 PgUp/PgDn 翻阅。按 Esc、Ctrl+O 或 Ctrl+T 返回原草稿。 |
| 核对交付 | 连续成功的读取合并显示。命令显示耗时、可用的退出码和失败输出首行。交付区列出变更、能识别的主力验证命令和缓存命中率；停机、取消或异常退出也会打印部分交付与恢复提示，停机后发送「继续」会保留已记录的改动与检查。复合命令和成员报告不计作主力验证。 |
| 审阅 `edit_file` 审批 | 终端与网页审批卡均显示 `[删除文件]`/`[整文件替换]` 警告与多行 diff（网页端折叠原始 JSON，并在不可加白时禁用按钮）。 |
| 管理进行中的请求 | Esc 中止。空输入框按 Ctrl+C 打开任务菜单，可取消、转后台或退出。数字键移动焦点，Enter 确认。已有排队消息或暂存草稿时不能转后台。正在编辑草稿时按 Ctrl+C 中止请求并保留草稿。 |
| 退出空闲会话 | **连按两次 Ctrl+C**，或空行按 Ctrl+D。编辑中第一次 Ctrl+C 清空草稿。也可单独输入 `/exit`、`/quit`、`exit`、`quit`、`exit()` 或 `quit()`。 |

运行 `kilncode ls --all` 查看会话。任务结束后用 `kilncode resume dev` 续接已离线的 `dev`。更多用法见[终端与控制接口](docs/control.md)。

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

同一波全部成员使用派工时你选定的执行模型和推理强度。工具和预设不能改写这两项。中途切换会在下一波生效。执行者可在波次内互相留言，不能继续派工，任务结束后留下结构化报告与变更账本。

随时可启动仅本机可用的内置网页视图：

```sh
kilncode overview   # 内置全局只读态势墙（一屏查看军团/兵团与纯蜂群）
kilncode ui         # 普通兵团交互式本机控制台
```

如需跨多个仓库协同修改，或由外部 Agent（如 Claude Code、Codex）担任总指挥官并调用本地执行模型并发干活，无需逐仓启动 kilncode 指挥官，可直接开启无指挥官蜂群看板并复用全部 CAS、账本回滚与并发止损护栏：

```sh
kilncode board open --repo ~/src/api --repo ~/src/web --task "同步接口契约" --json
kilncode board dispatch <session_id> --controller claude --units-json '[{"name":"api","task":"更新响应字段"}]' --json
kilncode board list --all --json      # 公开只读视图（指挥官终端亦可用 /boards --all 与 board_read）
kilncode board stop --all --json      # 一键停止并关闭所有活跃无指挥官蜂群
kilncode resume <session_id>          # 沿用既有 resume 校验按 session ID 续接，不重跑已完成波次
```

打开打印的本机地址（含本次访问凭据，请勿转发）即可观测所有项目与波次进展（`kilncode overview` 为严格全局只读视图，所有写请求均返回 HTTP 405；`kilncode ui` 可交互切换模型档位、处理审批或续接历史兵团）。关闭浏览器不会关闭后台兵团。

## 模型档位与插件提炼

用 `/models` 查看两种角色的候选配置。`/effort commander` 显示主力模型的可用档位。`/compact` 手动压缩上下文。每个模型可以有独立的档位表，也可以使用上游默认行为。

从主会话与执行者历史中聚类精确或参数化 Shell 命令、重复脚本及重复纠偏指令，并生成个人插件或轻量按需技能：

```sh
kilncode sessions
kilncode stats          # 含 repeated_shell 与 repeated_steering
kilncode scripts
kilncode context dev --step 2
kilncode candidates
read -r HASH            # 粘贴上一步选中的候选哈希，回车
kilncode forge "$HASH" check_project
kilncode forge --skill "$HASH" project_workflow
kilncode skills
```

`forge` 只在 `~/.kilncode/plugins/check_project/` 生成脚本和清单，不自动执行（默认 `mutates_files: true`，参数化 `shell_template` 会对所有参数做 `shlex.quote` 防注入转义）。`forge --skill` 在 `.kilncode/skills/project_workflow.md` 生成极简四段式技能（`Trigger` / `Procedure` / `Validation` / `Recovery`），按需懒加载而不膨胀工具 Schema。检查后在运行中的 TUI 输入 `/reload`（或 `/skills`）生效。详见[插件示例](docs/plugins.md)。

## 如何用好 KilnCode

1. **开场说清边界与验收标准。** 直接说明目标文件、不能改动的范围，以及完成后用哪条命令验证。
2. **放行干活，盯写前交底，运行中用 Enter 纠偏。** 大范围编辑前先看模型给出的 2–4 行关键决策交底；方向偏了直接按 **Enter** 在未执行写入前安全刹车并注入纠偏指令，用 **Tab** 排队下一条任务。
3. **按任务复杂度匹配推理档位。** 查资料和机械修改用低档位，架构设计、复杂排查和审阅切到高档位（`/effort` 或 `/model`）；`/swarm` 派工时可为执行者单独指定配置。
4. **阶段切换开干净新会话防上下文腐烂。** 一个里程碑验证通过后，用 `/clear`（保留记录与文件）或重启新指挥官清零上下文包袱；里程碑中途接近窗口上限再用 `/compact`。
5. **每周用 `/candidates` 与 `/forge [--skill]` 沉淀个人复利飞轮。** 定期看 `kilncode stats` 和 `/candidates`：把确定性检查做成插件（`/forge` + `/reload`），把多步惯例沉淀成按需技能（`/forge --skill` + `/skills`）。

## 冲突处理与回滚

- 用 `kilncode journal dev` 核对当前会话的变更和补丁，`kilncode rollback dev` 撤销最近一轮尚未回滚的修改（也可指定 `dev/wave-01/unit-1` 与轮次号）。文件版本已变化或旧内容无法确认时会拒绝覆盖；撤销中断后可安全重试，只处理未完成路径。
- 执行单次任务用 `kilncode run "检查修改"`、`kilncode -- "检查修改"` 或管道输入。命令拼错不会发送给模型。用 `kilncode board dispatch --help` 查看派工示例。
- `kilncode clean --all` 会清理当前工作区的全部离线历史。交互终端先预览并询问，使用 `--json` 或非交互输入时显式指定 `--all` 即执行。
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
| 模型配置、思考档位、认证与权限 | [模型配置与协议](docs/configuration.md) |
| 本机 UDS 控制接口、事件流与控制台 API | [控制接口](docs/control.md) |
| 编写工具、钩子、预设与提炼插件 | [插件示例](docs/plugins.md) |
| v1 原始需求规格 | [需求原文](docs/requirements.md) |
| 第三方依赖与许可声明 | [第三方声明](THIRD_PARTY.md) |
