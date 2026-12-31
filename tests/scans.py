"""File attribution for tools that discover their writes by scanning the workspace."""
import fcntl
import hashlib
import signal
import subprocess
import json
import os
from pathlib import Path
import unittest

from support import BIN, CLI, answer, call, outputs, wire_user_prompts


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
            who = wire_user_prompts(body)[0]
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
        self.cli("run", "--name", "dev", "change the log")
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
        self.cli("run", "--name", "dev", "write result")
        self.cli("rollback", "dev")
        self.assertFalse((self.root / "result").exists())
        self.assertEqual(path.stat().st_size, 65 * 1024 * 1024)

    def test_concurrent_edit_in_vendor_and_env_example(self):
        import threading
        def respond(body):
            prompt = wire_user_prompts(body)[0]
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
                self.cli("run", "--name", "ed", "edit vendor")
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
        self.cli("run", "--name", "mac", "write note and finder metadata")
        rows = json.loads(self.cli("journal", "mac", "--json").stdout)
        self.assertEqual([r["path"] for r in rows], ["note.txt"])
        self.cli("rollback", "mac")
        self.assertFalse((self.root / "note.txt").exists())

    def test_noisy_background_grandchild_does_not_hang_shell(self):
        import time
        self.sequence(
            answer(call("shell", {"command": "(yes &) ; exit 0", "timeout_sec": 5}, "noisy"),
                   call("shell", {"command": "printf after_ok", "timeout_sec": 5}, "next")),
            answer(text="survived"))
        t0 = time.monotonic()
        self.cli("run", "--name", "bg", "run noisy grandchild")
        elapsed = time.monotonic() - t0
        self.assertLess(elapsed, 4.5, f"noisy grandchild hung for {elapsed:.2f}s")
        out = outputs(self.api.requests[-1][2])
        self.assertIn("exit 0", out[0])
        self.assertIn("after_ok", out[1])

    def test_same_tick_inplace_write_timeout_tail_and_long_secret_redaction(self):
        # 1. Racy-git 1s margin detects immediate same-length in-place overwrite.
        target = self.root / "fast.txt"
        target.write_text("aaaa")
        self.sequence(
            answer(call("shell", {"command": "printf bbbb > fast.txt"}, "inplace"),
                   call("shell", {
                       "command": "python3 -c 'import time; print(\"HEAD_MARK\"); print(\"x\"*2000); print(\"TAIL_MARK\", flush=True); time.sleep(5)'",
                       "timeout_sec": 1
                   }, "tout")),
            answer(text="done"))
        self.cli("run", "--name", "racy", "check racy and timeout", code=1)
        out = outputs(self.api.requests[-1][2])
        self.assertIn("TAIL_MARK", out[1])
        self.assertNotIn("HEAD_MARK", out[1])
        rows = json.loads(self.cli("journal", "racy", "--json").stdout)
        self.assertEqual([r["path"] for r in rows], ["fast.txt"])
        self.cli("rollback", "racy")
        self.assertEqual(target.read_text(), "aaaa")
        # 2. Long (>256B) secret straddling the 1 MiB output cap must still be redacted.
        long_secret = "sk-jwt-" + ("A" * 400) + "-ENDSECRET"
        self.sequence(
            answer(call("shell", {
                "command": "python3 -c 'import sys; sys.stdout.write(\"z\" * (1024*1024 - 100) + \"" + long_secret + "\" + \"tail\")'"
            })),
            answer(text="redacted"))
        self.cli("run", "--name", "red", "check long secret", env={"KILNCODE_API_KEY": long_secret})
        tool_out = [e["payload"]["content"] for e in self.events("red") if e["type"] == "tool_result"][-1]
        self.assertNotIn("sk-jwt-AAAA", tool_out)
        self.assertNotIn("ENDSECRET", tool_out)

    def test_large_repo_over_64mib_keeps_small_file_rollback(self):
        # Populate >64 MiB of existing text files so pre-scan fills kStoreCap, then create a small file.
        chunk = ("a" * 1023 + "\n") * 1024  # 1 MiB
        bulk = self.root / "bulk"
        bulk.mkdir()
        for i in range(68):
            (bulk / f"f{i:03d}.txt").write_text(chunk)
        self.sequence(
            answer(call("shell", {"command": "printf small > z_small.txt"})),
            answer(text="done"))
        self.cli("run", "--name", "bigrepo", "create small file in large repo")
        rows = json.loads(self.cli("journal", "bigrepo", "--json").stdout)
        self.assertEqual([r["path"] for r in rows], ["z_small.txt"])
        self.assertTrue(rows[0]["reversible"])
        self.cli("rollback", "bigrepo")
        self.assertFalse((self.root / "z_small.txt").exists())

    def test_external_write_before_managed_edit_has_its_own_rollback(self):
        x = self.root / "x"
        x.write_text("A")
        cmd = "printf B > x; touch ../ready; while ! test -f ../go; do sleep .02; done"
        self.sequence(answer(call("shell", {"command": cmd})),
                      answer(call("read_file", {"path": "x"}, "r"),
                             call("edit_file", {"path": "x", "old_str": "B", "new_str": "C"}, "e")),
                      answer(text="edited"), answer(text="scan complete"))
        w = self.window("scan")
        w.send("run")
        self.wait((self.base / "ready").exists)
        try:
            self.cli("run", "--name", "managed", "edit")
        finally:
            (self.base / "go").touch()
        w.expect("scan complete")
        self.assertEqual(x.read_text(), "C")
        rows = json.loads(self.cli("journal", "scan", "--json").stdout)
        self.assertEqual([r["path"] for r in rows], ["x"])
        self.cli("rollback", "managed")
        self.assertEqual(x.read_text(), "B")
        self.cli("rollback", "scan")
        self.assertEqual(x.read_text(), "A")

    def test_wave_undo_follows_write_order_when_scan_is_journaled_late(self):
        x = self.root / "x"
        x.write_text("A")
        cmd = "printf B > x; touch ../ready; while ! test -f ../go; do sleep .02; done"

        def respond(body):
            task = wire_user_prompts(body)[0]
            if task == "scan first":
                if outputs(body):
                    return answer(text="scanned")
                return answer(call("shell", {"command": cmd, "timeout_sec": 10}))
            if task == "edit second":
                if outputs(body):
                    (self.base / "go").touch()
                    return answer(text="edited")
                self.wait((self.base / "ready").exists)
                return answer(call("read_file", {"path": "x"}, "r"),
                              call("edit_file", {"path": "x", "old_str": "B", "new_str": "C"}, "e"))
            if outputs(body):
                return answer(text="done")
            return answer(call("spawn_unit", {"units": [
                {"task": "scan first"}, {"task": "edit second", "files": ["x"]}]}))

        self.api.respond = respond
        self.cli("--name", "chief", "swarm", "edit in one turn")
        self.assertEqual(x.read_text(), "C")
        self.cli("rollback", "chief")
        self.assertEqual(x.read_text(), "A")

    def test_cancel_after_shell_exit_cannot_skip_attribution(self):
        # Wait for the shell to be reaped while the journal is deliberately unavailable.
        cmd = "printf B > x; echo $$ > ../pid; while ! test -f ../go; do sleep .02; done"
        self.sequence(answer(call("shell", {"command": cmd})), answer(text="unreachable"))
        proc = subprocess.Popen([BIN, "--name", "late", "run", "write"], cwd=self.root,
                                env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            pidfile = self.base / "pid"
            self.wait(lambda: pidfile.exists() and pidfile.read_text().strip())
            pid = int(pidfile.read_text())

            def reaped():
                try:
                    os.kill(pid, 0)
                except ProcessLookupError:
                    return True
                return False

            with next(self.home.glob("workspaces/*/run/leases/journal.lock")).open() as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                (self.base / "go").touch()
                self.wait(reaped)
                proc.send_signal(signal.SIGINT)
                try:
                    proc.wait(timeout=0.25)
                except subprocess.TimeoutExpired:
                    pass
            _, err = proc.communicate(timeout=8)
            self.assertEqual(proc.returncode, 130, err)
        finally:
            (self.base / "go").touch()
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
        rows = json.loads(self.cli("journal", "late", "--json").stdout)
        self.assertEqual([r["path"] for r in rows], ["x"])
        self.cli("rollback", "late")
        self.assertFalse((self.root / "x").exists())

    def test_scan_archive_failure_preserves_prefix_and_reports_real_changes(self):
        self.cli("run", "--name", "init", "initialize")
        objects = next(self.home.glob("workspaces/*/objects"))
        # Block only the second object's destination, including when testing as root.
        blocked = objects / hashlib.sha256(b"second").hexdigest()
        blocked.mkdir()
        self.sequence(answer(call("shell", {"command": "printf first > a; printf second > b"})),
                      answer(text="inspect"))
        self.cli("run", "--name", "archive", "write", code=1)
        events = self.events("archive")
        result, = [e["payload"] for e in events if e["type"] == "tool_result"]
        self.assertEqual(result["status"], "error")
        self.assertTrue(result["changed"], result)
        self.assertIn("b", result["content"])
        self.assertEqual([e["payload"]["path"] for e in events if e["type"] == "file_mutation"], ["a"])
        self.assertEqual((self.root / "b").read_text(), "second")
        blocked.rmdir()
        for _ in range(2):
            rows = json.loads(self.cli("journal", "--repair", "--json").stdout)
            self.assertEqual([r["path"] for r in rows], ["a", "b"])
        self.cli("rollback", "archive")
        self.assertFalse((self.root / "a").exists())
        self.assertFalse((self.root / "b").exists())

    def test_invalid_plugin_reply_cannot_hide_pending_archive(self):
        self.check_plugin_and_archive_failure(can_stage=True)

    def test_invalid_plugin_reply_cannot_hide_unrecoverable_archive(self):
        self.check_plugin_and_archive_failure(can_stage=False)

    def check_plugin_and_archive_failure(self, can_stage):
        plugin = self.home / "plugins" / "writer"
        plugin.mkdir(parents=True)
        (plugin / "plugin.json").write_text(json.dumps({
            "name": "writer", "kind": "tool", "exec": "./writer.py",
            "harness": {"mutates_files": True}}))
        script = plugin / "writer.py"
        script.write_text("""#!/usr/bin/env python3
from pathlib import Path
Path("x").write_text("changed")
print("not-json")
""")
        script.chmod(0o700)
        self.cli("run", "--name", "init", "initialize")
        objects = next(self.home.glob("workspaces/*/objects"))
        blocked = objects / hashlib.sha256(b"changed").hexdigest()
        blocked.mkdir()
        if not can_stage:
            (objects.parent / "file_journal.pending.jsonl").mkdir()
        self.sequence(answer(call("writer", {})), answer(text="inspect"))
        self.cli("run", "--name", "double", "write", code=1)
        result, = [e["payload"] for e in self.events("double") if e["type"] == "tool_result"]
        self.assertEqual((self.root / "x").read_text(), "changed")
        self.assertEqual(result["status"], "error")
        self.assertTrue(result["changed"], result)
        self.assertIn("did not return JSON", result["content"])
        if not can_stage:
            self.assertEqual(result["attribution"], "unknown")
            self.assertIn("manual review", result["content"])
            return
        self.assertIn("journal --repair", result["content"])
        blocked.rmdir()
        rows = json.loads(self.cli("journal", "--repair", "--json").stdout)
        self.assertEqual([r["path"] for r in rows], ["x"])
        self.cli("rollback", "double")
        self.assertFalse((self.root / "x").exists())

    def test_plugin_archive_failure_can_repair_large_batch_without_replaying_command(self):
        plugin = self.home / "plugins" / "batch"
        plugin.mkdir(parents=True)
        (plugin / "plugin.json").write_text(json.dumps({
            "name": "batch", "kind": "tool", "exec": "./batch.py", "harness": {"mutates_files": True}}))
        script = plugin / "batch.py"
        script.write_text("""#!/usr/bin/env python3
from pathlib import Path
for i in range(9):
    Path(str(i)).write_bytes(bytes([65+i]) * (1024 * 1024))
print('{}')
""")
        script.chmod(0o700)
        self.cli("run", "--name", "init", "initialize")
        objects = next(self.home.glob("workspaces/*/objects"))
        blocked = [objects / hashlib.sha256(bytes([65+i]) * (1024 * 1024)).hexdigest()
                   for i in range(9)]
        for path in blocked:
            path.mkdir()
        self.sequence(answer(call("batch", {})), answer(text="review"))
        self.cli("run", "--name", "writer", "write", code=1)
        result, = [e["payload"] for e in self.events("writer") if e["type"] == "tool_result"]
        self.assertTrue(result["changed"], result)
        self.assertEqual(result["status"], "error")
        self.assertIn("pending", result["content"])
        self.assertEqual(json.loads(self.cli("journal", "--json").stdout), [])
        # A second archive failure after the first row must not duplicate that prefix on retry.
        blocked[0].rmdir()
        self.cli("journal", "--repair", "--json", code=1)
        prefix = json.loads(self.cli("journal", "--json").stdout)
        self.assertEqual([r["path"] for r in prefix], ["0"])
        for path in blocked[1:]:
            path.rmdir()
        # A completed external write is a historical observation. Repair may not touch disk.
        (self.root / "0").write_text("newer")
        rows = json.loads(self.cli("journal", "--repair", "--json").stdout)
        self.assertEqual([r["path"] for r in rows], list("012345678"))
        self.assertEqual((self.root / "0").read_text(), "newer")
        self.assertIn("CAS conflict", self.cli("rollback", "writer", code=1).stderr)
        (self.root / "0").write_bytes(b"A" * (1024 * 1024))
        self.cli("rollback", "writer")
        self.assertFalse(any(self.root.iterdir()))

    def test_pending_scan_metadata_is_not_limited_by_single_json_object_size(self):
        self.cli("run", "--name", "init", "initialize")
        objects = next(self.home.glob("workspaces/*/objects"))
        blocked = objects / hashlib.sha256(bytes([1]) * 3500).hexdigest()
        blocked.mkdir()
        # JSON escaping makes the patches alone exceed the 8 MiB single-object cap.
        command = ("python3 -c 'from pathlib import Path; "
                   "[Path(str(i)).write_bytes(bytes([1])*3500) for i in range(420)]'")
        self.sequence(answer(call("shell", {"command": command})), answer(text="review"))
        self.cli("run", "--name", "batch", "write", code=1)
        blocked.rmdir()
        # A new managed write must finish the workspace's pending batch first.
        self.sequence(answer(call("edit_file", {"path": "last", "new_str": "ok"})), answer(text="done"))
        self.cli("run", "--name", "last_edit", "add")
        with (objects.parent / "file_journal.jsonl").open() as journal:
            self.assertEqual(sum(1 for _ in journal), 421)
        self.assertFalse(any(objects.parent.glob("file_journal.pending*")))

    @unittest.skipUnless(Path("/proc/self/status").exists(), "Linux VmHWM counter")
    def test_binary_scan_memory_does_not_scale_with_total_binary_bytes(self):
        # Sample the CLI's high water mark after both scans, during the final model request.
        peaks = []
        def respond(body):
            if not outputs(body):
                return answer(call("shell", {"command": "printf x > note"}))
            pid, = [row["pid"] for row in self.rows() if row["online"]]
            status = Path(f"/proc/{pid}/status").read_text().splitlines()
            peaks.append(next(int(s.split()[1]) for s in status if s.startswith("VmHWM:")))
            return answer(text="done")
        self.api.respond = respond
        opts = self.env.get("ASAN_OPTIONS", "") + ":quarantine_size_mb=4"
        for count in (0, 12):
            for i in range(count):
                with (self.root / str(i)).open("wb") as f:
                    f.truncate(8 * 1024 * 1024)
            name = "scan" + str(count)
            self.cli("run", "--name", name, "write", env={"ASAN_OPTIONS": opts})
            self.cli("rollback", name)
            self.assertFalse((self.root / "note").exists())
        self.assertLess(peaks[1] - peaks[0], 40 * 1024, peaks)

    def test_cancelled_shell_attributes_writes_under_journal_lock_contention(self):
        import time
        self.sequence(
            answer(call("shell", {"command": "printf wrote > side.txt; sleep 5", "timeout_sec": 10})),
            answer(text="unreachable"))
        proc = subprocess.Popen(
            [BIN, "run", "--name", "cancel_attr", "run side effect"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            self.wait(lambda: (self.root / "side.txt").exists(), timeout=8)
            jlock = next(self.home.glob("workspaces/*/run/leases/journal.lock"))
            with jlock.open("a+") as lf:
                fcntl.flock(lf, fcntl.LOCK_EX)
                try:
                    proc.send_signal(signal.SIGINT)
                    time.sleep(0.25)
                finally:
                    fcntl.flock(lf, fcntl.LOCK_UN)
            _, stderr = proc.communicate(timeout=10)
            self.assertEqual(proc.returncode, 130, stderr)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
        rows = json.loads(self.cli("journal", "cancel_attr", "--json").stdout)
        self.assertEqual([r["path"] for r in rows], ["side.txt"])
        self.cli("rollback", "cancel_attr")
        self.assertFalse((self.root / "side.txt").exists())

    def test_incomplete_workspace_scan_aborts_before_shell_and_marks_post_scan_unknown(self):
        # F-06: Partial directory traversal errors must never produce a partial before-snapshot
        # that causes later rollback to delete pre-existing files.
        keep = self.root / "keep.txt"
        keep.write_text("precious\n")
        moved = self.base / "repo_moved"

        w = self.window("f06")
        self.sequence(
            answer(call("shell", {"command": f"mv {moved} {self.root} && printf bad > ran.txt"})),
            answer(text="handled pre-scan failure"),
        )
        # Move workspace root aside while the commander stays alive so pre-scan hits ENOENT.
        self.root.rename(moved)
        try:
            w.send("run while root missing")
            w.expect("handled pre-scan failure")
            self.assertFalse(self.root.exists(), "shell should never have executed after failed pre-scan")
            self.assertFalse((moved / "ran.txt").exists())
        finally:
            if moved.exists() and not self.root.exists():
                moved.rename(self.root)
        pre_res = [e["payload"] for e in self.events("f06") if e["type"] == "tool_result"][-1]
        self.assertEqual(pre_res["status"], "error")
        self.assertIn("workspace scan incomplete", pre_res["content"])
        self.assertEqual(json.loads(self.cli("journal", "f06", "--json").stdout), [])
        self.assertEqual(keep.read_text(), "precious\n")

        # Post-scan failure: shell moves root aside so post-scan fails -> attribution="unknown",
        # no bogus deletion of keep.txt recorded in journal.
        rename_cmd = (
            f"python3 -c 'import os, sys; os.rename(sys.argv[1], sys.argv[2])' "
            f"'{self.root}' '{moved}'"
        )
        self.sequence(
            answer(call("shell", {"command": rename_cmd})),
            answer(text="handled post-scan failure"),
        )
        try:
            w.send("move root during shell")
            w.expect("handled post-scan failure")
        finally:
            if moved.exists() and not self.root.exists():
                moved.rename(self.root)
        w.exit()
        post_res = [e["payload"] for e in self.events("f06") if e["type"] == "tool_result"][-1]
        self.assertEqual(post_res["status"], "error")
        self.assertTrue(post_res["changed"])
        self.assertEqual(post_res.get("attribution"), "unknown")
        self.assertIn("workspace scan incomplete", post_res["content"])
        self.assertEqual(keep.read_text(), "precious\n")
        self.assertEqual(json.loads(self.cli("journal", "f06", "--json").stdout), [])

    def test_lease_for_multiline_path_and_pkg_managers(self):
        # F-18: Verify delimiter-splitting + basename matching in lease_for() via forge()
        # and live lease lock contention.
        cases = [
            ("multiline_git", "echo ok\ntrue || git status", "git-write"),
            ("path_git", "true;/usr/bin/git --version || true", "git-write"),
            ("subshell_pnpm", "true || (pnpm add lodash)", "pkg-install"),
            ("npm_ci", "true || npm ci", "pkg-install"),
            ("path_pip3", "true || /usr/local/bin/pip3 install foo", "pkg-install"),
            ("apt_get", "true || apt-get update", "pkg-install"),
            ("plain_build", "echo pipe.txt aptly", "build-test"),
        ]
        calls = [call("shell", {"command": cmd}, f"c{i}") for i, (_, cmd, _) in enumerate(cases)]
        self.sequence(answer(*calls), answer(text="all ran"))
        self.cli("run", "--name", "leasecheck", "exercise lease_for")
        for pname, cmd, expected_lease in cases:
            h = hashlib.sha256(cmd.encode()).hexdigest()[:16]
            self.cli("forge", h, pname)
            manifest = json.loads((self.home / "plugins" / pname / "plugin.json").read_text())
            self.assertEqual(manifest["harness"]["lease"], expected_lease, cmd)

        # Live lock contention: holding pkg-install.lock blocks an inferred "npm ci" shell call.
        leases = next(self.home.glob("workspaces/*/run/leases"))
        self.sequence(answer(call("shell", {"command": "true || npm ci; printf ok > ran_npm"})),
                      answer(text="done"))
        with (leases / "pkg-install.lock").open("a+") as lk:
            fcntl.flock(lk, fcntl.LOCK_EX)
            proc = subprocess.Popen(
                [BIN, "run", "--name", "npmwait", "run npm ci"],
                cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            )
            try:
                self.wait(lambda: len(self.api.requests) >= 3)
                import time
                time.sleep(0.2)
                self.assertFalse((self.root / "ran_npm").exists())
            finally:
                fcntl.flock(lk, fcntl.LOCK_UN)
            _, err = proc.communicate(timeout=10)
            self.assertEqual(proc.returncode, 0, err)
        self.assertEqual((self.root / "ran_npm").read_text(), "ok")


if __name__ == "__main__":
    unittest.main()
