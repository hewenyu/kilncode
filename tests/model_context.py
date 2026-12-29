"""Public context hints are offline, exact and subordinate to user settings."""
import hashlib
import io
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from support import CLI


ROOT = Path(__file__).resolve().parents[1]
SNAPSHOT = ROOT / "config/model-context.json"
UPDATE = ROOT / "tools/update-model-context.py"
MODEL = "deepseek-v4.1-flash"


class ModelContext(CLI):
    def lookup(self, model, **settings):
        self.config({
            "providers": {"lab": {"base_url": self.env["KILNCODE_BASE_URL"]}},
            "profiles": {"private-alias": {"model": model, "provider": "lab", **settings}},
            "roles": {"commander": {"default": "private-alias"},
                      "executor": {"default": "private-alias"},
                      "auditor": {"profile": "private-alias"}},
        })
        before = (self.home / "config.yaml").read_bytes()
        routing = json.loads(self.cli("models").stdout)["routing"]
        self.assertEqual(self.api.requests, [])
        self.assertEqual((self.home / "config.yaml").read_bytes(), before)
        return routing["commander"]["context_limit"], routing["commander"]["compact_ratio"]

    def test_omitted_window_uses_public_model_id_not_profile_alias(self):
        self.assertEqual(self.lookup(MODEL), (1000000, 0.8))
        self.assertEqual(self.lookup(MODEL, compact_ratio=0.7), (1000000, 0.7))

    def test_user_values_override_the_catalog(self):
        self.assertEqual(self.lookup(MODEL, context_limit=256000, compact_ratio=0.9), (256000, 0.9))

    def test_private_ids_never_inherit_a_substring_or_case_insensitive_match(self):
        for model in [f"private/{MODEL}", MODEL + "-private", MODEL.upper()]:
            with self.subTest(model=model):
                self.assertEqual(self.lookup(model), (128000, 0.8))

    def test_boundary_special_and_metadata_keys_match_snapshot_exactly(self):
        models = json.loads(SNAPSHOT.read_text(encoding="utf-8"))["models"]
        keys = list(models)
        samples = [
            keys[0],
            keys[len(keys) // 2],
            keys[-1],
            MODEL,
            next(k for k in keys if ":" in k),
            next(k for k in keys if "@" in k),
            next(k for k in keys if "~" in k),
            next(k for k, v in models.items() if v[1] and k != MODEL),
        ]
        for k in samples:
            with self.subTest(model=k):
                self.assertEqual(self.lookup(k), (models[k][0], 0.8))

        # Top-level JSON keys and special/escaped miss keys must never match as model IDs.
        misses = [
            "source",
            "sha256",
            "models",
            "https://models.dev/api.json",
            f'{MODEL}"',
            f"{MODEL})",
            f"{MODEL}\\u0029",
            "nonexistent-model",
        ]
        for k in misses:
            with self.subTest(miss=k):
                self.assertEqual(self.lookup(k), (128000, 0.8))


class Snapshot(unittest.TestCase):
    def test_snapshot_is_compact_and_retains_disagreement(self):
        self.assertLess(SNAPSHOT.stat().st_size, 240000)
        table = json.loads(SNAPSHOT.read_text(encoding="utf-8"))
        self.assertEqual(table["source"], "https://models.dev/api.json")
        self.assertRegex(table["sha256"], r"^[a-f0-9]{64}$")
        self.assertEqual(table["models"][MODEL], [1000000, True])

    def test_default_update_fetches_only_the_public_catalog(self):
        data = b'{"lab":{"models":{"sample":{"limit":{"context":100000}}}}}'
        with tempfile.TemporaryDirectory() as folder:
            output = Path(folder) / "snapshot.json"
            args = [str(UPDATE), "--output", str(output)]
            with patch.object(sys, "argv", args), patch("urllib.request.urlopen", return_value=io.BytesIO(data)) as get:
                runpy.run_path(str(UPDATE), run_name="__main__")
            get.assert_called_once()
            request, = get.call_args.args
            self.assertEqual(request.full_url, "https://models.dev/api.json")
            self.assertEqual(request.get_method(), "GET")
            self.assertEqual(set(request.headers), {"User-agent", "Accept"})
            self.assertIn("KilnCode", request.get_header("User-agent"))
            self.assertIsNone(request.data)

    def test_local_update_counts_only_valid_context_votes_for_the_exact_id(self):
        def provider(**limits):
            return {"models": {k: {"id": k, "limit": {"context": n, "input": 1000}}
                               for k, n in limits.items()}}

        data = {
            "first": provider(shared=512000, tie=100000, plurality=100000, old=200000,
                              bad=0, huge=16000001, fraction=1000.5, **{"私有/A": 123456}),
            "second": provider(shared=1000000, tie=200000, plurality=100000, old=100000,
                               bad=200000, huge=200000, fraction=200000, **{"私有/a": 80000}),
            "third": provider(shared=512000, plurality=200000),
            "fourth": provider(plurality=300000),
        }
        data["first"]["models"]["old"]["status"] = "deprecated"
        with tempfile.TemporaryDirectory() as folder:
            src = Path(folder) / "api.json"
            dst = Path(folder) / "model-context.json"
            src.write_text(json.dumps(data), encoding="utf-8")
            command = [sys.executable, str(UPDATE), "--input", str(src), "--output", str(dst)]
            subprocess.run(command, check=True, capture_output=True)
            text = dst.read_text(encoding="utf-8")
            self.assertIn("私有/A", text)
            table = json.loads(text)
            self.assertEqual(table["sha256"], hashlib.sha256(src.read_bytes()).hexdigest())
            self.assertEqual(table["models"], {
                "shared": [512000, True], "old": [100000, False], "bad": [200000, False],
                "huge": [200000, False], "fraction": [200000, False],
                "私有/A": [123456, False], "私有/a": [80000, False],
            })
            src.write_text("{}", encoding="utf-8")
            self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)
            self.assertEqual(dst.read_text(encoding="utf-8"), text)


if __name__ == "__main__":
    unittest.main()
