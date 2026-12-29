import json
import unittest
from support import CLI, profiles


class Resume(CLI):
    def setUp(self):
        super().setUp()
        self.routes = profiles(self.env["KILNCODE_BASE_URL"])
        self.config(self.routes)

    def board(self, *args):
        return json.loads(self.cli("board", *args, "--json").stdout)

    def closed(self, name):
        sid = self.board("open", "--name", name, "--executor", "pair",
                         "--executor-effort", "max")["session_id"]
        self.board("close", sid)
        return sid

    def log(self, sid):
        return next(self.home.glob("workspaces/*/sessions/" + sid + ".jsonl"))

    @staticmethod
    def dispatch(sid):
        return ("dispatch", sid, "--controller", "op", "--unit", '{"name":"a","task":"read"}')

    def test_target_change_after_resume_requires_explicit_confirmation(self):
        sid = self.closed("hold")
        self.board("resume", sid)
        log = self.log(sid)
        before = log.read_bytes()
        self.routes["profiles"]["pair"]["model"] = "updated"
        self.config(self.routes)
        for extra in ((), ("--executor-effort", "high")):
            p = self.cli("board", *self.dispatch(sid), *extra, code=1)
            self.assertIn("--executor", p.stderr)
            self.assertEqual([], self.api.requests)
            self.assertEqual(before, log.read_bytes())
            self.assertEqual(0, self.board("read", sid)["wave"])
        out = self.board(*self.dispatch(sid), "--executor", "pair", "--executor-effort", "max")
        self.assertEqual("updated", out["executor"]["model"])
        self.assertEqual("updated", self.api.requests[0][2]["model"])

    def test_temporary_empty_config_preserves_original_model_and_level(self):
        sid = self.closed("restore")
        self.config({})
        visible = self.board("resume", sid)["executor"]
        self.config(self.routes)
        out = self.board(*self.dispatch(sid))
        self.assertEqual("pair", visible["profile"])
        self.assertEqual("max", out["executor"]["reasoning_level"])
        self.assertEqual(["two"], [row[2]["model"] for row in self.api.requests])

    def test_preflight_validates_all_ids_and_aliases_without_writes(self):
        a, b = self.closed("first"), self.closed("second")
        active = self.board("open", "--name", "busy")["session_id"]
        before = self.log(a).read_bytes()
        for invalid in ("missing", a, "first", active):
            with self.subTest(invalid=invalid):
                p = self.cli("board", "resume", a, invalid, b, "--json", code=1)
                self.assertEqual(before, self.log(a).read_bytes())
                result = json.loads(p.stdout)
                self.assertEqual([], result["boards"])
                self.assertEqual(invalid, result["failed"][0]["id"])
                self.assertTrue(result["failed"][0]["error"])
                self.assertEqual([a, b], result["retry"])
        out = self.board("resume", a, b)
        self.assertEqual([a, b], [i["session_id"] for i in out["boards"]])

    def test_mid_batch_error_reports_successes_and_retry(self):
        a, b, c = [self.closed(name) for name in ("first", "second", "third")]
        path = self.log(b)
        saved = path.rename(path.with_suffix(".saved"))
        path.mkdir()
        try:
            p = self.cli("board", "resume", a, b, c, "--json", code=1)
            result = json.loads(p.stdout)
            self.assertEqual([a, c], [i["session_id"] for i in result["boards"]])
            self.assertEqual(b, result["failed"][0]["id"])
            self.assertEqual([b], result["retry"])
        finally:
            path.rmdir()
            saved.rename(path)
        self.assertEqual("open", self.board("resume", *result["retry"])["state"])
        self.assertEqual([], self.api.requests)


if __name__ == "__main__":
    unittest.main()
