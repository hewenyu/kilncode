#!/usr/bin/env python3
"""Refresh the offline hints from models.dev (MIT, see THIRD_PARTY.md).

Run without arguments to fetch the public catalog, or pass --input api.json.
The snapshot records the full source digest and maps exact, case-sensitive
model IDs to [context tokens, disputed]. No user settings are read.
"""
import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
from urllib.request import Request, urlopen


SOURCE = "https://models.dev/api.json"
OUTPUT = Path(__file__).resolve().parents[1] / "config/model-context.json"


def hints(catalog):
    votes = defaultdict(Counter)
    for provider in catalog.values():
        for name, model in provider["models"].items():
            if (not name or not name.isprintable() or name.strip() != name
                    or len(name.encode("utf-8")) > 512 or model.get("id", name) != name
                    or model.get("status") == "deprecated"):
                continue
            # limit.input and limit.output are separate budgets, not the window.
            context = model.get("limit", {}).get("context")
            if type(context) is int and 64 <= context <= 16_000_000:
                votes[name][context] += 1

    result = {}
    for name, counts in sorted(votes.items()):
        window, count = counts.most_common(1)[0]
        if count * 2 > sum(counts.values()):
            result[name] = [window, len(counts) > 1]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, help="local copy of models.dev/api.json")
    parser.add_argument("--output", type=Path, default=OUTPUT)
    args = parser.parse_args()
    if args.input:
        raw = args.input.read_bytes()
    else:
        request = Request(SOURCE, headers={"User-Agent": "KilnCode-context-updater/1",
                                           "Accept": "application/json"})
        with urlopen(request, timeout=30) as response:
            raw = response.read(32 * 1024 * 1024 + 1)
        if len(raw) > 32 * 1024 * 1024:
            parser.error("catalog exceeds 32 MiB")
    models = hints(json.loads(raw))
    if not models:
        parser.error("no model contexts found, keeping the previous snapshot")
    digest = hashlib.sha256(raw).hexdigest()
    rows = ",\n".join(f'    {json.dumps(name, ensure_ascii=False)}: {json.dumps(pair)}'
                      for name, pair in models.items())
    snapshot = ('{\n'
                f'  "source": "{SOURCE}",\n'
                f'  "sha256": "{digest}",\n'
                '  "models": {\n' + rows + '\n  }\n}\n')
    args.output.write_text(snapshot, encoding="utf-8")
    print(f"{len(models)} exact IDs, {sum(pair[1] for pair in models.values())} disputed")


if __name__ == "__main__":
    main()
