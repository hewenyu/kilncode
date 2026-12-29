"""Observe commanderless boards through the real commander's bounded board_read tool."""
import json
import re
import unittest

from support import CLI, answer, call, outputs


class BoardPaging(CLI):
    def setUp(self):
        super().setUp()
        self.env["HOME"] = str(self.base)

    def board(self, *args):
        return json.loads(self.cli("board", *args, "--json").stdout)

    def observe(self, *queries):
        calls = [call("board_read", query, f"read-{i}") for i, query in enumerate(queries)]
        self.sequence(answer(*calls), answer(text="observed"))
        self.cli("run", "--mode", "auto", "Read public boards")
        replies = outputs(self.api.requests[-1][2])
        self.assertEqual(len(replies), len(queries))
        for text in replies:
            self.assertLessEqual(len(text.encode()), 24 * 1024)
            self.assertNotIn("lease_token_hash", text)
        return replies

    def test_active_first_then_newest_across_pages(self):
        for i in range(46):
            self.board("open", "--name", f"old-{i}")
        self.board("stop", "--all")
        self.board("open", "--name", "live")
        self.board("open", "--name", "idle")
        self.board("takeover", "live", "--controller", "op")
        rows = self.board("list", "--all")["boards"]
        rows.sort(key=lambda b: (not b["active"], -b["updated_ms"], b["session_id"]))
        seen = []
        query = {"all": True, "limit": 1}
        while True:
            page = json.loads(self.observe(query)[0])
            self.assertEqual(page["total"], 48)
            self.assertTrue(page["boards"])
            if not seen:
                self.assertTrue(page["boards"][0]["active"])
                self.assertIn("next_offset", page)
            self.assertEqual(page["offset"], len(seen) + 1)
            seen.extend(b["session_id"] for b in page["boards"])
            self.assertEqual(page["boards_omitted"], len(rows) - len(seen))
            if "next_offset" not in page:
                break
            self.assertEqual(page["next_offset"], len(seen) + 1)
            query["offset"] = page["next_offset"]
        self.assertEqual(seen, [b["session_id"] for b in rows])

    def test_offset_only_applies_to_lists(self):
        self.board("open", "--name", "single")
        bad, conflict, empty = self.observe({"offset": 0}, {"target": "single", "offset": 1},
                                            {"offset": 2})
        self.assertIn("out of range", bad)
        self.assertIn("offset", conflict)
        self.assertEqual(json.loads(empty)["boards"], [])

    def dense_board(self, prefix):
        self.board("open", "--name", "dense")
        (self.root / prefix).mkdir(parents=True, exist_ok=True)

        def worker(body):
            if outputs(body):
                return answer(text='Updated "fixtures" for the service. ' * 12)
            name = re.search(r"worker[0-9]", json.dumps(body["input"]))[0]
            return answer(*(call("edit_file", {"path": prefix + name + f"-{i}.txt",
                                               "new_str": "test"}, f"edit-{i}") for i in range(6)))

        self.api.respond = worker
        jobs = [{"name": f"w{i}", "task": f"worker{i} " + "Verify interfaces. " * 14}
                for i in range(10)]
        board = self.board("dispatch", "dense", "--controller", "op",
                           "--max-concurrent-units", "10", "--units-json", json.dumps(jobs))
        self.assertEqual((board["completed_workers"], board["changes_count"]), (10, 60))
        return board

    def check_reports(self, board, row, limit):
        self.assertEqual(row.get("session_id"), board["session_id"])
        self.assertEqual(row["state"], "stopped")
        self.assertEqual(row["completed_workers"], 10)
        self.assertEqual(len(row["changes"]) + row.get("changes_omitted", 0), 60)
        reports = row["reports"]
        self.assertGreater(len(reports), 0)
        self.assertLessEqual(len(reports), limit)
        self.assertEqual(len(reports) + row.get("reports_omitted", 0), 10)
        for report, original in zip(reports, board["reports"][-len(reports):]):
            self.assertEqual(report["unit_id"], original["unit_id"])
            self.assertEqual(report["summary"], original["summary"])
            self.assertEqual(len(report["changes"]) + report.get("changes_omitted", 0), 6)

    def test_path_lists_do_not_displace_all_report_summaries(self):
        board = self.dense_board("x" * 180 + "/")
        text = self.observe({"target": "dense", "limit": 10})[0]
        row = json.loads(text)
        self.assertEqual(len(row["reports"]), 10)
        self.check_reports(board, row, 10)

    def test_dense_json_keeps_newest_complete_reports(self):
        self.board("open", "--name", "escaped")
        self.api.respond = lambda _: answer(text='Result ' + '"' * 400)
        jobs = [{"name": f"w{i}", "task": f"check-{i} " + '"' * 240} for i in range(20)]
        board = self.board("dispatch", "escaped", "--controller", "op",
                           "--max-concurrent-units", "20", "--units-json", json.dumps(jobs))
        self.assertEqual(len(board["reports"]), 20)
        row = json.loads(self.observe({"target": "escaped", "limit": 20})[0])
        kept = len(row["reports"])
        self.assertGreater(kept, 0)
        self.assertLess(kept, 20)
        self.assertEqual(row["reports_omitted"], 20 - kept)
        for report, original in zip(row["reports"], board["reports"][-kept:]):
            self.assertEqual(report["unit_id"], original["unit_id"])
            self.assertEqual(report["summary"], original["summary"])

    def test_multibyte_paths_keep_structured_target_and_first_list_row(self):
        board = self.dense_board(("层" * 55 + "/") * 3)
        target, page = self.observe({"target": board["session_id"], "limit": 1},
                                    {"all": True, "limit": 10})
        with self.subTest(view="target"):
            self.check_reports(board, json.loads(target), 1)
        with self.subTest(view="list"):
            result = json.loads(page)
            self.assertIn("boards", result.keys())
            self.assertEqual(len(result["boards"][0]["reports"]), 10)
            self.check_reports(board, result["boards"][0], 10)


if __name__ == "__main__":
    unittest.main()
