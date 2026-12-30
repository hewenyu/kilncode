"""Source-level invariants with no distinct runtime output."""
from pathlib import Path
import re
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
        self.assertNotRegex(read("src/core/auth_spec.hpp"), r"AuthSpec parse\([^)]*ProtocolKind\)")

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
        for file, begin, end in (("ops/history.cpp", 'cmd == "rollback"', "h.rollback("),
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

    def test_overview_server_and_ui_are_strictly_readonly(self):
        server = read("src/web/overview_server.cpp")
        overview_fn = server.split("int web_overview(", 1)[1]
        for verb in (".Post(", ".Put(", ".Patch(", ".Delete("):
            self.assertNotIn(verb, overview_fn)
        self.assertIn('req.method != "GET" && req.method != "HEAD"', overview_fn)
        self.assertIn('"Allow", "GET, HEAD"', overview_fn)
        self.assertIn("405", overview_fn)
        snapshot_fn = server.split("Json build_overview_snapshot(", 1)[1].split("bool stream_overview_events(", 1)[0]
        self.assertIn("discover(cfg.paths, true, /*reap=*/false, &omitted)", snapshot_fn)
        self.assertIn("discover_swarms(cfg.paths, true, /*reap=*/false, &omitted)", snapshot_fn)
        html = read("ui/overview.html").lower()
        for forbidden in ("<form", "<textarea", "<select"):
            self.assertNotIn(forbidden, html)
        overview_js_files = sorted((ROOT / "ui").glob("overview*.js"))
        self.assertTrue(overview_js_files, "expected ui/overview*.js files")
        for js_path in overview_js_files:
            with self.subTest(file=js_path.name):
                self.assertNotIn("innerHTML", js_path.read_text(encoding="utf-8"))

    def test_board_read_is_commander_only_and_swarm_public_views_hide_secrets(self):
        tools = read("src/tools/bootstrap_tools.cpp")
        schemas_body = tools.split("Json ToolDispatcher::schemas()", 1)[1].split("std::string ToolDispatcher::instructions()", 1)[0]
        unit_branch, commander_branch = schemas_body.split("} else {", 1)
        self.assertNotIn('"board_read"', unit_branch)
        self.assertIn('"board_read"', commander_branch)
        self.assertIn('"board_read"', read("src/plugin/registry.cpp"))
        self.assertIn('"board_read"', read("config/defaults.json"))

        board = read("src/swarm/swarm_board_store.cpp")
        sanitize_fn = board.split("Json sanitize_swarm_public(", 1)[1].split("return out;", 1)[0]
        out_block = sanitize_fn.split("Json out = {", 1)[1]
        for private_key in ('"lease_token_hash"', '"socket"', '"pid"', '"provider_opaque"'):
            self.assertNotIn(private_key, out_block)

        uds = read("src/ipc/uds.cpp")
        discover_fn = uds.split("Json discover(", 1)[1].split("Json find_corps(", 1)[0]
        self.assertNotIn('"swarms"', discover_fn)

    def test_module_dependency_boundaries(self):
        # Strict 8-layer acyclic module dependency DAG (downward #include edges only).
        allowed = {
            "core": set(),
            "ipc": {"core"},
            "protocol": {"core"},
            "harness": {"core"},
            "event": {"core", "protocol"},
            "plugin": {"core", "harness"},
            "tui": {"core"},
            "security": {"core", "ipc", "protocol", "harness", "event", "plugin"},
            "ops": {"core", "ipc", "harness", "event", "plugin"},
            "swarm": {"core", "ipc", "harness", "event", "plugin", "security"},
            "tools": {"core", "ipc", "harness", "event", "plugin", "swarm"},
            "corps": {"core", "ipc", "protocol", "harness", "event", "plugin", "tui", "security", "ops", "swarm", "tools"},
            "web": {"core", "ipc", "harness", "event", "swarm"},
        }
        # Verify the allowlist itself is strictly acyclic.
        visiting, visited = set(), set()
        def dfs(mod):
            visiting.add(mod)
            for dep in allowed[mod]:
                self.assertIn(dep, allowed, f"unknown layer dependency {mod} -> {dep}")
                self.assertNotIn(dep, visiting, f"cycle in module DAG involving {mod} -> {dep}")
                if dep not in visited:
                    dfs(dep)
            visiting.remove(mod)
            visited.add(mod)
        for mod in allowed:
            if mod not in visited:
                dfs(mod)

        include_re = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.MULTILINE)
        src_root = ROOT / "src"
        violations = []
        for path in sorted(src_root.rglob("*")):
            if not path.is_file() or path.suffix not in (".hpp", ".cpp"):
                continue
            rel = path.relative_to(src_root)
            if len(rel.parts) < 2:
                continue  # Top-level CLI entry point (src/main.cpp) may include any layer.
            mod = rel.parts[0]
            if mod not in allowed:
                violations.append(f"src/{rel}: undeclared module directory '{mod}'")
                continue
            text = path.read_text(encoding="utf-8")
            for inc in include_re.findall(text):
                if "/" not in inc:
                    continue  # Generated headers like "assets.hpp".
                target_mod = inc.split("/", 1)[0]
                if target_mod == mod:
                    continue
                if target_mod not in allowed[mod]:
                    violations.append(f"src/{rel}: forbidden include \"{inc}\" ({mod} -> {target_mod})")
        self.assertEqual(violations, [], "Module dependency boundary violations:\n" + "\n".join(violations))

    def test_single_file_line_limit(self):
        limit = 1000
        offenders = []
        for root_dir in ("src", "ui", "tests"):
            for path in sorted((ROOT / root_dir).rglob("*")):
                if not path.is_file():
                    continue
                if "__pycache__" in path.parts or path.suffix in (".pyc", ".pyo") or path.name == ".DS_Store":
                    continue
                line_count = len(path.read_text(encoding="utf-8").splitlines())
                if line_count > limit:
                    offenders.append(f"{path.relative_to(ROOT)}: {line_count} lines (limit {limit})")
        self.assertEqual(offenders, [], "Files exceeding 1000-line limit:\n" + "\n".join(offenders))


if __name__ == "__main__":
    unittest.main()
