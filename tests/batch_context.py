"""Batch model context lookups use the same offline snapshot as individual profiles."""
import json
from pathlib import Path
import resource
from statistics import median
import unittest

import support
from support import CLI

SNAPSHOT = Path(support.__file__).resolve().parents[1] / "config/model-context.json"


def child_cpu():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


class BatchContext(CLI):
    def setUp(self):
        super().setUp()
        self.models = json.loads(SNAPSHOT.read_text(encoding="utf-8"))["models"]

    def load(self, ids, explicit=None):
        profiles = {f"p{i}": {"model": model, "protocol": "openai_responses",
                              "api_key_env": "KILNCODE_API_KEY", "base_url": self.env["KILNCODE_BASE_URL"]}
                    for i, model in enumerate(ids)}
        if explicit:
            profiles["p0"]["context_limit"] = explicit
        last = f"p{len(ids)-1}"
        self.config({"profiles": profiles,
                     "roles": {"commander": {"default": "p0", "candidates": ["p0"]},
                               "executor": {"default": last, "candidates": [last]},
                               "auditor": {"profile": f"p{len(ids)//2}"}}})

        start = child_cpu()
        result = self.cli("models")
        elapsed = child_cpu() - start
        for row in json.loads(result.stdout)["routing"].values():
            entry = profiles[row["profile"]]
            self.assertEqual(row["model"], entry["model"])
            expected = entry.get("context_limit", self.models.get(entry["model"], [200000])[0])
            self.assertEqual(row["context_limit"], expected, row["model"])
        self.assertFalse(self.api.requests)
        return elapsed

    def test_batch_exact_match_disputed_ids_and_explicit_override(self):
        ids = list(self.models)
        disputed = next(model for model in ids if self.models[model][1])
        private = [f"private/{model}" for model in ids[:500]]
        self.load([ids[0], *private, ids[-1]])
        self.load([disputed, *private, disputed], explicit=654321)
        self.load([ids[-1], *private, disputed + "-private"])

    def test_batch_misses_cost_about_as_much_as_early_hits(self):
        # Measure child CPU, not scheduler delays. Keep the number, size and output
        # of profiles comparable and alternate probes to avoid a cold-start bias.
        known = list(self.models)[:500]
        unknown = ["!" + name for name in known]
        self.assertTrue(set(unknown).isdisjoint(self.models))
        single, hits, misses = [], [], []
        for i in range(6):
            single.append(self.load(unknown[:1]))
            pair = [(hits, known), (misses, unknown)]
            for samples, ids in (reversed(pair) if i % 2 else pair):
                samples.append(self.load(ids))
        times = [median(group) * 1000 for group in (single, hits, misses)]
        print("models CPU ms, one miss %.2f, 500 early hits %.2f, 500 misses %.2f" % tuple(times))
        self.assertLess(times[2], 1.6 * times[1])


if __name__ == "__main__":
    unittest.main()
