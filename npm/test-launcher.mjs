#!/usr/bin/env node
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync } from "node:child_process";
import { chmodSync, copyFileSync, existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, symlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const realBinary = process.argv[2] ? resolve(process.argv[2]) : null;
const platformMap = {
  "darwin-arm64": "kilncode-darwin-arm64",
  "darwin-x64": "kilncode-darwin-amd64",
  "linux-arm64": "kilncode-linux-arm64",
  "linux-x64": "kilncode-linux-amd64",
};
const hostPkg = platformMap[`${process.platform}-${process.arch}`];
assert.ok(hostPkg, `unsupported test host ${process.platform}-${process.arch}`);

const work = mkdtempSync(join(tmpdir(), "kilncode-npm-test-"));
try {
  // The native jobs and npm staging must consume the same version resolver.
  for (const [ref, full, version] of [
    ["v4.0.0", "refs/tags/v4.0.0", "4.0.0"],
    ["v1.2.3-rc.1", "", "1.2.3-rc.1"],
    ["v2-wip", "refs/heads/v2-wip", "1.0.0"],
    ["v1.0", "refs/tags/v1.0", null],
    ["v1.2.3-02", "refs/tags/v1.2.3-02", null],
    ["1.2.3", "refs/tags/1.2.3", null],
  ]) {
    const res = spawnSync(process.execPath, [join(repoRoot, "npm", "release-version.mjs")],
      {env: {...process.env, RELEASE_REF: ref, RELEASE_FULL_REF: full}, encoding: "utf8"});
    assert.equal(res.status, version ? 0 : 1, res.stderr);
    if (version) assert.equal(res.stdout.trim(), version);
    else assert.match(res.stderr, /release tag/);
  }
  const pkgRoot = join(work, "node_modules", "@yuebanlaosiji", "kilncode");
  execFileSync(process.execPath, [join(repoRoot, "npm", "stage-package.mjs"), pkgRoot], {
    env: {
      ...process.env,
      RELEASE_REF: "v1.2.3-rc.1",
      RELEASE_FULL_REF: "refs/tags/v1.2.3-rc.1",
      NPM_SCOPE: "@yuebanlaosiji",
    },
    stdio: "inherit",
  });
  const manifest = JSON.parse(readFileSync(join(pkgRoot, "package.json"), "utf8"));
  assert.equal(manifest.name, "@yuebanlaosiji/kilncode");
  assert.equal(manifest.version, "1.2.3-rc.1");
  assert.match(manifest.bin.kilncode, /^bin\/kilncode(?:\.js)?$/);
  assert.equal(manifest.optionalDependencies[`@yuebanlaosiji/${hostPkg}`], "1.2.3-rc.1");

  // Strict SemVer validation must reject malformed v* tags and bad scopes instead of falling back.
  for (const badEnv of [
    { RELEASE_REF: "v1.2", RELEASE_FULL_REF: "refs/tags/v1.2" },
    { RELEASE_REF: "v1foo", RELEASE_FULL_REF: "refs/tags/v1foo" },
    { RELEASE_REF: "v01.2.3", RELEASE_FULL_REF: "refs/tags/v01.2.3" },
    { RELEASE_REF: "v1.2.3-", RELEASE_FULL_REF: "" },
    { RELEASE_REF: "v1.2.3+meta", RELEASE_FULL_REF: "refs/tags/v1.2.3+meta" },
    { RELEASE_REF: "1.2.3", RELEASE_FULL_REF: "refs/tags/1.2.3" },
    { RELEASE_REF: "v1.2.3", RELEASE_FULL_REF: "refs/tags/v1.2.3", NPM_SCOPE: "bad-scope" },
  ]) {
    const badDir = join(work, "bad-stage");
    const res = spawnSync(
      process.execPath,
      [join(repoRoot, "npm", "stage-package.mjs"), badDir],
      { env: { ...process.env, ...badEnv }, encoding: "utf8" },
    );
    assert.equal(res.status, 1, `expected failure for ${JSON.stringify(badEnv)}`);
    assert.match(res.stderr, /error:/);
  }

  // Non-tag PR/branch refs fall back cleanly to 1.0.0 for dry-run staging.
  const dryDir = join(work, "dry-stage");
  execFileSync(process.execPath, [join(repoRoot, "npm", "stage-package.mjs"), dryDir], {
    env: { ...process.env, RELEASE_REF: "v2-wip", RELEASE_FULL_REF: "refs/heads/v2-wip" },
    stdio: "inherit",
  });
  assert.equal(JSON.parse(readFileSync(join(dryDir, "package.json"), "utf8")).version, "1.0.0");

  // Run the public bin through a symlink, as installed by npm.
  const launcher = join(work, "my kilncode");
  symlinkSync(join(pkgRoot, manifest.bin.kilncode), launcher);
  // Missing platform package must fail cleanly with actionable message.
  const missing = spawnSync(launcher, ["--version"], { encoding: "utf8" });
  assert.equal(missing.status, 1);
  assert.match(missing.stderr, /is not installed/);

  // Install a mock platform package and test args, exit code, and signal forwarding.
  const platDir = join(work, "node_modules", "@yuebanlaosiji", hostPkg);
  mkdirSync(platDir, { recursive: true });
  writeFileSync(
    join(platDir, "package.json"),
    JSON.stringify({ name: `@yuebanlaosiji/${hostPkg}`, version: "1.2.3-rc.1" }),
  );
  const mockBin = join(platDir, "kilncode");
  writeFileSync(
    mockBin,
    `#!/bin/sh
if [ "$1" = "--exit" ]; then
  exit "$2"
fi
if [ "$1" = "--trap-int" ]; then
  trap 'echo caught-int; exit 0' INT
  echo ready
  while :; do sleep 0.05; done
fi
if [ "$1" = "--twice-term" ]; then
  count=0
  trap 'count=$((count + 1)); echo term-$count; if [ "$count" -ge 2 ]; then exit 0; fi' TERM
  echo ready
  while :; do sleep 0.05; done
fi
if [ "$1" = "--die-pipe" ]; then
  kill -PIPE $$
  sleep 1
fi
if [ "$1" = "--die-term" ]; then
  kill -TERM $$
  sleep 1
fi
printf 'args:%s\\n' "$*"
`,
  );
  chmodSync(mockBin, 0o755);

  const echoRes = spawnSync(launcher, ["hello", "world"], { encoding: "utf8" });
  assert.equal(echoRes.status, 0, echoRes.stderr);
  assert.equal(echoRes.stdout.trim(), "args:hello world");

  const exitRes = spawnSync(launcher, ["--exit", "42"], { encoding: "utf8" });
  assert.equal(exitRes.status, 42);

  // Verify non-TTY direct SIGINT to the launcher PID is forwarded to the child.
  await new Promise((resolvePromise, rejectPromise) => {
    const child = spawn(launcher, ["--trap-int"], {
      detached: true,
      stdio: ["ignore", "pipe", "pipe"],
    });
    let out = "";
    let sent = false;
    const timer = setTimeout(() => {
      try {
        process.kill(-child.pid, "SIGKILL");
      } catch {}
      rejectPromise(new Error("timed out waiting for direct SIGINT forwarding"));
    }, 5000);
    child.stdout.on("data", (chunk) => {
      out += chunk.toString();
      if (!sent && out.includes("ready")) {
        sent = true;
        process.kill(child.pid, "SIGINT");
      }
    });
    child.on("exit", (code, signal) => {
      clearTimeout(timer);
      try {
        assert.equal(signal, null);
        assert.equal(code, 0);
        assert.match(out, /caught-int/);
        resolvePromise();
      } catch (err) {
        rejectPromise(err);
      }
    });
  });

  // Verify repeated SIGTERM signals keep forwarding while child is still alive (not blocked by child.killed).
  await new Promise((resolvePromise, rejectPromise) => {
    const child = spawn(launcher, ["--twice-term"], {
      detached: true,
      stdio: ["ignore", "pipe", "pipe"],
    });
    let out = "";
    let stage = 0;
    const timer = setTimeout(() => {
      try {
        process.kill(-child.pid, "SIGKILL");
      } catch {}
      rejectPromise(new Error(`timed out waiting for second SIGTERM (out=${JSON.stringify(out)})`));
    }, 5000);
    child.stdout.on("data", (chunk) => {
      out += chunk.toString();
      if (stage === 0 && out.includes("ready")) {
        stage = 1;
        process.kill(child.pid, "SIGTERM");
      } else if (stage === 1 && out.includes("term-1")) {
        stage = 2;
        process.kill(child.pid, "SIGTERM");
      }
    });
    child.on("exit", (code, signal) => {
      clearTimeout(timer);
      try {
        assert.equal(signal, null);
        assert.equal(code, 0);
        assert.match(out, /term-1/);
        assert.match(out, /term-2/);
        resolvePromise();
      } catch (err) {
        rejectPromise(err);
      }
    });
  });

  // Verify normal signal re-raise propagates SIGTERM to the launcher exit signal.
  const sigTerm = spawnSync(launcher, ["--die-term"], { encoding: "utf8" });
  assert.equal(sigTerm.signal, "SIGTERM", `expected SIGTERM, got status=${sigTerm.status} signal=${sigTerm.signal}`);

  // Verify signal re-raise fallback exits 128+SIGPIPE when the launcher ignores SIGPIPE (Node default).
  const sigFallback = spawnSync(launcher, ["--die-pipe"], { encoding: "utf8" });
  assert.equal(sigFallback.signal, null);
  assert.equal(sigFallback.status, 141, `expected 128+13=141, got status=${sigFallback.status} err=${sigFallback.stderr}`);

  if (realBinary) {
    copyFileSync(realBinary, mockBin);
    chmodSync(mockBin, 0o755);
    const verRes = spawnSync(launcher, ["--version"], { encoding: "utf8" });
    assert.equal(verRes.status, 0, verRes.stderr);
    assert.match(verRes.stdout, /^kilncode \S+/);

    // The release-only staging job receives npm/ without the native test tree.
    if (existsSync(join(repoRoot, "tests", "terminal.py"))) {
      for (const [file, ...cases] of [
        ["terminal.py", "Terminal.test_colored_resize_erases_reflowed_draft_without_padding_spaces",
          "Terminal.test_multiline_cursor_moves_by_display_column_and_survives_resize",
          "Terminal.test_narrow_placeholder_still_explains_slash_commands"],
        ["tui_session.py", "TuiSession.test_interrupt_returns_to_editor_and_next_turn_works"],
        ["terminal_exit.py", "TerminalExit.test_sigint_aborts_unfinished_paste_without_losing_the_prior_draft",
          "TerminalExit.test_foreground_ctrl_c_interrupts_turn_then_exits_and_restores_tty"],
      ]) {
        execFileSync("python3", [join(repoRoot, "tests", file), launcher, ...cases],
          { stdio: "inherit", timeout: 90000 });
      }
    }
  }
  console.log("npm launcher tests passed");
} finally {
  rmSync(work, { recursive: true, force: true });
}
