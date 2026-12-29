"""Stop boards by their stored workspace, even if the original checkout moved."""
import json
from pathlib import Path
import unittest

from support import CLI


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


if __name__ == "__main__":
    unittest.main()
