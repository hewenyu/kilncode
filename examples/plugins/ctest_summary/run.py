#!/usr/bin/env python3
"""An ordinary one-shot plugin. Return a test verdict even if tests failed."""
import json
import subprocess
import sys

args = json.load(sys.stdin)
command = ["ctest", "--test-dir", "build", "--output-on-failure", "--no-tests=error"]
if args.get("regex"):
    command.extend(["-R", args["regex"]])
proc = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                      stderr=subprocess.STDOUT, text=True, errors="replace")
result = {"passed": proc.returncode == 0, "exit": proc.returncode,
          "summary": proc.stdout[-(650 if proc.returncode == 0 else 5000):]}
print(json.dumps(result, ensure_ascii=False))
sys.exit(0 if result["passed"] else 1)
