"""A damaged history entry must not hide healthy projects in the read-only overview."""
import json
import unittest

import overview
from support import CLI, KEY


class OverviewPartial(CLI):
    start_overview = overview.Overview.start_overview
    stop_overview = overview.Overview.stop_overview
    req = overview.Overview.req

    def setUp(self):
        super().setUp()
        self.cli("board", "open", "--name", "healthy")
        other = self.base / "other"
        other.mkdir()
        row = json.loads(self.cli("board", "open", "--repo", str(other),
                                  "--name", "damaged", "--json").stdout)
        self.board = next(self.home.rglob(row["session_id"] + ".meta.json"))
        _, self.addr, self.token = self.start_overview()

    def snapshot(self):
        before = overview.tree_fingerprint(self.home)
        data = self.req(self.addr, self.token, "GET", "/api/overview")[1]
        self.assertEqual(before, overview.tree_fingerprint(self.home))
        self.assertNotIn(KEY, json.dumps(data))
        self.assertNotIn(str(self.home), json.dumps(data))
        return data

    def check_partial(self, data, count):
        self.assertEqual([s["name"] for s in data["swarms"]], ["healthy"])
        self.assertEqual(data["summary"]["total_swarms"], 1)
        self.assertEqual(data["summary"]["active_swarms"], 1)
        self.assertEqual(data["summary"]["active_projects"], 1)
        self.assertEqual(data["summary"]["omitted_records"], count)

    def test_null_task_isolated_and_recovery_refreshes_without_a_new_board_revision(self):
        original = self.board.read_bytes()
        full = self.snapshot()
        self.assertEqual(len(full["swarms"]), 2)
        self.board.write_text(json.dumps(dict(json.loads(original), task=None)))
        partial = self.snapshot()
        self.check_partial(partial, 1)
        self.assertGreater(partial["revision"], full["revision"])
        self.assertEqual(self.snapshot()["revision"], partial["revision"])

        stream = self.req(self.addr, self.token, "GET", "/api/overview/events", stream=True)
        self.assertEqual(stream.readline(), b": connected\n")
        # The first heartbeat follows the initial discovery pass.
        self.assertIn(b": ping\n", [stream.readline(), stream.readline()])
        self.board.write_bytes(original)
        for _ in range(12):
            line = stream.readline()
            if line.startswith(b"data: "):
                event = json.loads(line[6:])
                self.assertEqual(event["type"], "overview_update")
                self.assertGreater(event["revision"], partial["revision"])
                break
        else:
            self.fail("restoring the original metadata did not refresh the overview")
        restored = self.snapshot()
        self.assertEqual(len(restored["swarms"]), 2)
        self.assertEqual(restored["summary"]["omitted_records"], 0)
        self.assertGreater(restored["revision"], partial["revision"])
        self.assertEqual(self.api.requests, [])

    def test_discovery_sort_and_fingerprint_fields_cannot_poison_the_snapshot(self):
        saved = json.loads(self.board.read_bytes())
        for field in ("created_ms", "revision", "controller", "root", "online"):
            with self.subTest(field=field):
                self.board.write_text(json.dumps({**saved, field: None}))
                self.check_partial(self.snapshot(), 1)

    def test_damaged_corps_and_board_are_both_counted(self):
        self.cli("run", "--name", "visible", "hello")
        self.cli("run", "--name", "hidden", "hello")
        corps = next(self.home.rglob("hidden.meta.json"))
        original = corps.read_bytes()
        self.board.write_text('{"bad": "' + KEY)
        for key in ("task", "revision", "status"):
            with self.subTest(key=key):
                corps.write_text(json.dumps({**json.loads(original), key: None}))
                data = self.snapshot()
                self.check_partial(data, 2)
                self.assertEqual([c["corps_id"] for c in data["corps"]], ["visible"])
                self.assertEqual(data["summary"]["total_corps"], 1)
        corps.write_text("not json")
        self.check_partial(self.snapshot(), 2)


if __name__ == "__main__":
    unittest.main()
