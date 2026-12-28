import { resolve } from "node:path";
import { fileURLToPath } from "node:url";

const SEMVER_RE =
  /^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-(0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*)(\.(0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*))*)?$/;

export function releaseVersion({RELEASE_REF: ref = "", RELEASE_FULL_REF: full = ""} = process.env) {
  if (!full.startsWith("refs/tags/") && (full || !ref.startsWith("v"))) return "1.0.0";
  if (!ref.startsWith("v")) throw new Error("release tag must start with 'v'");
  const version = ref.slice(1);
  if (!SEMVER_RE.test(version)) {
    throw new Error("invalid release tag (expected vMAJOR.MINOR.PATCH[-prerelease])");
  }
  return version;
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  try {
    console.log(releaseVersion());
  } catch (err) {
    console.error("error:", err.message);
    process.exitCode = 1;
  }
}
