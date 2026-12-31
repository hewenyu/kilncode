"""Recover interrupted commanderless workers from the board's own event log."""
import json
import subprocess
import threading
import unittest

from support import BIN, CLI, answer, call, outputs, profiles, wire_user_prompts


class BoardInterrupted(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.sid = json.loads(self.cli("board", "open", "--json").stdout)["session_id"]
        self.swarms = next(self.home.glob("workspaces/*/swarms"))

    def board(self, cmd, *args):
        return json.loads(self.cli("board", cmd, self.sid, *args, "--json").stdout)

    def results(self):
        return [e["payload"] for e in self.events(self.sid) if e["type"] == "subagent_result"]

    def test_kill_before_and_after_edit_preserves_completed_member_and_wave_identity(self):
        arrived = {name: threading.Event() for name in ("before", "after")}
        release = threading.Event()

        def respond(body):
            task = wire_user_prompts(body)[0]
            if "fast-task" in task:
                return answer(text="fast completed")
            if "after-task" in task and not outputs(body):
                return answer(call("edit_file", {"path": "saved.txt", "new_str": "written"}))
            arrived["after" if "after-task" in task else "before"].set()
            release.wait(12)
            return answer(text="late reply")

        self.api.respond = respond
        units = [{"name": name, "task": name + "-task"} for name in ("fast", "before", "after")]
        proc = subprocess.Popen([BIN, "board", "dispatch", self.sid, "--controller", "test",
                                 "--units-json", json.dumps(units), "--json"], cwd=self.root, env=self.env,
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            for event in arrived.values():
                self.assertTrue(event.wait(5))
            def ready():
                row = self.board("read")
                return row if row["completed_workers"] == 1 and row["changes"] else None

            before = self.wait(ready)
            self.assertEqual(before["active_workers"], 2)
            self.assertEqual(before["changes"], ["saved.txt"])
            self.assertEqual((self.root / "saved.txt").read_text(), "written")
            wave_dir = self.swarms / (self.sid + ".wave-01")
            self.assertTrue(wave_dir.is_dir())
            unrelated = self.swarms / "another.wave-01"
            unrelated.mkdir()
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.communicate(timeout=3)
            release.set()

        api_count = len(self.api.requests)
        # Inspection and reaping may have cleared the transient active_units first.
        self.assertFalse(self.board("read")["online"])
        self.board("close")
        restored = self.board("resume")
        self.assertEqual((restored["active_workers"], restored["completed_workers"],
                          restored["failed_workers"]), (0, 1, 2), restored["reports"])
        reports = {row["name"]: row for row in restored["reports"]}
        self.assertEqual(reports["fast"], before["reports"][0])
        for name, paths in (("before", []), ("after", ["saved.txt"])):
            row = reports[name]
            self.assertEqual(row["status"], "interrupted")
            self.assertTrue(row["started"])
            self.assertFalse(row["ok"])
            self.assertEqual(row["changes"], paths)
            self.assertEqual(row["wave_index"], 1)
            self.assertIn("/wave-01/", row["unit_id"])
        self.assertEqual(restored["changes"], ["saved.txt"])
        self.assertFalse(wave_dir.exists())
        self.assertTrue(unrelated.is_dir())
        self.assertEqual(len(self.results()), 3)
        self.board("close")
        self.assertEqual(self.board("resume")["reports"], restored["reports"])
        self.assertEqual(len(self.results()), 3)
        self.assertEqual(len(self.api.requests), api_count)

        self.api.respond = lambda body: answer(text="done")
        again = self.board("dispatch", "--controller", "test", "--unit", json.dumps(units[-1]))
        self.assertEqual(again["wave"], 2)
        self.assertEqual(again["reports"][:3], restored["reports"])
        self.assertEqual(again["reports"][3]["status"], "done")
        self.assertEqual(again["reports"][3]["wave_index"], 2)
        self.assertEqual((self.root / "saved.txt").read_text(), "written")
        self.assertEqual(len(self.results()), 4)

    def test_completed_log_ahead_of_snapshot_wins_on_resume(self):
        done = self.board("dispatch", "--controller", "test", "--unit",
                          json.dumps({"name": "once", "task": "done"}))
        # Simulate losing the last atomic snapshot after the result reached the parent log.
        path = self.swarms / (self.sid + ".meta.json")
        meta = json.loads(path.read_bytes())
        meta.update(reports=[], last_units=[], wave=0)
        path.write_text(json.dumps(meta))
        restored = self.board("resume")
        self.assertEqual(restored["reports"], done["reports"])
        self.assertEqual(restored["wave"], 1)
        self.assertEqual(len(self.results()), 1)
        self.assertEqual(len(self.api.requests), 1)


if __name__ == "__main__":
    unittest.main()
