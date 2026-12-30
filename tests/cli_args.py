"""Command parsing must never turn malformed argv into an inference request."""
import unittest
from support import CLI, profiles


class Arguments(CLI):
    def test_unknown_never_runs_or_creates_session(self):
        for args in (("xxxxxx", "git", "status", "PRIVATE"), ("do it PRIVATE",),
                     ("--json", "boadr", "list"), ("boadr", "--help")):
            with self.subTest(args=args):
                p = self.cli(*args, code=1)
                self.assertIn("unknown command", p.stderr)
                self.assertIn("kilncode run", p.stderr)
                self.assertNotIn("PRIVATE", p.stderr + p.stdout)
                if "boadr" in args:
                    self.assertIn("board", p.stderr)
        self.assertEqual([], self.api.requests)
        self.assertEqual("[]", self.cli("sessions", "--json").stdout.strip())

    def test_no_argument_is_ignored(self):
        for cmd in "models plugins sessions stats candidates ui overview".split():
            with self.subTest(cmd=cmd):
                p = self.cli(cmd, "PRIVATE", code=1)
                self.assertIn("no positional", p.stderr)
                self.assertNotIn("PRIVATE", p.stderr)
        for cmd in "scripts show journal context".split():
            with self.subTest(cmd=cmd):
                p = self.cli(cmd, "session", "extra", code=1)
                self.assertIn("at most one", p.stderr)
        self.assertEqual([], self.api.requests)

    def test_explicit_task_and_pipe(self):
        for args, data in [(("run", "read", "it"), ""), (("--", "models"), ""),
                           (("run", "--", "--help"), ""), ((), "from pipe"), (("run",), "pipe")]:
            with self.subTest(args=args):
                self.cli(*args, input=data)
        self.assertEqual(5, len(self.api.requests))
        for args in (("--",), ("run", "  "), ("run", "--")):
            with self.subTest(args=args):
                self.cli(*args, input="ignored", code=1)
        self.assertEqual(5, len(self.api.requests))

    def test_task_help_and_missing_value(self):
        usage = self.cli("run", "--help").stdout
        self.assertIn("kilncode run", usage)
        self.assertNotIn("kilncode board", usage)
        self.assertIn("missing value", self.cli("run", "--model", "--json", code=1).stderr)
        self.assertEqual([], self.api.requests)

    def test_swarm_headless_and_duplicate_options_rejected_while_config_repeats(self):
        for args in (("swarm", "--headless", "goal"), ("swarm", "--headless")):
            with self.subTest(args=args):
                err = self.cli(*args, code=1).stderr
                self.assertIn("--headless requires run or resume", err)
        for args in (
            ("run", "--mode", "full", "--mode", "auto", "hi"),
            ("status", "--all", "--all"),
            ("run", "--max-steps", "1", "--max-steps", "2", "hi"),
        ):
            with self.subTest(args=args):
                err = self.cli(*args, code=1).stderr
                self.assertIn("duplicate option", err)
        # Repeatable -c / --config overrides must remain accepted.
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.cli("run", "-c", "model=pair", "-c", "model_reasoning_effort=high", "ok")
        self.assertEqual(len(self.api.requests), 1)


if __name__ == "__main__":
    unittest.main()
