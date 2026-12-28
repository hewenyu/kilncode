#!/usr/bin/env node
import { chmodSync, copyFileSync, mkdirSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const outArg = process.argv[2];
if (!outArg) {
  console.error("Usage: node npm/stage-package.mjs <out-dir>");
  process.exit(2);
}

const SEMVER_RE =
  /^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-(0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*)(\.(0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*))*)?$/;

function resolveVersion(rawRef, fullRef) {
  if (fullRef.startsWith("refs/tags/")) {
    if (!rawRef.startsWith("v")) {
      throw new Error(`release tag '${rawRef}' must start with 'v'`);
    }
    const candidate = rawRef.slice(1);
    if (!SEMVER_RE.test(candidate)) {
      throw new Error(
        `invalid release tag '${rawRef}' (expected vMAJOR.MINOR.PATCH[-prerelease])`,
      );
    }
    return candidate;
  }
  if (!fullRef && rawRef.startsWith("v")) {
    const candidate = rawRef.slice(1);
    if (!SEMVER_RE.test(candidate)) {
      throw new Error(
        `invalid release tag '${rawRef}' (expected vMAJOR.MINOR.PATCH[-prerelease])`,
      );
    }
    return candidate;
  }
  return "1.0.0";
}

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const outDir = resolve(outArg);
const scope = (process.env.NPM_SCOPE || "@yuebanlaosiji").trim();
if (!/^@[a-z0-9][a-z0-9._-]*$/.test(scope)) {
  console.error(`error: invalid NPM_SCOPE '${scope}'`);
  process.exit(1);
}
const rawRef = process.env.RELEASE_REF || "";
const fullRef = process.env.RELEASE_FULL_REF || "";
let version;
try {
  version = resolveVersion(rawRef, fullRef);
} catch (err) {
  console.error(`error: ${err.message}`);
  process.exit(1);
}

mkdirSync(join(outDir, "bin"), { recursive: true });
const binDst = join(outDir, "bin", "kilncode.js");
copyFileSync(join(repoRoot, "npm", "bin", "kilncode.js"), binDst);
chmodSync(binDst, 0o755);
copyFileSync(join(repoRoot, "README.md"), join(outDir, "README.md"));
copyFileSync(join(repoRoot, "README.zh-CN.md"), join(outDir, "README.zh-CN.md"));
copyFileSync(join(repoRoot, "THIRD_PARTY.md"), join(outDir, "THIRD_PARTY.md"));

const manifest = {
  name: `${scope}/kilncode`,
  version,
  description: "Terminal coding agent with multi-corps coordination and parallel waves",
  bin: {
    kilncode: "bin/kilncode.js",
  },
  engines: {
    node: ">=18",
  },
  os: ["darwin", "linux"],
  cpu: ["arm64", "x64"],
  repository: {
    type: "git",
    url: "git+https://github.com/hewenyu/kilncode.git",
  },
  optionalDependencies: {
    [`${scope}/kilncode-darwin-arm64`]: version,
    [`${scope}/kilncode-darwin-amd64`]: version,
    [`${scope}/kilncode-linux-arm64`]: version,
    [`${scope}/kilncode-linux-amd64`]: version,
  },
};

writeFileSync(join(outDir, "package.json"), JSON.stringify(manifest, null, 2) + "\n", "utf8");
console.log(`staged ${manifest.name}@${version} -> ${outDir}`);
