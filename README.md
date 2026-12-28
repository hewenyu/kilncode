<div align="center">

<img src="docs/assets/kilncode.svg" alt="kilncode" width="207" />

**English** · [简体中文](README.zh-CN.md)

**A C++20 terminal coding agent with multi-corps coordination, in-place parallel waves, and crash-safe rollback.**

[![Latest Release](https://img.shields.io/github/v/release/hewenyu/kilncode?sort=semver&style=flat-square)](https://github.com/hewenyu/kilncode/releases/latest)
[![npm](https://img.shields.io/npm/v/%40yuebanlaosiji%2Fkilncode?style=flat-square)](https://www.npmjs.com/package/@yuebanlaosiji/kilncode)
[![Platforms](https://img.shields.io/badge/Platforms-macOS%20%7C%20Linux%20%7C%20WSL-0969da?style=flat-square)](#installation)

</div>

KilnCode runs one or more independent coding commanders directly in your terminal. Start multiple commanders inside the same repository, or open separate CI and CD projects and inspect or dispatch work from a third terminal—without extra Git worktrees or background daemons.

Let models work with built-in file reading, versioned file editing, and shell tools first. Over time, mine repeated commands from your real session logs and forge them into personal plugins.

## Highlights

- **Multi-corps coordination without inference overhead**: Each commander owns an isolated Unix domain socket, inbox, and session log. Query status across workspaces locally with `/corps --all` and `/status`, or exchange durable messages and instructions via `@corps` and `/msg`.
- **Two-level parallel waves in one directory**: Dispatch parallel one-shot executors (`/swarm` / `spawn_unit`) that collaborate inside a wave without creating extra Git worktrees. Restrict members to exact file paths or leave them unrestricted under CAS version checks.
- **Versioned edits and crash-safe rollback**: Built-in edits require `read_file` first and check nanosecond mtime and SHA-256 under per-path locks. Every managed and scanned change is journaled so `kilncode rollback` can undo a turn or a specific worker safely.
- **Cross-protocol sessions and explicit reasoning levels**: Switch live between OpenAI Responses and Anthropic Messages over one canonical local JSONL log, with per-profile reasoning levels, extensible auth, and Fly.io Sprite Connectors support.
- **Two permission modes and embedded web console**: Choose `full` or `auto` (whitelist + independent model auditor + first-wins terminal/web approval before acquiring resource leases). Run `kilncode ui` for a loopback-only browser dashboard.
- **Forge plugins from real history**: Cluster repeated shell commands across commander and executor archives (`kilncode candidates`), generate reviewed tool plugins (`kilncode forge`), and hot-reload with `/reload`.

## Installation

### Install via npm or npx (Recommended)

Supports **macOS** (Apple Silicon / Intel) and **Linux** (`x86_64` / `arm64`). Requires Node.js 18+. On Windows, run inside WSL.

```sh
npm install -g @yuebanlaosiji/kilncode
kilncode --version
```

Or run directly without a global install:

```sh
npx @yuebanlaosiji/kilncode --help
```

### Install via curl

Download the prebuilt binary for your platform from [GitHub Releases](https://github.com/hewenyu/kilncode/releases/latest) and verify its SHA-256 checksum against `SHA256SUMS`:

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

> **macOS note**: Installing via `npm`, `npx`, or `curl` does not attach browser quarantine attributes, so the binary runs immediately with no Gatekeeper prompt. If you manually download a binary in Safari or Chrome, clear quarantine once with `xattr -d com.apple.quarantine kilncode-darwin-*`. Linux prebuilt binaries target glibc >= 2.36 (Debian 12+, Ubuntu 24.04+, Fedora, Arch) and system `libcurl.so.4` / `libcrypto.so.3`.

### Build from Source

Requires Linux or macOS, a C++20 compiler, and CMake 3.25+. Linux also needs `libcurl`, OpenSSL, and `nlohmann/json` (example for Ubuntu 24.04 / Debian 12+):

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

On macOS, Xcode Command Line Tools and CMake (`brew install cmake ninja`) are enough—no Homebrew OpenSSL or `nlohmann-json` needed. SHA-256 uses Apple's system CommonCrypto, and CMake automatically fetches hash-pinned `nlohmann/json`, FTXUI, and cpp-httplib when system headers are absent. Python is only required for tests and Python plugins; the embedded web UI compiles directly into the binary.

## Quick Start

By default KilnCode uses `https://2api.i6dc.com` and `deepseek-v4.1-flash`. It reads `KILNCODE_API_KEY` first; fallback to `ANTHROPIC_AUTH_TOKEN` applies only when an endpoint or auth config is explicitly set via `KILNCODE_BASE_URL` / `KILN_BASE_URL` or `~/.kilncode/config.json`. Custom endpoints, auth headers/query parameters, and Fly.io Sprite Connectors are documented in [Configuration & Auth](docs/configuration.md) and [defaults.json](config/defaults.json).

Run the following inside a trusted project directory (using hidden input so your key stays out of shell history):

```sh
read -rs KILNCODE_API_KEY
export KILNCODE_API_KEY
kilncode models
kilncode --name dev --mode auto
```

**When `--mode` is omitted, KilnCode defaults to `full`**, executing file writes, shell commands, and peer instructions directly. In `auto` mode, actions outside the whitelist go to an independent auditor model and fall back to interactive approval if rejected or unavailable. Both modes run with your current OS user privileges—only run KilnCode in trusted workspaces and keep credentials in environment variables, never in configs or prompts.

Type tasks directly in the TUI, or invoke one-shot runs from the command line:

```sh
kilncode --commander flash-messages --commander-effort high \
  --executor flash --executor-effort low "Inspect recent edits and run the relevant tests"
kilncode ls --all
kilncode resume dev
```

### Work in the terminal

When the key is missing, choose `/login`, `/provider` or `/model` with ↑↓ and Enter. Esc dismisses the menu. For a custom gateway, start with `/provider`. Check the full destination shown by `/login` before pasting into its masked field. The key applies only to that commander profile until the process exits. Executors and the auditor still use their configured environment variables.

Type `/` to open the command list. Keep typing to filter, move with ↑ and ↓, complete with Tab, confirm with Enter and go back with Esc. Start with `/provider` to choose a provider, model and supported reasoning level. `/model` and `/effort` skip straight to the relevant step. The footer shows your model, effort, working directory and estimated context remaining.

Press `?` on an empty prompt or Ctrl+G while editing to see shortcuts. Alt+Enter adds a line. Long bracketed pastes fold into a line count. Sending expands the original text.

```sh
kilncode --provider flash -m flash --effort high
kilncode -p flash-messages -c model_reasoning_effort=high
```

Press Ctrl+R to search input history and Enter to edit a match. Ctrl+W cuts a word and Ctrl+Y restores it. During a response you can draft the next message. Press Enter after the request ends to send it. Esc or Ctrl+C interrupts the model request and keeps the next draft. During tool execution, Ctrl+C requests cancellation.

On an empty prompt, press **Ctrl+C** or Ctrl+D to exit. With a draft, Ctrl+C clears it first. Exact lines `/exit`, `/quit`, `exit`, `quit`, `exit()` and `quit()` also exit locally. To return later, run the displayed `kilncode resume <name>` command.

The new-provider entry in `/provider` and `kilncode provider add` save a global profile. In the picker, choose “保存并使用” to activate it for this session. Explicit project candidate lists still apply. Supply the environment variable **name** only. [Configuration and provider setup](docs/configuration.md) covers protocols and candidate lists.

## Multi-Corps & Parallel Waves

Launch three terminals pointing at different (or the same) project directories:

```sh
kilncode -C ~/src/ci --name ci --mode auto
kilncode -C ~/src/cd --name cd --mode auto
kilncode -C ~/src/ci --name hub --mode auto
```

In `hub`, the first three commands inspect local state without calling a model, `@ci` asks the peer to handle the instruction under its own permission policy and reply, and `/msg` leaves a note (queued if offline):

```text
/corps --all
/status ci
/status cd
@ci What artifact name did this build produce?
/msg cd Wait for CI to confirm the artifact name before publishing
```

In any terminal, run a parallel wave inside the current workspace (default limit: 4 concurrent executors):

```text
/swarm Check build, tests, and docs in parallel, write three reports, then summarize
```

Executors can message peers within their wave, cannot delegate further, and leave structured reports and file journals when done.

Launch the local-only browser console at any time:

```sh
kilncode ui
```

Open the printed loopback URL (which contains a per-run token—do not share it) to monitor projects, active waves, and diffs, switch models or reasoning levels, resolve approvals, or resume offline commanders. Closing the browser leaves running commanders untouched.

## Models, Reasoning & Plugins

`flash` uses OpenAI Responses and `flash-messages` uses Anthropic Messages. Each profile declares only the reasoning levels supported upstream, including custom labels, locked single-level profiles, or profiles with no reasoning payload:

```text
/models
/effort commander
/use commander flash-messages max
/effort executor low
/compact
```

Switching profiles preserves a matching level ID or selects the target profile's default.

Mine repeated shell commands from commander and executor history and turn them into personal plugins:

```sh
kilncode sessions
kilncode stats
kilncode scripts
kilncode context dev --step 2
kilncode candidates
read -r HASH  # paste a command hash from the previous step
kilncode forge "$HASH" check_project
```

`forge` generates `~/.kilncode/plugins/check_project/` without executing it. Review the generated script, then run `/reload` inside an active TUI. See [Plugins & Hooks](docs/plugins.md).

## Recovery & Rollback

- Use `kilncode journal dev` to review diffs and `kilncode rollback dev` (or specify `dev/wave-01/unit-1` and a turn ID) to undo the latest unrolled turn. Rollback refuses to overwrite files whose version changed or whose pre-image cannot be verified; interrupted rollbacks can be safely retried to finish only remaining paths.
- `kilncode clean dev` removes offline sessions without undoing files. Reusing a corps name never rolls back a prior generation.
- If a managed edit reports `journal pending`, fix state-directory permissions and run `kilncode journal --repair --json` to reconcile disk state against the pending record before retrying.
- Built-in edits verify mtime and SHA-256 before writing. Assigning `files` to an executor restricts writes to those exact paths and removes the shell tool. Scan-tracked shell and writable plugins serialize per workspace while managed edits remain concurrent.
- If `post_file_edit` fails with `changed=true`, inspect the already-saved file and handle only the failed hook step rather than repeating the write.
- Retryable upstream failures (stream drop, timeout, 429, 5xx) attempt up to five times, then halt cleanly without silently switching models. Resume with `kilncode resume dev` (optionally overriding `--commander`).
- Session logs, patches, and file snapshots live under `~/.kilncode/workspaces/` and may contain source code and tool output—review before sharing.

## Documentation

Detailed guides under `docs/` are currently maintained in Chinese:

| Topic | Document |
| --- | --- |
| Implementation boundaries, storage & testing | [Architecture & Testing](docs/architecture.md) |
| Model profiles, reasoning levels, auth & permissions | [Configuration & Auth](docs/configuration.md) · [Built-in Defaults](config/defaults.json) |
| Local UDS RPC, streaming events & dashboard API | [Control Plane](docs/control.md) |
| Writing tools, hooks, presets & forging plugins | [Plugins & Hooks](docs/plugins.md) |
| Original v1 product specification | [Requirements](docs/requirements.md) |
| Third-party licenses & notices | [Third-Party Notices](THIRD_PARTY.md) |
