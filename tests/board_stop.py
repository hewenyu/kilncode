"""Stop boards by their stored workspace, even if the original checkout moved."""
import fcntl
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
import unittest

from support import BIN, CLI, answer, profiles


class BoardStop(CLI):
    def board(self, *args, code=0):
        return json.loads(self.cli("board", *args, "--json", code=code).stdout)

    def claimed_boards(self, count=3):
        for i in range(count):
            root = self.base / f"repo-{i}"
            root.mkdir()
            sid = self.board("open", "--repo", str(root))["session_id"]
            self.board("takeover", sid, "--controller", "owner")
        # Use the actual discovery order, including its tie breaker for identical timestamps.
        boards = self.board("list", "--all")["boards"]
        self.assertEqual(len(boards), count)
        self.assertTrue(all(b["controller"]["lease_active"] for b in boards))
        return boards

    def check_moved(self, index):
        boards = self.claimed_boards()
        original = Path(boards[index]["root"])
        original.rename(self.base / "moved")
        result = self.board("stop", "--all")
        expected = {b["session_id"] for b in boards}
        self.assertEqual({b["session_id"] for b in result["stopped"]}, expected)
        self.assertEqual(result["count"], 3)
        self.assertEqual(result["failed"], [])
        self.assertEqual(result["retry"], [])
        for sid in expected:
            board = self.board("read", sid)
            self.assertEqual(board["state"], "closed")
            self.assertFalse(board["controller"]["taken_over"])
            self.assertFalse(board["controller"]["lease_active"])
        self.assertFalse(original.exists())
        self.assertEqual(self.api.requests, [])

    def test_moved_first(self):
        self.check_moved(0)

    def test_moved_middle(self):
        self.check_moved(1)

    def test_moved_last(self):
        self.check_moved(2)

    def test_single_close_uses_stored_workspace_even_if_old_path_is_reused(self):
        moved, other = self.claimed_boards(2)
        original = Path(moved["root"])
        original.rename(self.base / "moved")
        original.symlink_to(other["root"], target_is_directory=True)
        self.assertEqual(self.board("close", moved["session_id"])["state"], "closed")
        self.assertTrue(self.board("read", other["session_id"])["controller"]["lease_active"])
        self.assertEqual(self.api.requests, [])

    def test_partial_failure_reports_retry_ids_and_still_closes_later_boards(self):
        boards = self.claimed_boards(4)
        failed, healthy = [b["session_id"] for b in boards[::2]], [b["session_id"] for b in boards[1::2]]
        locks = [next(self.home.rglob(f"{sid}.lock")) for sid in failed]
        for lock in locks:
            lock.unlink()
            lock.mkdir()  # Even a privileged process cannot open a directory as a writable lock.
        result = self.board("stop", "--all", code=1)
        self.assertEqual([b["session_id"] for b in result["stopped"]], healthy)
        self.assertEqual(result["count"], len(healthy))
        self.assertEqual([b["session_id"] for b in result["failed"]], failed)
        self.assertTrue(all(b["error"] for b in result["failed"]))
        self.assertEqual(result["retry"], failed)
        for sid in healthy:
            self.assertEqual(self.board("read", sid)["state"], "closed")
        for sid in failed:
            self.assertTrue(self.board("read", sid)["controller"]["lease_active"])
        human = self.cli("board", "close", "--all", code=1)
        for sid in failed:
            self.assertIn(sid, human.stderr)
        for lock in locks:
            lock.rmdir()
        self.assertEqual([b["session_id"] for b in self.board("stop", "--all")["stopped"]], failed)
        self.assertEqual(self.api.requests, [])

    def test_complete_uses_stored_workspace_and_takeover_dispatch_reject_moved_repo(self):
        # F-27: complete works on a moved/symlink-replaced repo; takeover & dispatch reject cleanly
        # without creating an orphan lock inside the replacement repo's workspace.
        repo_a = self.base / "repo-f27-a"
        repo_b = self.base / "repo-f27-b"
        repo_a.mkdir()
        repo_b.mkdir()
        sid_open = self.board("open", "--repo", str(repo_a))["session_id"]
        sid_claimed = self.board("open", "--repo", str(repo_a))["session_id"]
        token = self.board("takeover", sid_claimed, "--controller", "owner")["lease_token"]
        sid_b = self.board("open", "--repo", str(repo_b))["session_id"]
        space_b = next(self.home.rglob(f"{sid_b}.meta.json")).parent

        repo_a.rename(self.base / "repo-f27-moved")
        repo_a.symlink_to(repo_b, target_is_directory=True)

        for cmd in (
            ("board", "takeover", sid_open, "--controller", "owner"),
            ("board", "dispatch", sid_claimed, "--controller", "owner", "--token", token,
             "--unit", '{"task":"noop"}'),
        ):
            with self.subTest(cmd=cmd):
                err = self.cli(*cmd, code=1).stderr
                self.assertIn("project directory moved or changed", err)
                self.assertFalse((space_b / f"{sid_open}.lock").exists())
                self.assertFalse((space_b / f"{sid_claimed}.lock").exists())

        done = self.board("complete", sid_claimed, "--controller", "owner", "--token", token)
        self.assertEqual(done["state"], "stopped")
        self.assertFalse(done["controller"]["lease_active"])

    def test_pid_start_us_recorded_hidden_and_prevents_killing_reused_pid(self):
        # F-21: live board records pid_start_us privately, and stop refuses to signal a mismatched PID.
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        sid = self.board("open", "--name", "start-us")["session_id"]
        entered = threading.Event()
        release = threading.Event()
        self.addCleanup(release.set)

        def respond(_):
            entered.set()
            release.wait(10)
            return answer(text="done")

        self.api.respond = respond
        meta_path = next(self.home.rglob(f"{sid}.meta.json"))
        with subprocess.Popen(
            [BIN, "board", "dispatch", sid, "--controller", "op",
             "--unit", json.dumps({"name": "w", "task": "wait"}), "--json"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as proc:
            try:
                self.assertTrue(entered.wait(8))
                self.wait(lambda: json.loads(meta_path.read_text()).get("online"))
                raw = json.loads(meta_path.read_text())
                self.assertGreater(raw.get("pid_start_us", 0), 0)
                pub = self.board("read", sid)
                self.assertNotIn("pid_start_us", json.dumps(pub))
            finally:
                release.set()
                proc.communicate(timeout=10)

        # Simulate PID reuse: an unrelated process holds the lock, while meta.json has its PID
        # paired with a stale pid_start_us. Fallback kill must refuse to signal it.
        bystander = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"])
        self.addCleanup(lambda: (bystander.terminate(), bystander.wait(timeout=3))
                        if bystander.poll() is None else None)
        sid2 = self.board("open", "--name", "pid-reuse")["session_id"]
        meta2 = next(self.home.rglob(f"{sid2}.meta.json"))
        lock2 = meta2.with_name(f"{sid2}.lock")
        fd = os.open(lock2, os.O_CREAT | os.O_RDWR, 0o600)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        self.addCleanup(os.close, fd)
        row2 = json.loads(meta2.read_text())
        row2.update(board_state="running", status="running", online=True,
                    pid=bystander.pid, pid_start_us=1)
        meta2.write_text(json.dumps(row2))
        res = self.cli("board", "stop", sid2, code=1)
        self.assertIn("timed out", res.stderr)
        self.assertIsNone(bystander.poll(), "unrelated process with mismatched pid_start_us was killed")

    def test_stop_all_handles_running_board_with_damaged_lock(self):
        # F-24: damaged .lock on an actually running board must still be discovered by stop --all,
        # attempt UDS shutdown, and report failure/retry (exit 1) instead of silently exiting 0.
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        sid = self.board("open", "--name", "damaged-live")["session_id"]
        entered = threading.Event()
        release = threading.Event()
        self.addCleanup(release.set)

        def respond(_):
            entered.set()
            release.wait(10)
            return answer(text="never")

        self.api.respond = respond
        meta_path = next(self.home.rglob(f"{sid}.meta.json"))
        lock_path = meta_path.with_name(f"{sid}.lock")
        with subprocess.Popen(
            [BIN, "board", "dispatch", sid, "--controller", "op",
             "--unit", json.dumps({"name": "w", "task": "hold"}), "--json"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as proc:
            try:
                self.assertTrue(entered.wait(8))
                self.wait(lambda: json.loads(meta_path.read_text()).get("online"))
                lock_path.unlink()
                lock_path.mkdir()
                res = self.board("stop", "--all", code=1)
                self.assertEqual([f["session_id"] for f in res["failed"]], [sid])
                self.assertEqual(res["retry"], [sid])
                release.set()
                proc.communicate(timeout=10)
            finally:
                release.set()
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate()
                if lock_path.is_dir():
                    lock_path.rmdir()
        self.assertEqual(self.board("stop", sid)["state"], "closed")


if __name__ == "__main__":
    unittest.main()
