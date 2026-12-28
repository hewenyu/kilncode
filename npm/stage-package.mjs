#!/usr/bin/env node
import { chmodSync, copyFileSync, mkdirSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

import { releaseVersion } from "./release-version.mjs";

const outArg = process.argv[2];
if (!outArg) {
  console.error("Usage: node npm/stage-package.mjs <out-dir>");
  process.exit(2);
}

const repoRoot = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const outDir = resolve(outArg);
const scope = (process.env.NPM_SCOPE || "@yuebanlaosiji").trim();
if (!/^@[a-z0-9][a-z0-9._-]*$/.test(scope)) {
  console.error(`error: invalid NPM_SCOPE '${scope}'`);
  process.exit(1);
}
let version;
try {
  version = releaseVersion();
} catch (err) {
  console.error(`error: ${err.message}`);
  process.exit(1);
}

mkdirSync(join(outDir, "bin"), { recursive: true });
for (const name of ["kilncode", "kilncode.js"]) {
  const binDst = join(outDir, "bin", name);
  copyFileSync(join(repoRoot, "npm", "bin", name), binDst);
  chmodSync(binDst, 0o755);
}
copyFileSync(join(repoRoot, "README.md"), join(outDir, "README.md"));
copyFileSync(join(repoRoot, "README.zh-CN.md"), join(outDir, "README.zh-CN.md"));
copyFileSync(join(repoRoot, "THIRD_PARTY.md"), join(outDir, "THIRD_PARTY.md"));

const manifest = {
  name: `${scope}/kilncode`,
  version,
  description: "Terminal coding agent with multi-corps coordination and parallel waves",
  bin: {
    kilncode: "bin/kilncode",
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
