"""Deletion always needs a target, and interactive batch cleanup needs consent."""
import json
import os
from pathlib import Path
import pty
import select
import subprocess
import unittest

from support import BIN, CLI


class CleanScope(CLI):
    def setUp(self):
        super().setUp()
        self.cli("run", "--name", "first", "one")
        self.cli("run", "--name", "second", "two")
        self.space = Path(self.rows()[0]["socket"]).parent.parent

    def test_reject_ambiguous_scope_before_touching_history(self):
        self.window("live")
        files = {path: path.read_bytes() for path in self.space.rglob("*") if path.is_file()}
        for args in (("", "--json"), ("  \t",), (), ("--json",), ("--all", ""),
                     ("first", "--all"), ("--all", "first"), ("first", "second"),
                     ("--", "--all"), ("--all", "--all")):
            with self.subTest(args=args):
                result = self.cli("clean", *args, code=1)
                self.assertIn("--all", result.stderr)
                self.assertEqual(files, {p: p.read_bytes() for p in self.space.rglob("*") if p.is_file()})
        self.assertTrue(self.rpc("live")["online"])

    def test_explicit_scope_is_local_and_offline_only(self):
        self.window("live")
        other = self.base / "other"
        other.mkdir()
        self.cli("run", "--name", "remote", "elsewhere", cwd=other)
        self.assertEqual(json.loads(self.cli("clean", "first", "--json").stdout), {"cleaned": ["first"]})
        self.assertTrue(self.events("second"))
        self.assertEqual(json.loads(self.cli("clean", "--all", "--json").stdout), {"cleaned": ["second"]})
        self.assertEqual([r["corps_id"] for r in self.rows("--all")], ["live", "remote"])
        self.assertEqual(self.cli("clean", "--all").stdout.strip(), "cleaned 0 offline corps")

    def test_json_is_noninteractive_even_with_a_terminal(self):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        result = subprocess.run([BIN, "clean", "--all", "--json"], cwd=self.root, env=self.env,
                                stdin=slave, capture_output=True, timeout=3, check=True)
        self.assertEqual(json.loads(result.stdout), {"cleaned": ["first", "second"]})
        self.assertEqual(result.stderr, b"")

    def confirm(self, response, before_answer=None):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        proc = subprocess.Popen([BIN, "clean", "--all"], cwd=self.root, env=self.env,
                                stdin=slave, stdout=slave, stderr=slave)
        self.addCleanup(proc.wait, timeout=3)
        self.addCleanup(proc.kill)
        preview = b""
        while b"yes" not in preview:
            self.assertTrue(select.select([master], [], [], 2)[0], preview)
            preview += os.read(master, 4096)
        self.assertIn(str(self.root), preview.decode())
        for name in ("first", "second"):
            self.assertIn(name.encode(), preview)
            self.assertTrue((self.space / "sessions" / (name + ".jsonl")).is_file())
        if before_answer:
            before_answer()
        os.write(master, (response + "\n").encode())
        return proc.wait(timeout=3)

    def test_preview_includes_log_without_metadata_and_cancel_defaults_safe(self):
        (self.space / "run" / "first.meta.json").unlink()
        self.assertNotEqual(self.confirm(""), 0)
        self.assertTrue(self.events("first"))
        self.assertTrue(self.events("second"))
        self.assertEqual(self.confirm("yes"), 0)
        self.assertFalse(list((self.space / "sessions").glob("*.jsonl")))

    def test_prompt_does_not_lock_or_consent_to_reused_names(self):
        def replace():
            self.cli("clean", "first", timeout=3)
            self.cli("run", "--name", "first", "new session", timeout=3)

        self.assertNotEqual(self.confirm("yes", replace), 0)
        self.assertTrue(self.events("first"))
        self.assertTrue(self.events("second"))

    def test_slash_command_requires_scope_and_confirmation(self):
        win = self.window("live")
        for command in ("/clean", "/clean first second", "/clean --all first"):
            win.send(command)
            win.expect("用法 /clean")
            self.assertTrue(self.events("first"))
        win.send("/clean --all")
        win.expect("yes")
        win.send("no")
        win.expect("已取消清理")
        self.assertTrue(self.events("second"))
        win.send("/clean --all")
        win.expect("yes")
        win.send("yes")
        win.expect("cleaned 2 offline corps")
        self.assertEqual([r["corps_id"] for r in self.rows()], ["live"])


if __name__ == "__main__":
    unittest.main()
