"""Source-level invariants with no distinct runtime output."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(path):
    return (ROOT / path).read_text(encoding="utf-8")


class Contracts(unittest.TestCase):
    def test_public_bounded_writer_has_a_consumer_or_is_removed(self):
        uses = sum(p.read_text().count("write_all_bounded(")
                   for p in (ROOT / "src").rglob("*.cpp"))
        self.assertNotEqual(uses, 1, "single uncalled implementation")

    def test_routing_and_wave_data_have_one_owner(self):
        options = read("src/core/types.hpp").split("struct Options {", 1)[1].split("};", 1)[0]
        self.assertNotRegex(options, r"\b(commander|executor)(_effort)?\b|\bpermission\b")
        wave = read("src/swarm/wave_scheduler.cpp")
        fields = wave.partition("struct WaveScheduler::WaveContext {")[2].partition("\n};")[0]
        self.assertNotIn("call_id", fields)
        self.assertNotRegex(read("src/protocol/auth.hpp"), r"AuthSpec parse\([^)]*ProtocolKind\)")

    def test_dispatch_checks_the_schema_already_built_for_the_model_step(self):
        # A response can contain many calls. Rebuilding every tool definition for each
        # invocation adds avoidable work to the 260-file LRU regression.
        method = read("src/tools/bootstrap_tools.cpp").split("Result ToolDispatcher::dispatch(", 1)[1]
        self.assertNotIn("schemas()", method.split("\n}", 1)[0])

    def test_scheduler_and_dispatcher_have_no_private_commander_access(self):
        self.assertNotRegex(read("src/corps/commander.hpp"),
                            r"friend\s+(?:class|struct)\s+(?:ToolDispatcher|WaveScheduler)\b")

    def test_only_harness_owns_rollback_operation_id(self):
        # The CLI and TUI pass the target turn. Neither may retag the active tool turn.
        for file, begin, end in (("event/history.cpp", 'cmd == "rollback"', "h.rollback("),
                                 ("corps/control.cpp", 'cmd == "/rollback"', "files_.rollback(")):
            with self.subTest(file=file):
                code = read("src/" + file)
                start = code.index(begin)
                self.assertNotRegex(code[start:code.index(end, start)], r"\.turn_id\s*=")

    def test_release_jobs_share_the_npm_resolver(self):
        workflow = read(".kiln/workflows/release.yml")
        self.assertEqual(workflow.count("node npm/release-version.mjs"), 2)
        self.assertNotIn("SEMVER_RE", workflow)

    def test_documented_retry_unit_accounts_for_gateway_discovery(self):
        doc = read("docs/architecture.md")
        self.assertNotIn("最多发出五次请求", doc)
        self.assertRegex(doc, "五次尝试.*六个 HTTP 请求")

    def test_auth_decision_links_current_default_endpoint_rule(self):
        notes = ".agents/notes/implemented/architecture/"
        auth = read(notes + "2026-12-27-provider-auth-and-connectors.md")
        self.assertIn("2026-12-27-v1-hardening-and-stack-reconciliation.md", auth)
        self.assertRegex(auth, "默认端点.*ANTHROPIC_AUTH_TOKEN")


if __name__ == "__main__":
    unittest.main()
