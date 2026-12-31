"""A finished sibling and an executor awaiting approval share a single live wave."""
import json
import subprocess
import unittest

import overview
from support import BIN, CLI, KEY, answer, call, outputs, profiles, wire_user_prompts


class OverviewLive(CLI):
    start_overview = overview.Overview.start_overview
    stop_overview = overview.Overview.stop_overview
    req = overview.Overview.req

    def board(self, *args):
        return json.loads(self.cli("board", *args, "--json").stdout)

    def test_pending_worker_visible_before_reports_across_views(self):
        self.env["HOME"] = str(self.base)
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        board = self.board("open", "--name", "review", "--task", "inspect", "--mode", "auto",
                           "--approval-timeout", "45")
        sid = board["session_id"]

        def respond(body):
            if body["model"] == "auditor":
                return answer(text='{"decision":"reject","reason":"needs approval"}')
            if body["model"] == "two":
                if outputs(body):
                    return answer(text="observed")
                return answer(call("board_read", {"target": sid}))
            if "hold-edit" in wire_user_prompts(body)[0] and not outputs(body):
                return answer(call("edit_file", {"path": "review.txt", "new_str": "private-body"}))
            return answer(text="left-finished")

        def partial():
            row = self.board("read", sid)
            return row if row["completed_workers"] == 1 and row["pending_approvals_count"] else None

        self.api.respond = respond
        jobs = [{"name": "left", "task": "finish now"}, {"name": "right", "task": f"hold-edit {KEY}"}]
        with subprocess.Popen(
            [BIN, "board", "dispatch", sid, "--controller", "op", "--units-json", json.dumps(jobs),
             "--json"], cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True,
        ) as proc:
            try:
                current = self.wait(partial, timeout=10)
                _, address, token = self.start_overview()
                snapshot = self.req(address, token, "GET", "/api/overview")[1]
                requests = len(self.api.requests)
                cli = self.cli("board", "read", sid).stdout
                observer = self.window("observer")
                observer.send("/boards")
                terminal = observer.expect("left-finished")
                observer.exit()
                self.assertEqual(len(self.api.requests), requests)
                self.cli("run", "check this board")
                tool = json.loads(outputs(self.api.requests[-1][2])[0])
                self.assertFalse((self.root / "review.txt").exists())
                self.board("approve", sid, current["pending_approvals"][0]["approval_id"], "allow_once")
                _, err = proc.communicate(timeout=12)
                self.assertEqual(proc.returncode, 0, err)
            finally:
                if proc.poll() is None:
                    self.cli("board", "stop", sid)
                    proc.communicate(timeout=10)

        self.assertEqual((self.root / "review.txt").read_text(), "private-body")
        self.assertEqual(snapshot["summary"]["active_swarm_workers"], 1)
        for source, row in (("CLI", current), ("overview", snapshot["swarms"][0]), ("tool", tool)):
            with self.subTest(source=source):
                self.assertEqual((row["active_workers"], row["completed_workers"]), (1, 1))
                self.assertIn("active=1", row["progress_summary"])
                self.assertEqual(row["queued_workers"], 0)
                self.assertEqual([r["name"] for r in row["reports"]], ["left"])
                worker, = row["active_units"]
                self.assertTrue(worker["active"])
                self.assertEqual((worker["role"], worker["name"], worker["wave_index"]),
                                 ("executor", "right", 1))
                self.assertEqual((worker["status"], worker["tool"], worker["path"]),
                                 ("awaiting_approval", "edit_file", "review.txt"))
                self.assertIn("hold-edit", worker["task"])
        for source, text in (("CLI", cli), ("TUI", terminal)):
            with self.subTest(source=source):
                for field in ("right", "hold-edit", "edit_file", "review.txt", "待审批",
                              "执行者", "第 1 波", "执行中 1", "已完成 1", "[REDACTED]"):
                    self.assertIn(field, text)
                self.assertNotIn("private-body", text)
                self.assertNotIn(KEY, text)


if __name__ == "__main__":
    unittest.main()
