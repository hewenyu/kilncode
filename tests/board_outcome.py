import json
import unittest
from support import CLI, profiles


class Outcome(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.sid = json.loads(self.cli("board", "open", "--json").stdout)["session_id"]
        self.ctrl = ("--controller", "operator")
        self.dispatch = ("board", "dispatch", self.sid, *self.ctrl, "--unit",
                         '{"name":"checker","task":"test"}')

    def test_failed_wave_has_nonzero_exit_and_retry_instructions(self):
        self.sequence(*[(503, {"error": "unavailable"})] * 5)
        p = self.cli(*self.dispatch, "--json", code=4)
        data = json.loads(p.stdout)
        self.assertFalse(data["wave_result"]["ok"])
        self.assertTrue(data["wave_result"]["reports"])
        self.assertEqual("resume", data["next_action"])
        self.assertNotIn("lease_token", data)

    def test_lease_is_per_dispatch_and_explained(self):
        help_text = self.cli("board", "takeover", "--help").stdout
        self.assertIn("--keep-open", help_text)
        takeover = json.loads(self.cli("board", "takeover", self.sid, *self.ctrl, "--json").stdout)
        self.assertEqual("dispatch_or_complete", takeover["next_action"])
        args = (*self.dispatch, "--token", takeover["lease_token"])
        keep = self.cli(*args, "--keep-open")
        self.assertIn("--keep-open", keep.stdout)
        self.assertIn("board complete", keep.stdout)
        self.assertNotIn(takeover["lease_token"], keep.stdout)
        done = json.loads(self.cli(*args, "--json").stdout)
        self.assertEqual("stopped", done["state"])
        self.assertEqual(2, done["wave"])
        self.assertEqual("resume", done["next_action"])
        self.assertNotIn(takeover["lease_token"], json.dumps(done))
        self.assertNotIn("next_action", self.cli("board", "read", self.sid, "--json").stdout)


if __name__ == "__main__":
    unittest.main()
