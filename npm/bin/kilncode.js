#!/usr/bin/env node
"use strict";

const { spawn } = require("node:child_process");
const fs = require("node:fs");
const { createRequire } = require("node:module");
const os = require("node:os");
const path = require("node:path");

const PLATFORM_PACKAGES = {
  "darwin-arm64": "kilncode-darwin-arm64",
  "darwin-x64": "kilncode-darwin-amd64",
  "linux-arm64": "kilncode-linux-arm64",
  "linux-x64": "kilncode-linux-amd64",
};

function readScope() {
  try {
    const pkg = JSON.parse(
      fs.readFileSync(path.join(__dirname, "..", "package.json"), "utf8"),
    );
    if (typeof pkg.name === "string" && pkg.name.startsWith("@")) {
      const slash = pkg.name.indexOf("/");
      if (slash > 1) return pkg.name.slice(0, slash);
    }
  } catch {
    // Fall back to the default scope if package.json is unavailable.
  }
  return "@yuebanlaosiji";
}

function resolveBinary() {
  if (process.env.KILNCODE_BINARY) {
    return process.env.KILNCODE_BINARY;
  }
  const key = `${process.platform}-${process.arch}`;
  const shortName = PLATFORM_PACKAGES[key];
  if (!shortName) {
    const extra =
      process.platform === "win32"
        ? " KilnCode uses POSIX APIs; run it inside WSL on Windows."
        : "";
    console.error(
      `kilncode: unsupported platform ${process.platform}/${process.arch}.${extra}`,
    );
    process.exit(1);
  }
  const scope = readScope();
  const fullName = `${scope}/${shortName}`;
  const req = createRequire(__filename);
  let pkgJsonPath;
  try {
    pkgJsonPath = req.resolve(`${fullName}/package.json`);
  } catch {
    console.error(
      `kilncode: platform package ${fullName} is not installed. Reinstall ${scope}/kilncode without --omit=optional, or download the binary from GitHub Releases.`,
    );
    process.exit(1);
  }
  const binPath = path.join(path.dirname(pkgJsonPath), "kilncode");
  if (!fs.existsSync(binPath)) {
    console.error(`kilncode: native binary missing at ${binPath}`);
    process.exit(1);
  }
  return binPath;
}

function launch() {
  const binPath = resolveBinary();
  let child = null;
  const earlySignals = [];

  const forward = (sig) => () => {
    if (!child) {
      earlySignals.push(sig);
      return;
    }
    if (child.exitCode === null && child.signalCode === null) {
      try {
        child.kill(sig);
      } catch {
        // Child may already have exited.
      }
    }
  };
  const onInt = process.stdin.isTTY ? () => {} : forward("SIGINT");
  const onTerm = forward("SIGTERM");
  const onHup = forward("SIGHUP");
  process.on("SIGINT", onInt);
  process.on("SIGTERM", onTerm);
  process.on("SIGHUP", onHup);

  child = spawn(binPath, process.argv.slice(2), { stdio: "inherit" });

  child.on("error", (err) => {
    console.error(`kilncode: failed to launch ${binPath}: ${err.message}`);
    process.exit(1);
  });

  child.on("exit", (code, signal) => {
    process.off("SIGINT", onInt);
    process.off("SIGTERM", onTerm);
    process.off("SIGHUP", onHup);
    if (signal) {
      const signo = os.constants.signals[signal];
      const fallbackCode = typeof signo === "number" ? 128 + signo : 1;
      try {
        process.kill(process.pid, signal);
      } catch {
        process.exit(fallbackCode);
      }
      setImmediate(() => process.exit(fallbackCode));
      return;
    }
    process.exit(code ?? 1);
  });

  for (const sig of earlySignals) {
    forward(sig)();
  }
  earlySignals.length = 0;
}

module.exports = { resolveBinary, launch };
if (require.main === module) launch();
