# <img src="docs/assets/kilncode.svg" alt="kilncode" width="207">

用 C++20 写的终端编程助手。你可以在一个项目里同时启动几个兵团，也可以分别打开 CI、CD 项目，再用第三个终端查看进展、分派任务。每个指挥官都有自己的上下文，可以在原目录并发派出一次性执行者。

先让模型用读文件、改文件和 Shell 做事。使用一段时间后，从真实会话里找反复出现的命令，把值得保留的流程生成插件。

## 安装

### 通过 npm 安装（推荐）

支持 macOS（Apple Silicon / Intel）和 Linux（x86_64 / arm64），需要 Node.js 18+：

```sh
npm install -g @yuebanlaosiji/kilncode
kilncode --version
```

也可以免安装直接运行：

```sh
npx @yuebanlaosiji/kilncode --help
```

### 下载预编译二进制

从 [GitHub Releases](https://github.com/hewenyu/kilncode/releases/latest) 下载对应平台的单文件二进制（`kilncode-darwin-arm64`、`kilncode-darwin-amd64`、`kilncode-linux-arm64`、`kilncode-linux-amd64`），核对 `SHA256SUMS` 后赋予执行权限：

```sh
chmod +x kilncode-darwin-arm64
mv kilncode-darwin-arm64 "$HOME/.local/bin/kilncode"
```

### 从源码编译

需要 Linux 或 macOS、支持 C++20 的编译器和 CMake 3.25+；Linux 另需 libcurl、OpenSSL 和 nlohmann/json。下列命令适用于 Ubuntu 24.04 或 Debian 12+。

```sh
sudo apt-get install -y g++ cmake ninja-build libcurl4-openssl-dev libssl-dev nlohmann-json3-dev python3
git clone https://github.com/hewenyu/kilncode.git
cd kilncode
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$HOME/.local" --strip
export PATH="$HOME/.local/bin:$PATH"
```

macOS 只需安装 Xcode 命令行工具和 CMake（`brew install cmake ninja`），无需额外安装 OpenSSL 或 nlohmann/json：SHA-256 使用系统 CommonCrypto，缺失系统头文件时 CMake 会自动下载已固定摘要的 nlohmann/json、FTXUI 和 cpp-httplib。Python 只用于测试和 Python 插件，图形控制台随可执行文件一起安装。

## 第一次使用

默认使用 `https://2api.i6dc.com` 和 `deepseek-v4.1-flash`。优先读取 `KILNCODE_API_KEY`，未设置时自动回退至 `ANTHROPIC_AUTH_TOKEN`（地址也兼容 `KILN_BASE_URL`）。同时支持手动填写任意 URL/API Key/自定义请求头，以及 Fly.io Sprite Connectors 免密网关，见[认证与模型配置](docs/configuration.md)。在可信项目目录里运行下列命令。用隐藏输入读取密钥，避免它进入终端命令历史。

```sh
read -rs KILNCODE_API_KEY
export KILNCODE_API_KEY
kilncode models
kilncode --name dev --mode auto
```

**不指定权限时默认使用 `full`。** 这会直接执行模型的写入、Shell 和协作指令。`auto` 对白名单外操作调用独立审核模型，审核拒绝或不可用时再请你裁决。两种模式都使用当前系统用户权限，项目配置与插件必须可信。密钥放在环境变量中，别把密钥写进配置或对话。

在会话里直接输入任务，例如“读一下构建配置，定位第一个失败测试，修复后重新跑”。也可以单次调用。

```sh
kilncode --commander flash-messages --commander-effort high \
  --executor flash --executor-effort low "检查刚才的修改并运行相关测试"
kilncode ls --all
kilncode resume dev
```

### 两层协作

用三个终端分别启动。`-C` 后的路径换成本机项目目录。多个终端也能使用同一目录。

```sh
kilncode -C ~/src/ci --name ci --mode auto
kilncode -C ~/src/cd --name cd --mode auto
kilncode -C ~/src/ci --name hub --mode auto
```

在 `hub` 中输入以下指令。前三条只读本机状态，不调用模型。`@ci` 会让对方按自己的权限模式处理并回复。`/msg` 只留消息，离线时会排队。

```text
/corps --all
/status ci
/status cd
@ci 这轮构建生成的制品名是什么？
/msg cd 等 CI 确认制品名后再发布
```

在任意一个终端内输入 `/swarm 并行检查构建、测试、文档，分别写入三个报告文件，最后汇总`。指挥官可在同一波里派出多名执行者，默认最多四名。执行者可在这一波内互相留言，不能继续派工。任务结束后只留下归档与变更账本。

```sh
kilncode ui
```

打开该命令打印的本机地址，即可查看所有项目、各兵团的执行者与文件变更，切换模型和思考档位，处理审批或续接历史兵团。地址带有本次控制凭据，请勿转发。关闭浏览器不会关闭后台兵团。

### 模型与思考等级

`flash` 走 OpenAI Responses，`flash-messages` 走 Anthropic Messages。它们是同一模型的两个独立配置。每个模型只提供自己声明的档位，支持自定义名称、锁定单档或完全不传推理参数。

```text
/models
/effort commander
/use commander flash-messages max
/effort executor low
/compact
```

切换模型时保留同名档位，否则采用新模型默认档。无档位时清空选择。可用等级以配置表为准。参见[模型配置与协议](docs/configuration.md)和[内置配置](config/defaults.json)。

### 从会话生成工具

```sh
kilncode sessions
kilncode stats
kilncode scripts
kilncode context dev --step 2
kilncode candidates
read -r HASH  # 粘贴上一步选中的命令哈希，回车
kilncode forge "$HASH" check_project
```

`candidates` 合并当前项目的主会话和执行者归档，按完整命令分组，列出重复出现的命令。`forge` 只生成脚本和清单，不执行。检查 `~/.kilncode/plugins/check_project/` 后，在运行中的 TUI 输入 `/reload`。详见[插件示例](docs/plugins.md)。

### 遇到冲突或中断

- 用 `kilncode journal dev` 核对当前会话的变更和补丁。`kilncode rollback dev` 撤销最近一轮尚未回滚的修改，也可以指定 `dev/wave-01/unit-1` 与轮次号。文件版本已变化、旧内容无法确认时会拒绝覆盖。若撤销中断，排除错误后按提示重试该轮，只处理未完成的文件。净改动为零的轮次显示撤销 0 个文件，下次默认回滚会继续向前。
- `kilncode clean dev` 只清理离线会话。重新使用 `dev` 不会撤销上一代的文件。用 `kilncode journal --json` 查看项目历史。旧版未标记会话的记录仅供查阅，续接后的新修改可以回滚。
- 若内置编辑报告 `journal pending`，先修复状态目录的写入问题，再运行 `kilncode journal --json`。程序会核对磁盘内容并补记已完成的修改。若文件又被改动，保留现场并手动核对，避免直接重试。
- 内置编辑工具写前检查修改时间和 SHA-256。已有文件必须先读。给执行者分配具体的 `files` 后会限制其写入路径并移除 Shell。同一工作区内依靠扫描记账的 Shell 和可写插件会排队执行，内置编辑仍可并行。外部编辑器仍可能造成逻辑冲突，建议给并行修改划分文件并由指挥官复查。
- 若编辑报告 `post_file_edit` 失败且 `changed=true`，先核对已经保存的文件，只处理失败的后置步骤。不要直接重复写入。
- 上游断流、超时、429 或 5xx 最多尝试五次。指挥官失败后会保存现场并停机，不自动换模型。用 `kilncode resume dev` 续接，必要时显式指定 `--commander`。
- 会话、补丁和文件快照保存在 `~/.kilncode/workspaces/`，可能含你的源码、命令和工具输出。分享前先检查内容。

更多细节见[实现边界与测试](docs/architecture.md)、[控制接口](docs/control.md)、[需求原文](docs/requirements.md)和[第三方声明](THIRD_PARTY.md)。
