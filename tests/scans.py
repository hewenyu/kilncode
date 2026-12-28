"""File attribution for tools that discover their writes by scanning the workspace."""
import fcntl
import json
import os
from pathlib import Path
import unittest

from support import CLI, answer, call, outputs


def locked(path):
    try:
        with path.open() as f:
            fcntl.flock(f, fcntl.LOCK_SH | fcntl.LOCK_NB)
    except BlockingIOError:
        return True
    except FileNotFoundError:
        pass
    return False


class Scans(CLI):
    def check_shell_attribution(self, first, second):
        leases = {"alpha": "build-test", "bravo": "git-write"}

        def respond(body):
            who = body["input"][0]["content"]
            if outputs(body):
                return answer(text=who + " finished")
            command = f"printf {who} > {who}; while [ ! -f ../release-{who} ]; do sleep .02; done"
            return answer(call("shell", {"lease": leases[who], "timeout_sec": 10, "command": command}))

        self.api.respond = respond
        a, b = self.window(first), self.window(second)
        locks = Path(self.rpc(first)["socket"]).parent / "leases"
        a.send(first)
        self.wait(lambda: (self.root / first).exists())
        b.send(second)
        # Both leases are held. If no scan lock serializes the writers, force
        # both writes to land before the first actor takes its final snapshot.
        self.wait(lambda: locked(locks / (leases[second] + ".lock")))
        self.wait(lambda: locked(locks / "scan.lock") or (self.root / second).exists())
        (self.base / ("release-" + first)).touch()
        a.expect(first + " finished")
        (self.base / ("release-" + second)).touch()
        b.expect(second + " finished")
        rows = json.loads(self.cli("journal", "--json").stdout)
        self.cli("rollback", first)
        self.assertCountEqual([(r["actor"], r["path"]) for r in rows], [(first, first), (second, second)])
        self.assertFalse((self.root / first).exists())
        self.assertEqual((self.root / second).read_text(), second)
        self.cli("rollback", second)
        self.assertFalse((self.root / second).exists())

    def test_concurrent_scans_build_test_first(self):
        self.check_shell_attribution("alpha", "bravo")

    def test_concurrent_scans_git_write_first(self):
        self.check_shell_attribution("bravo", "alpha")

    def check_irreversible(self, command, name="job.log"):
        self.sequence(answer(call("shell", {"command": command})), answer(text="done"))
        self.cli("--name", "dev", "change the log")
        self.assertIn("not reversible", self.cli("rollback", "dev", code=1).stderr)
        row, = json.loads(self.cli("journal", "dev", "--json").stdout)
        self.assertEqual(row["path"], name)
        self.assertFalse(row["reversible"])

    def test_oversized_file_shrinking_is_not_a_creation(self):
        path = self.root / "job.log"
        with path.open("wb") as f:
            f.truncate(65 * 1024 * 1024)
        self.check_irreversible("printf tail > job.log")
        self.assertEqual(path.read_text(), "tail")

    def test_unreadable_file_becoming_readable_is_not_a_creation(self):
        path = self.root / "job.log"
        path.write_text("data")
        path.chmod(0o200)
        if os.access(path, os.R_OK):
            self.skipTest("current process can read even write-only files")
        self.check_irreversible("chmod 600 job.log")
        self.assertEqual(path.read_text(), "data")

    def test_reopening_directory_does_not_make_its_contents_new(self):
        folder = self.root / "private"
        folder.mkdir()
        path = folder / "job.log"
        path.write_text("data")
        folder.chmod(0)
        self.addCleanup(folder.chmod, 0o700)
        if os.access(folder, os.R_OK):
            self.skipTest("current process can list inaccessible directories")
        self.check_irreversible("chmod 700 private", "private/job.log")
        self.assertEqual(path.read_text(), "data")

    def test_replacing_symlink_is_not_a_creation(self):
        path = self.root / "job.log"
        path.symlink_to("missing")
        self.check_irreversible("unlink job.log; printf new > job.log")
        self.assertEqual(path.read_text(), "new")

    def test_replacing_empty_directory_is_not_a_creation(self):
        path = self.root / "job.log"
        path.mkdir()
        self.check_irreversible("rmdir job.log; printf new > job.log")
        self.assertEqual(path.read_text(), "new")

    def test_growing_past_scan_limit_is_not_a_deletion(self):
        path = self.root / "job.log"
        path.write_text("old")
        self.check_irreversible("dd if=/dev/zero of=job.log bs=1024 count=1 seek=65536")
        self.assertGreater(path.stat().st_size, 64 * 1024 * 1024)

    def test_oversized_file_changed_without_becoming_readable(self):
        path = self.root / "job.log"
        with path.open("wb") as f:
            f.truncate(65 * 1024 * 1024)
        self.check_irreversible("printf x >> job.log")
        self.assertEqual(path.stat().st_size, 65 * 1024 * 1024 + 1)

    def test_unchanged_oversized_file_does_not_prevent_undoing_new_file(self):
        path = self.root / "job.log"
        with path.open("wb") as f:
            f.truncate(65 * 1024 * 1024)
        self.sequence(answer(call("shell", {"command": "printf new > result"})), answer(text="done"))
        self.cli("--name", "dev", "write result")
        self.cli("rollback", "dev")
        self.assertFalse((self.root / "result").exists())
        self.assertEqual(path.stat().st_size, 65 * 1024 * 1024)

    def test_concurrent_edit_in_vendor_and_env_example(self):
        import threading
        def respond(body):
            prompt = body["input"][0]["content"]
            if prompt == "run sh":
                return (answer(call("shell", {"command": "touch started; while [ ! -f ../release ]; do sleep .02; done"}, "s1"))
                        if not outputs(body) else answer(text="sh done"))
            return (answer(call("edit_file", {"path": "vendor/lib.txt", "new_str": "vendored"}, "v1"),
                           call("edit_file", {"path": ".env.example", "new_str": "KEY=example"}, "v2"))
                    if not outputs(body) else answer(text="ed done"))
        self.api.respond = respond
        sh = self.window("sh")
        sh.send("run sh")
        self.wait(lambda: (self.root / "started").exists())
        errors = []
        def do_edit():
            try:
                self.cli("--name", "ed", "edit vendor")
            except BaseException as exc:
                errors.append(exc)
        t = threading.Thread(target=do_edit)
        t.start()
        t.join(timeout=8)
        self.assertFalse(t.is_alive())
        self.assertEqual(errors, [])
        (self.base / "release").touch()
        sh.expect("sh done")
        rows = json.loads(self.cli("journal", "--json").stdout)
        self.assertFalse(any(r["via"] == "shell" and r["path"] == "vendor/lib.txt" for r in rows))
        self.assertTrue(any(r["via"] == "edit_file" and r["path"] == "vendor/lib.txt" for r in rows))
        self.assertTrue(any(r["via"] == "edit_file" and r["path"] == ".env.example" for r in rows))

    def test_ds_store_ignored_during_shell_scan_and_rollback(self):
        cmd = ("python3 -c 'from pathlib import Path; "
               "Path(\".DS_Store\").write_bytes(b\"\\x00\\x00\\x00\\x01Bud1\"); "
               "Path(\"sub\").mkdir(exist_ok=True); "
               "Path(\"sub/.ds_store\").write_bytes(b\"\\x00\\x01\"); "
               "Path(\"note.txt\").write_text(\"hello\\n\")'")
        self.sequence(answer(call("shell", {"command": cmd})), answer(text="done"))
        self.cli("--name", "mac", "write note and finder metadata")
        rows = json.loads(self.cli("journal", "mac", "--json").stdout)
        self.assertEqual([r["path"] for r in rows], ["note.txt"])
        self.cli("rollback", "mac")
        self.assertFalse((self.root / "note.txt").exists())


if __name__ == "__main__":
    unittest.main()
