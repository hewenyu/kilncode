"""Exercise board command parsing before discovery, writes, or model calls."""
import json
import unittest

from support import CLI


class BoardCLI(CLI):
    def setUp(self):
        super().setUp()
        self.env["HOME"] = str(self.base)

    def test_help_is_specific_and_read_only(self):
        overview = self.cli("board", "--help").stdout
        for command, flag in (
            ("open", "--repo"), ("takeover", "--controller"), ("dispatch", "--units-file"),
            ("complete", "--token"), ("approve", "--note"), ("list", "--all"),
            ("read", "--limit"), ("stop", "--all"), ("close", "--all"), ("resume", "--task"),
        ):
            with self.subTest(command=command):
                self.assertIn(command, overview)
                help_text = self.cli("board", command, "--help").stdout
                self.assertIn("kilncode board " + command, help_text)
                self.assertIn(flag, help_text)
                self.assertNotIn("kilncode provider add", help_text)
        self.assertIn("--units-json", self.cli("board", "dispatch", "-h").stdout)
        self.assertFalse((self.home / "workspaces").exists())
        self.assertEqual(self.api.requests, [])

    def test_ignored_options_are_errors_even_when_equal_to_defaults(self):
        for command, flag, *values in (
            (["open"], "--unit", '{"task":"do not run"}'),
            (["open"], "--limit", "20"),
            (["list"], "--repo", str(self.root)),
            (["list"], "--mode", "full"),
            (["list"], "--max-concurrent-units", "2"),
            (["list"], "--executor-effort", "high"),
            (["read", "missing"], "--all"),
            (["read", "missing"], "--executor", "flash"),
            (["takeover", "missing", "--controller", "op"], "--token", "private-token"),
            (["complete", "missing", "--controller", "op", "--token", "private-token"], "--note", "x"),
            (["dispatch", "missing", "--controller", "op", "--unit", "{}"], "--name", "other"),
            (["approve", "missing", "req", "reject"], "--keep-open"),
            (["approve", "missing", "req", "--show"], "--note", "ignored"),
            (["approve", "missing", "req", "reject"], "--show"),
            (["list"], "--show"),
            (["resume", "missing"], "--approval-timeout", "60"),
            (["close", "missing"], "--controller", "op"),
            (["stop", "missing"], "--task", "x"),
        ):
            with self.subTest(command=command[0], flag=flag):
                error = self.cli("board", *command, flag, *values, code=1).stderr
                self.assertIn(flag, error)
                self.assertNotIn("private-token", error)
        self.assertFalse((self.home / "workspaces").exists())
        self.assertEqual(self.api.requests, [])

    def test_invalid_scope_cannot_close_any_board(self):
        other = self.base / "other"
        other.mkdir()
        self.cli("board", "open", "--repo", str(self.root), "--repo", str(other))
        before = self.cli("board", "list", "--all", "--json").stdout
        self.assertEqual(len(json.loads(before)["boards"]), 2)
        for args in (("stop", "--all", "--repo", str(self.root)),
                     ("close", "--all", "--name", "other"),
                     ("stop", "--all", "-C", str(other)),
                     ("stop", "--all", "other")):
            with self.subTest(args=args):
                self.cli("board", *args, code=1)
                self.assertEqual(self.cli("board", "list", "--all", "--json").stdout, before)

    def test_conflicts_and_missing_arguments_fail_before_lookup(self):
        for command, expected in (
            (["dispatch", "missing", "--unit", "{}"], "--controller"),
            (["dispatch", "missing", "--controller", "op"], "--unit"),
            (["dispatch", "missing", "--controller", "op", "--unit", "{}", "--units-file", "-"],
             "--units-file"),
            (["complete", "missing", "--controller", "op"], "--token"),
            (["takeover", "missing"], "--controller"),
            (["open", "-C", str(self.root), "--repo", str(self.root)], "--repo"),
            (["open", "--mode", "auto", "--mode", "full"], "--mode"),
            (["open", "--task", "--json"], "--task"),
            (["dispatch", "missing", "--controller", "op", "--units-json", "[]",
              "--units-json", "[]"], "--units-json"),
            (["read", "one", "two"], "board read"),
            (["resume"], "board resume"),
        ):
            with self.subTest(command=command):
                error = self.cli("board", *command, code=1).stderr
                self.assertIn(expected, error)
                self.assertNotIn("unknown swarm board", error)
        self.assertFalse((self.home / "workspaces").exists())

    def test_token_cannot_start_a_new_lease(self):
        self.cli("board", "open", "--name", "fresh")
        error = self.cli("board", "dispatch", "fresh", "--controller", "op", "--token",
                         "stale-token", "--unit", '{"task":"do not run"}', code=1).stderr
        self.assertIn("--token", error)
        self.assertNotIn("stale-token", error)
        self.assertEqual(self.api.requests, [])
        self.assertEqual(json.loads(self.cli("board", "read", "fresh", "--json").stdout)["state"],
                         "open")

    def test_repeated_units_and_report_limits(self):
        self.cli("-C", str(self.root), "board", "open", "--name", "batch",
                 "--mode", "full", "--max-concurrent-units", "2")
        wave = self.cli("board", "dispatch", "batch", "--controller", "op",
                        "--unit", '{"name":"a","task":"first"}',
                        "--unit", '{"name":"b","task":"second"}', "--json")
        self.assertEqual(json.loads(wave.stdout)["completed_workers"], 2)
        view = self.cli("board", "read", "batch", "--limit", "1", "--json")
        self.assertEqual(len(json.loads(view.stdout)["reports"]), 1)


if __name__ == "__main__":
    unittest.main()
