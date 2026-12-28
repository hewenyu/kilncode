"""Real executor processes, interrupted wave commits and plugin result boundaries."""
import json
import os
import unittest

from support import CLI, answer, call, outputs
import extensions


class Waves(CLI):
    install = extensions.Extensions.install

    def resume_at(self, boundary):
        members = [{"name": name, "task": name, "files": []} for name in ("one", "two")]
        self.sequence(answer(call("spawn_unit", {"units": members}, "dispatch")),
                      answer(text="first report"), answer(text="second report"), answer(text="done"))
        self.cli("--name", "lead", "swarm", "collect reports")
        log = next(self.home.glob("workspaces/*/sessions/lead.jsonl"))
        snapshot = log.parent.parent / "run/lead.meta.json"
        events = [json.loads(line) for line in log.read_text().splitlines()]
        reports = [e for e in events if e["type"] == "subagent_result"]
        committed = next(e for e in events if e["type"] == "tool_result")
        cut = {"missing": reports[0], "complete": reports[1], "committed": committed}[boundary]["seq"]
        log.write_text("".join(json.dumps(e) + "\n" for e in events[:cut]))
        meta = json.loads(snapshot.read_text())
        meta.update(seq=cut, status="tool_running", tool="spawn_unit", unfinished=True,
                    summary="", last_units=[])
        if boundary == "complete":
            # A stale snapshot may also predate wave assignment.
            meta.update(seq=next(e["seq"] for e in events if e["type"] == "tool_call"), wave=0)
        snapshot.write_text(json.dumps(meta))

        self.sequence(answer(text="reviewed"))
        self.cli("resume", "lead", code=1 if boundary == "missing" else 0)
        self.assertEqual(len(self.api.requests), 5)
        self.assertEqual(self.rows("lead")[0]["wave"], 1)
        body = self.api.requests[-1][2]
        self.assertNotIn("MUST call spawn_unit", body["instructions"])
        row, = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"]
        self.assertEqual(row["call_id"], "dispatch")
        report = json.loads(outputs(body)[0])
        self.assertEqual(report["wave"], "wave-01")
        if boundary == "missing":
            self.assertEqual(row["status"], "unknown")
            self.assertEqual(report["missing"], [reports[1]["payload"]["actor"]])
            self.assertEqual(report["reports"], [reports[0]["payload"]])
        else:
            self.assertEqual(row["status"], "ok")
            self.assertCountEqual(report["reports"], [r["payload"] for r in reports])
            if boundary == "committed":
                self.assertEqual(row, committed["payload"])

    def test_complete_reports_survive_interrupted_wave_commit(self):
        self.resume_at("complete")

    def test_partial_reports_name_missing_member_without_mandatory_redispatch(self):
        self.resume_at("missing")

    def test_committed_wave_is_not_rebuilt_twice(self):
        self.resume_at("committed")

    def check_progress(self, order, resume=False):
        replies = []
        for i, ok in enumerate(order):
            replies += [answer(call("spawn_unit", {"task": "try", "max_turns": 1}, f"w{i}")),
                        answer(text="finished") if ok else answer(call("read_file", {"path": "."}))]
        if resume:
            replies.extend([(503, {"error": "retry"})] * 5)
        self.sequence(*replies, answer(text="reviewed"))
        result = self.cli("--name", "lead", "swarm", "try both",
                          code=3 if resume else 0 if any(order) else 1)
        if resume:
            result = self.cli("resume", "lead")
        body = self.api.requests[-1][2]
        rows = [json.loads(out)["reports"][0] for out in outputs(body)]
        self.assertEqual([r["ok"] for r in rows], order)
        for row in rows:
            if not row["ok"]:
                self.assertIn("max_turns", row["summary"])
        if any(order):
            self.assertNotIn("MUST call spawn_unit", body["instructions"])
            self.assertIn("reviewed", result.stdout)
        else:
            self.assertIn("did not complete a successful wave", result.stderr)

    def test_late_failure_preserves_first_success(self):
        self.check_progress([True, False])

    def test_late_failure_preserves_first_success_on_resume(self):
        self.check_progress([True, False], resume=True)

    def test_early_failure_then_success(self):
        self.check_progress([False, True])

    def test_all_waves_failed(self):
        self.check_progress([False, False])

    def test_cancel_signals_all_daemons_and_shell_before_waiting(self):
        # A helper can finish its cleanup only once every peer has received TERM.
        # Serial shutdown would kill at least one of them before this barrier opens.
        helper = """import os, signal, sys, time
from pathlib import Path
name = Path(sys.argv[0]).parent.name if len(sys.argv) == 1 else "shell"
def stop(sig, frame):
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    Path("../" + name + ".term").touch()
    deadline = time.monotonic() + 3
    while not all(Path("../" + n + ".term").exists() for n in ("one", "two", "shell")):
        if time.monotonic() >= deadline:
            sys.exit(1)
        time.sleep(.01)
    Path("../" + name + ".done").touch()
    sys.exit(0)
signal.signal(signal.SIGTERM, stop)
Path("../" + name + ".pid").write_text(str(os.getpid()))
if name != "shell":
    req = json.loads(sys.stdin.readline())
    print(json.dumps({"jsonrpc":"2.0", "id":req["id"], "result":"ready"}), flush=True)
time.sleep(10)
"""
        for name in ("one", "two"):
            self.install(name, helper, mode="daemon", harness={"mutates_files": False})
        (self.base / "wait.py").write_text(helper)
        self.sequence(answer(call("spawn_unit", {"task": "run"})),
                      answer(call("one", {}, "a"), call("two", {}, "b"),
                             call("shell", {"command": "exec python3 ../wait.py shell"}, "c")))
        lead = self.window("lead")
        lead.send("run helpers")
        self.wait(lambda: (self.base / "shell.pid").exists(), timeout=12)
        self.rpc("lead", "control", action="abort_tool")
        self.wait(lambda: not self.rpc("lead")["active_units"], timeout=12)
        for name in ("one", "two", "shell"):
            self.assertTrue((self.base / (name + ".done")).exists(), name)
            with self.assertRaises(ProcessLookupError):
                os.kill(int((self.base / (name + ".pid")).read_text()), 0)

    def check_noisy(self, mode):
        self.install("noisy", """for line in sys.stdin:
    req = json.loads(line)
    print("x" * 20000, file=sys.stderr, flush=True)
    result = {"pid":os.getpid()}
    if "jsonrpc" in req:
        result = {"jsonrpc":"2.0", "id":req["id"], "result":result}
    print(json.dumps(result), flush=True)""", mode=mode, harness={"mutates_files": False})
        self.sequence(answer(call("noisy", {}, "a"), call("noisy", {}, "b")), answer(text="done"))
        self.cli("--name", "lead", "run noisy plugin")
        rows = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"]
        self.assertEqual([row["status"] for row in rows], ["ok", "ok"])
        first, second = [json.loads(row["content"]) for row in rows]
        self.assertTrue(all(row["stderr_truncated"] for row in rows))
        if mode == "daemon":
            self.assertEqual(first["pid"], second["pid"])

    def test_oneshot_diagnostic_truncation_preserves_json(self):
        self.check_noisy("oneshot")

    def test_daemon_diagnostic_truncation_preserves_pid(self):
        self.check_noisy("daemon")

    def test_oversized_protocol_reply_is_still_an_error(self):
        self.install("large", 'print(json.dumps("x" * (1024 * 1024)))',
                     harness={"mutates_files": False})
        self.sequence(answer(call("large", {})), answer(text="done"))
        lead = self.window("lead")
        lead.send("oversized")
        lead.expect("done")
        row, = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"]
        self.assertEqual(row["status"], "error")
        self.assertIn("too large", row["content"])

    def check_plugin_risk(self, retry=None):
        self.install("build_report", """data = json.load(sys.stdin)
if not os.path.exists("../attempt"):
    open("../attempt", "w").close()
    sys.exit(2)
print(json.dumps("done"))""", harness={"mutates_files": False})
        followup = [answer(call("build_report", retry, "retry"))] if retry is not None else []
        self.sequence(answer(call("spawn_unit", {"task": "build report"})),
                      answer(call("build_report", {}, "first")), *followup,
                      answer(text="worker stopped"), answer(text="reviewed"))
        ok = retry == {}
        self.cli("--name", "lead", "swarm", "delegate", code=0 if ok else 1)
        report = json.loads(outputs(self.api.requests[-1][2])[0])["reports"][0]
        self.assertEqual(report["ok"], ok)
        if ok:
            self.assertEqual(report["risks"], [])
        else:
            self.assertTrue(report["process_ok"])
            self.assertIn("build_report", str(report["risks"]))
            self.assertIn("first", str(report["risks"]))

    def test_unresolved_plugin_failure_is_a_failed_wave(self):
        self.check_plugin_risk()

    def test_retry_same_plugin_invocation_clears_risk(self):
        self.check_plugin_risk({})

    def test_different_plugin_arguments_do_not_clear_risk(self):
        self.check_plugin_risk({"different": True})

    def test_failed_exploratory_read_does_not_fail_wave(self):
        self.sequence(answer(call("spawn_unit", {"task": "check existence"})),
                      answer(call("read_file", {"path": "absent"})), answer(text="missing"),
                      answer(text="reviewed"))
        self.cli("--name", "lead", "swarm", "check existence")
        report = json.loads(outputs(self.api.requests[-1][2])[0])["reports"][0]
        self.assertTrue(report["ok"])
        self.assertEqual(report["risks"], [])

    def test_partial_wave_can_finish_after_verification_tool(self):
        members = [{"name": name, "task": name, "files": []} for name in ("one", "two")]
        self.sequence(answer(call("spawn_unit", {"units": members}, "dispatch")),
                      answer(text="first report"), answer(text="second report"), answer(text="done"))
        self.cli("--name", "lead", "swarm", "collect reports")
        log = next(self.home.glob("workspaces/*/sessions/lead.jsonl"))
        snapshot = log.parent.parent / "run/lead.meta.json"
        events = [json.loads(line) for line in log.read_text().splitlines()]
        reports = [e for e in events if e["type"] == "subagent_result"]
        cut = reports[0]["seq"]
        log.write_text("".join(json.dumps(e) + "\n" for e in events[:cut]))
        meta = json.loads(snapshot.read_text())
        meta.update(seq=cut, status="tool_running", tool="spawn_unit", unfinished=True,
                    summary="", last_units=[])
        snapshot.write_text(json.dumps(meta))
        (self.root / "checked.txt").write_text("ok\n")
        self.sequence(answer(call("read_file", {"path": "checked.txt"}, "verify")),
                      answer(text="verified side effects"))
        res = self.cli("resume", "lead", code=0)
        self.assertIn("verified side effects", res.stdout)

    def test_distinct_shell_failure_not_cleared_by_unrelated_shell(self):
        self.sequence(answer(call("spawn_unit", {"task": "build and check"})),
                      answer(call("shell", {"command": "exit 2"}, "fail_cmd")),
                      answer(call("shell", {"command": "echo unrelated"}, "ok_cmd")),
                      answer(text="worker done"), answer(text="reviewed"))
        self.cli("--name", "lead", "swarm", "delegate", code=1)
        report = json.loads(outputs(self.api.requests[-1][2])[0])["reports"][0]
        self.assertFalse(report["ok"])
        self.assertTrue(any("fail_cmd" in r for r in report["risks"]))

    def test_daemon_ignores_notification_and_handles_large_request(self):
        self.install("chatty", """for line in sys.stdin:
    req = json.loads(line)
    print(json.dumps({"jsonrpc":"2.0", "method":"progress", "params":{"pct":50}}), flush=True)
    print(json.dumps({"jsonrpc":"2.0", "id":req["id"], "result":{"len":len(req["params"]["blob"])}}), flush=True)""",
                     mode="daemon", harness={"mutates_files": False})
        blob = "x" * 70000
        self.sequence(answer(call("chatty", {"blob": blob}, "c1")),
                      answer(call("chatty", {"blob": "small"}, "c2")),
                      answer(text="done"))
        self.cli("--name", "lead", "run chatty")
        rows = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"]
        self.assertEqual([r["status"] for r in rows], ["ok", "ok"])
        self.assertEqual(json.loads(rows[0]["content"])["len"], 70000)
        self.assertEqual(json.loads(rows[1]["content"])["len"], 5)


if __name__ == "__main__":
    unittest.main()
