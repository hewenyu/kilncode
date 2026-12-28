#!/usr/bin/env node
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync } from "node:child_process";
import { chmodSync, copyFileSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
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
  const pkgRoot = join(work, "node_modules", "@yuebanlaosiji", "kilncode");
  execFileSync(process.execPath, [join(repoRoot, "npm", "stage-package.mjs"), pkgRoot], {
    env: { ...process.env, RELEASE_REF: "v1.2.3", NPM_SCOPE: "@yuebanlaosiji" },
    stdio: "inherit",
  });
  const manifest = JSON.parse(readFileSync(join(pkgRoot, "package.json"), "utf8"));
  assert.equal(manifest.name, "@yuebanlaosiji/kilncode");
  assert.equal(manifest.version, "1.2.3");
  assert.equal(manifest.bin.kilncode, "bin/kilncode.js");
  assert.equal(manifest.optionalDependencies[`@yuebanlaosiji/${hostPkg}`], "1.2.3");

  const launcher = join(pkgRoot, "bin", "kilncode.js");
  // Missing platform package must fail cleanly with actionable message.
  const missing = spawnSync(process.execPath, [launcher, "--version"], { encoding: "utf8" });
  assert.equal(missing.status, 1);
  assert.match(missing.stderr, /is not installed/);

  // Install a mock platform package and test args, exit code, and SIGINT survival.
  const platDir = join(work, "node_modules", "@yuebanlaosiji", hostPkg);
  mkdirSync(platDir, { recursive: true });
  writeFileSync(
    join(platDir, "package.json"),
    JSON.stringify({ name: `@yuebanlaosiji/${hostPkg}`, version: "1.2.3" }),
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
printf 'args:%s\\n' "$*"
`,
  );
  chmodSync(mockBin, 0o755);

  const echoRes = spawnSync(process.execPath, [launcher, "hello", "world"], { encoding: "utf8" });
  assert.equal(echoRes.status, 0, echoRes.stderr);
  assert.equal(echoRes.stdout.trim(), "args:hello world");

  const exitRes = spawnSync(process.execPath, [launcher, "--exit", "42"], { encoding: "utf8" });
  assert.equal(exitRes.status, 42);

  // Verify Node launcher ignores SIGINT so child process can handle Ctrl+C cleanly.
  await new Promise((resolvePromise, rejectPromise) => {
    const child = spawn(process.execPath, [launcher, "--trap-int"], {
      detached: true,
      stdio: ["ignore", "pipe", "pipe"],
    });
    let out = "";
    let sent = false;
    const timer = setTimeout(() => {
      try {
        process.kill(-child.pid, "SIGKILL");
      } catch {}
      rejectPromise(new Error("timed out waiting for SIGINT handling"));
    }, 5000);
    child.stdout.on("data", (chunk) => {
      out += chunk.toString();
      if (!sent && out.includes("ready")) {
        sent = true;
        process.kill(-child.pid, "SIGINT");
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

  if (realBinary) {
    copyFileSync(realBinary, mockBin);
    chmodSync(mockBin, 0o755);
    const verRes = spawnSync(process.execPath, [launcher, "--version"], { encoding: "utf8" });
    assert.equal(verRes.status, 0, verRes.stderr);
    assert.match(verRes.stdout, /^kilncode \S+/);
  }
  console.log("npm launcher tests passed");
} finally {
  rmSync(work, { recursive: true, force: true });
}
