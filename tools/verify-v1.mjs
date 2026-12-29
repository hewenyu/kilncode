// The pre-release CLI contract was retired. Give the v1 ledger its own Git path
// without changing anything in the pinned dsh-osc checkout or its history checks.
import { spawnSync } from 'node:child_process'
import { createHash } from 'node:crypto'
import { readFileSync } from 'node:fs'

const file = new URL('../../dsh-osc/skills/acceptance-gate/scripts/verify-acceptance.mjs', import.meta.url)
const source = readFileSync(file, 'utf8')
const digest = createHash('sha256').update(source).digest('hex')
if (digest !== '1926cefa5ae469d680a463c1a9c68ac88f3979351d5be7bc85eb08e601bb3cff') {
  throw Error('Use the reviewed dsh-osc revision from .kiln/workflows/ci.yml')
}
const original = "const PROJECT = '.github/acceptance.json'"
const versioned = "const PROJECT = '.github/acceptance-v1.json'"
if (!source.includes(original)) throw Error('Cannot select the v1 project ledger')
if (process.argv.length !== 3) throw Error('Usage: node tools/verify-v1.mjs <base-commit>')
// A regression command can run an entire CTest suite. Match CTest's 120 s ceiling on all platforms.
const timeout = '120000'
const result = spawnSync(process.execPath, [
  '--input-type=module', '-', '--project', '--base', process.argv[2], '--timeout-ms', timeout, '--json',
], { input: source.replace(original, versioned), stdio: ['pipe', 'pipe', 'inherit'] })
if (result.error) throw result.error
process.stdout.write(result.stdout)
// Kiln shows only the tail of a failed job. Keep the JSON contract on stdout.
if (result.status && result.stdout.length) {
  for (const failure of JSON.parse(result.stdout).failures) {
    console.error(`v1 failed [${failure.id}] ${failure.detail}`)
  }
}
process.exitCode = result.status ?? 1
