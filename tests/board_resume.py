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

    def test_resume_honors_global_auto_and_validates_session_windows_and_moved_repo(self):
        # F-05: board opened under full must not silently downgrade global permission_mode: auto on resume.
        sid = self.closed("auto-upgrade")
        auto_cfg = profiles(self.env["KILNCODE_BASE_URL"])
        auto_cfg["corps_defaults"] = {"permission_mode": "auto"}
        self.config(auto_cfg)
        resumed = self.board("resume", sid)
        self.assertEqual(resumed["permission_mode"], "auto")
        self.board("close", sid)
        # Explicit --mode full still overrides when requested.
        self.assertEqual(self.board("resume", sid, "--mode", "full")["permission_mode"], "full")
        self.config(self.routes)

        # F-43: corrupt session_windows fail with a clear error instead of a raw JSON exception.
        bad_sid = self.closed("bad-win")
        meta_path = next(self.home.rglob(f"{bad_sid}.meta.json"))
        orig = json.loads(meta_path.read_text())
        pair_target = orig["routing"]["executor"]["target"]
        for bad_windows, expect in (
            (["not-an-object"], "invalid saved session_windows"),
            ({"pair": "bad"}, "invalid saved session_windows"),
            ({"pair": {"target": pair_target}}, "invalid saved context_limit"),
            ({"pair": {"target": pair_target, "context_limit": 8192, "compact_ratio": "bad"}},
             "invalid saved compact_ratio"),
        ):
            with self.subTest(bad_windows=bad_windows):
                meta_path.write_text(json.dumps({**orig, "session_windows": bad_windows}))
                err = self.cli("board", "resume", bad_sid, code=1).stderr
                self.assertIn(expect, err)
        meta_path.write_text(json.dumps(orig))

        # F-27: resuming a board whose repo was moved/replaced fails cleanly without orphan locks.
        other = self.base / "other-res"
        other.mkdir()
        moved_repo = self.base / "moved-res"
        moved_repo.mkdir()
        moved_sid = self.board("open", "--repo", str(moved_repo))["session_id"]
        self.board("close", moved_sid)
        moved_repo.rename(self.base / "relocated-res")
        moved_repo.symlink_to(other, target_is_directory=True)
        err = self.cli("board", "resume", moved_sid, code=1).stderr
        self.assertIn("project directory moved or changed", err)
        other_locks = list(self.home.rglob(f"{moved_sid}.lock"))
        self.assertEqual(len(other_locks), 1)  # Only original workspace lock, never in other.


if __name__ == "__main__":
    unittest.main()
