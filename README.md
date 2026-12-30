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
- **Two permission modes, commanderless swarm boards, and embedded web views**: Choose `full` or `auto` (whitelist + independent model auditor + first-wins terminal/web approval before acquiring resource leases). Drive multi-repo, zero-history worker waves directly from external agents via `kilncode board` with exclusive single-controller takeover and public read-only boards, launch `kilncode overview` for a strictly read-only global status wall, or run `kilncode ui` for the interactive loopback console.
- **Forge plugins and skills from real history**: Cluster exact and parameterized shell commands (`kilncode candidates`) plus repeated steering notes (`kilncode stats`), generate reviewed tool plugins (`kilncode forge`) or lightweight lazy-loaded skills (`kilncode forge --skill`, `kilncode skills`), and hot-reload with `/reload`.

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

On macOS, Xcode Command Line Tools and CMake (`brew install cmake ninja`) are enough—no Homebrew OpenSSL or `nlohmann-json` needed. SHA-256 uses Apple's system CommonCrypto, and CMake automatically fetches hash-pinned `nlohmann/json`, FTXUI, libyaml and cpp-httplib when system headers are absent. Python is only required for tests and Python plugins; the embedded web UI compiles directly into the binary.

## Quick Start

KilnCode starts with an empty provider list. In a trusted project directory, run `kilncode --name dev --mode auto` and press Enter to set up your first connection. You can reopen the wizard with `/provider`.

1. Enter the provider's base URL. Check the destination before pasting your key into the masked field. For the built-in OpenAI and Anthropic presets, if `OPENAI_API_KEY`, `ANTHROPIC_API_KEY`, or `ANTHROPIC_AUTH_TOKEN` is already set, press Enter to reuse it without writing a plaintext key. The wizard uses the key to request a list of models. If the provider has no model catalog, enter the model ID manually.
2. Choose the main model and reasoning effort. Executors can use the same settings or their own model and effort. KilnCode saves only the models you select.
3. Review the context window for each selected model. The wizard uses the provider’s reported limit or an exact ID match in the bundled models.dev catalog. Choose a preset or enter a custom value for private deployments. Compaction defaults to 80%. You can use the key for this session only. Saving it locally places the key in plaintext in `~/.kilncode/config.yaml` with file mode `0600`.

**Upgrading**

KilnCode leaves the old `config.json` untouched and does not import it. Use the wizard or follow the [YAML configuration guide](docs/configuration.md). Set `KILNCODE_HOME` to use a different state directory.

**Permissions**

The default `full` mode runs commands, file writes and peer instructions directly. In `auto` mode, actions outside the whitelist get a separate review without tools. The review uses the current main model unless you configure `roles.auditor`. If it rejects the action or is unavailable, KilnCode asks for human approval. Both modes run with your OS user privileges.

### Configure from the command line

To keep credentials in the environment, set `TEAM_API_KEY` in your shell and pass its name to `--api-key-env`. Replace the example URL and model ID with your provider's values. The first provider sets the default profile for the commander and executors.

```sh
kilncode provider add team --base-url https://api.example.com/v1 \
  --model team-model --api-key-env TEAM_API_KEY --protocol responses
kilncode models
kilncode run --provider team --model team-model --mode auto "Review recent changes"
```

For Anthropic Messages, use `--protocol messages`. `--model` looks for the exact upstream model ID before trying a local profile name. Use `--provider` to narrow the search or `--profile` to select a specific local profile. If the model supports it, add `--effort high` or `-c model_reasoning_effort=high` for a one-run override.

### Work in the terminal

In a supported terminal, KilnCode fills a separate screen and restores your shell on exit, suspend or background handoff. The startup logo accepts input immediately. Set `REDUCE_MOTION=1` to skip its animation, or `NO_COLOR=1` to use monochrome. Pipes, redirected output and `TERM=dumb` skip the full-screen layout.

Type `/` to open the command list (the 8 most common commands—`/model`, `/provider`, `/effort`, `/rollback`, `/compact`, `/clear`, `/swarm`, and `/help`—stay pinned at the top) and keep typing to filter. Use ↑↓ to select, Tab to complete, Enter to confirm and Esc to go back. The footer shows your model, reasoning effort, directory, estimated context remaining and the last response’s input cache hit rate. A cache value of `--` means no measurement is available for this profile. Narrow terminals show fewer fields.

| Action | Keys and commands |
| --- | --- |
| Clear the view | Ctrl+L hides the transcript while idle. Your draft and the model's context stay intact. |
| Start a new conversation | Send `/clear` or `clear` on its own. Keep the session ID, configuration, files and previous records. Use `/show` for history. `/clean` removes offline session history. |
| Read earlier output | Scroll over the conversation or use PgUp and PgDn. End returns to the latest line. In terminals that support it, hold Shift and drag to select text for copying. |
| Add a model | Open `/provider`, select a connection, refresh the catalog or enter an ID, then set the window and compaction threshold. Confirm one model at a time. |
| Switch models | Open `/model` to choose a role, a locally configured model and an effort. Type several words to match all of them, or scroll over the list. Enter selects the highlighted row. Esc returns to the filtered list from the effort step. |
| Adjust context | Use `/window` to search the configured models, including inactive choices. Roles sharing a profile share its window and compaction threshold. Apply changes to this session or save defaults. |
| Mention files or peers | Type `@` and part of a name. Use ←→ to filter, ↑↓ to select and Tab or Enter to insert. Files insert a relative path. A line starting with `@name instruction` sends work to that peer. |
| Edit a draft | Press `?` on an empty prompt or Ctrl+G while editing for shortcuts. Alt+Enter inserts a line. Long pastes collapse to a line count. Ctrl+R searches history, Ctrl+W cuts a word and Ctrl+Y restores it. |
| Steer or queue while running | Type during a response and press **Enter** to inject immediate mid-turn steering (unexecuted tool calls are intercepted before execution without breaking the log), or press **Tab** to queue a follow-up. Shift+← or Alt+↑ recalls the most recent item. Approval overlays preserve typed-ahead input. Cancellation, failure or a route change pauses automatic sending. |
| Follow parallel work | See the phase, live tool target or sanitized shell tail preview, elapsed time and outstanding count. Each member row separates the assigned file from current activity. Results stay in the transcript. |
| Inspect work | Press **Ctrl+O** or **Ctrl+T** for per-step timing (`TTFB`, thinking, first tool arg, stream total), upstream reasoning summaries (when provided), assignments, recent tools and command output. Scroll with the wheel, arrows or PgUp/PgDn. Esc, Ctrl+O or Ctrl+T returns to your draft. |
| Review delivery | Successful consecutive reads share a line. Commands show duration, available exit codes and the first line of failure output. The summary lists changed files, recognized commander checks and cache hit rate; halted, cancelled or errored turns also print a partial summary, and sending `continue` after a halt preserves tracked edits and checks. Compound commands and worker claims don't count as commander checks. |
| Review `edit_file` approvals | Both terminal and web approval cards show `[删除文件]` (delete) / `[整文件替换]` (replace all) warnings and multi-line diffs (web folds raw JSON and disables whitelisting when locked). |
| Manage a running request | Esc interrupts it. Ctrl+C with an empty prompt opens a menu to cancel, continue in the background or exit. Numbers move the selection. Press Enter to confirm. Queued messages and saved drafts keep the task in the foreground. Ctrl+C with a draft interrupts the request and keeps the draft. |
| Leave an idle session | **Press Ctrl+C twice**, or press Ctrl+D on an empty prompt. With a draft, the first Ctrl+C clears it. Exact lines `/exit`, `/quit`, `exit`, `quit`, `exit()` and `quit()` also exit locally. |

Use `kilncode ls --all` to inspect sessions. Once `dev` is offline, run `kilncode resume dev` to continue. See [terminal controls](docs/control.md) for more.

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

All members of a wave use the executor model and effort you selected at dispatch. Tools and presets cannot override them. Changes apply to the next wave. Executors can message peers within their wave, cannot delegate further, and leave structured reports and file journals when done.

Launch the local-only browser views at any time:

```sh
kilncode overview   # Embedded strictly read-only global status wall (corps + pure swarms)
kilncode ui         # Interactive loopback console for ordinary corps
```

For multi-repo work or external top-level orchestrators (such as Claude Code or Codex) without launching per-repo KilnCode commanders, open commanderless swarm boards and dispatch short-lived zero-history workers directly under KilnCode's CAS, journal, rollback, and concurrency guardrails:

```sh
kilncode board open --repo ~/src/api --repo ~/src/web --task "Sync contract" --json
kilncode board dispatch <session_id> --controller claude --units-json '[{"name":"api","task":"Update schema"}]' --json
kilncode board list --all --json      # Public read-only view (also `/boards --all` and `board_read` in a commander)
kilncode board stop --all --json      # One-command stop and close for all active commanderless swarms
kilncode resume <session_id>          # Reuse existing resume validation without rerunning completed waves
```

Open the printed loopback URL (which contains a per-run token—do not share it) to monitor projects, active waves, and diffs (`kilncode overview` is strictly read-only and rejects all mutations with HTTP 405; `kilncode ui` lets you switch models or reasoning levels, resolve approvals, or resume offline commanders). Closing the browser leaves running commanders untouched.

## Models, Reasoning & Plugins

Use `/models` to inspect candidates for both roles, `/effort commander` to see the main model’s reasoning levels and `/compact` to compact the context manually. Each profile can define its own levels or use provider defaults.

Mine repeated exact or parameterized shell commands, scripts, and steering instructions from commander and executor history and turn them into personal plugins or lazy-loaded skills:

```sh
kilncode sessions
kilncode stats          # includes repeated_shell and repeated_steering
kilncode scripts
kilncode context dev --step 2
kilncode candidates
read -r HASH            # paste a candidate hash from the previous step
kilncode forge "$HASH" check_project
kilncode forge --skill "$HASH" project_workflow
kilncode skills
```

`forge` generates `~/.kilncode/plugins/check_project/` without executing it (conservative `mutates_files: true` default; parameterized `shell_template` scripts quote every argument with `shlex.quote`). `forge --skill` writes `.kilncode/skills/project_workflow.md` (`Trigger` / `Procedure` / `Validation` / `Recovery`) indexed lazily without inflating tool schemas. Review the generated files, then run `/reload` (or `/skills`) inside an active TUI. See [Plugins & Hooks](docs/plugins.md).

## Getting the Most Out of KilnCode

1. **State boundaries and acceptance criteria up front.** Name the target files, what must stay untouched, and the verification command that proves completion.
2. **Let it run, watch pre-write intent, steer with Enter.** On multi-step edits, KilnCode summarizes key decisions in 2–4 lines before emitting large `edit_file` payloads. Press **Enter** mid-turn to redirect cleanly before pending writes execute, and use **Tab** to queue follow-up tasks.
3. **Match reasoning effort to task complexity.** Use lower effort for routine lookups or mechanical edits and higher effort for architecture, debugging, or tricky reviews via `/effort` or `/model`; give `/swarm` executors a dedicated profile when helpful.
4. **Start a clean session between phases.** Once a milestone is verified, run `/clear` (keeps history and files) or start a fresh commander to prevent context rot; use `/compact` mid-milestone when nearing the context window limit.
5. **Compound weekly with `/candidates` and `/forge [--skill]`.** Check `kilncode stats` and `/candidates` regularly: forge deterministic checks into plugins (`/forge` + `/reload`) and recurring workflows into lightweight lazy-loaded skills (`/forge --skill` + `/skills`).

## Recovery & Rollback

- Use `kilncode journal dev` to review diffs and `kilncode rollback dev` (or specify `dev/wave-01/unit-1` and a turn ID) to undo the latest unrolled turn. Rollback refuses to overwrite files whose version changed or whose pre-image cannot be verified; interrupted rollbacks can be safely retried to finish only remaining paths.
- Start a task with `kilncode run "review the diff"`, `kilncode -- "review the diff"`, or a pipe. An unknown command never starts a task. For board-specific usage, try `kilncode board dispatch --help`.
- Use `kilncode clean --all` only to remove all offline history for this workspace. The terminal previews the targets and asks for confirmation. With `--json` or noninteractive input the explicit flag is sufficient.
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
| Model profiles, reasoning levels, auth & permissions | [Configuration & Auth](docs/configuration.md) |
| Local UDS RPC, streaming events & dashboard API | [Control Plane](docs/control.md) |
| Writing tools, hooks, presets & forging plugins | [Plugins & Hooks](docs/plugins.md) |
| Original v1 product specification | [Requirements](docs/requirements.md) |
| Third-party licenses & notices | [Third-Party Notices](THIRD_PARTY.md) |
