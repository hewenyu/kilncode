"""The global overview keeps every unfinished corps member and its wave identity."""
import concurrent.futures
import threading
import unittest

import overview
from support import CLI, answer, call, profiles, wire_conv, wire_user_prompts


class OverviewWaves(CLI):
    start_overview = overview.Overview.start_overview
    stop_overview = overview.Overview.stop_overview
    req = overview.Overview.req

    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        _, self.address, self.token = self.start_overview()

    def card(self):
        _, snapshot = self.req(self.address, self.token, "GET", "/api/overview")
        card, = snapshot["corps"]
        return card

    def test_same_name_in_two_waves_has_distinct_unit_ids_and_results(self):
        self.sequence(answer(call("spawn_unit", {"name": "tester", "task": "first"}, "a")),
                      *[(503, {"error": "temporary"})] * 5,
                      answer(call("spawn_unit", {"name": "tester", "task": "second"}, "b")),
                      answer(text="success"), answer(text="recovered"))
        self.cli("swarm", "--name", "parent", "verify")
        rows = self.rows("parent")[0]["last_units"]
        self.assertEqual([(r["wave_index"], r["status"]) for r in rows], [(1, "error"), (2, "done")])
        card = self.card()
        self.assertCountEqual([(u.get("wave_index"), u.get("unit_id"), u["name"], u["status"])
                               for u in card["units"]],
                              [(r["wave_index"], r["actor"], "tester", r["status"]) for r in rows])
        self.assertEqual(card["units_omitted"], 0)
        self.assertFalse(any(u["active"] for u in card["units"]))

    def test_only_history_is_truncated_and_first_live_worker_stays_visible(self):
        slow, rest = threading.Event(), threading.Event()
        units = [{"name": f"member{i}", "task": "waiting" if i == 0 else "finish"}
                 for i in range(21)]

        def respond(body):
            if body["model"] == "two":
                if len(wire_conv(body)) == 1:
                    return answer(call("spawn_unit", {"units": units}))
                return answer(text="all done")
            event = slow if "waiting" in wire_user_prompts(body)[0] else rest
            event.wait(30)
            return answer(text="done")

        self.api.respond = respond
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            run = pool.submit(self.cli, "swarm", "--name", "lead", "--max-concurrent-units",
                              "21", "prepare", timeout=45)
            try:
                self.wait(lambda: len(self.api.requests) >= 22, timeout=12)
                self.wait(lambda: self.card()["active_workers"] == 21)
                full = self.card()
                rest.set()
                self.wait(lambda: sum(u["status"] == "done" for u in
                                      self.rows("lead")[0]["active_units"]) == 20, timeout=12)
                partial = self.card()
            finally:
                slow.set()
                rest.set()
            run.result()

        with self.subTest(stage="all live"):
            self.assertCountEqual([u["name"] for u in full["units"]], [u["name"] for u in units])
            self.assertTrue(all(u["active"] for u in full["units"]))
            self.assertEqual(full["units_omitted"], 0)
        with self.subTest(stage="one live"):
            self.assertEqual(partial["active_workers"], 1)
            self.assertEqual(partial["units"][0]["name"], "member0")
            self.assertEqual([u["unit_id"] for u in partial["units"] if u["active"]],
                             ["lead/wave-01/unit-1"])
            self.assertEqual(len(partial["units"]), 20)
            self.assertEqual(partial["units_omitted"], 1)


if __name__ == "__main__":
    unittest.main()
