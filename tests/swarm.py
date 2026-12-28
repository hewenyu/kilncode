"""Actual forked L2 units coordinated by a single L1 process."""
import json
from pathlib import Path
import threading
import unittest

from support import CLI, answer, anthropic, call, outputs, profiles, use


class Swarm(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))

    def test_three_parallel_executors_in_one_tree_and_cross_protocol(self):
        members = ["lint", "build", "publish"]
        all_started = threading.Barrier(3, timeout=5)
        release = threading.Event()
        self.addCleanup(release.set)
        tasks = [{"name": k, "task": "work " + k, "files": [k + ".txt"]} for k in members]
        tasks[1].update(profile="pair", reasoning_level="max")
        reports = []

        def respond(body):
            if "messages" in body:
                if len(body["messages"]) == 1:
                    return anthropic(use("spawn_unit", {"units": tasks}))
                reply = json.loads(body["messages"][-1]["content"][0]["content"])
                self.assertEqual(reply["messages"][0]["content"], "signed")
                reports.extend(reply["reports"])
                return anthropic(text="wave done")
            self.assertNotIn("unrelated L1 detail", json.dumps(body))
            names = {t["name"] for t in body["tools"]}
            self.assertEqual(names, {"read_file", "edit_file", "unit_send", "unit_receive"})
            member = body["input"][0]["content"].split()[1]
            out = outputs(body)
            if member == "build":
                self.assertEqual(body["reasoning"]["effort"], "xhigh")
            else:
                self.assertNotIn("reasoning", body)
            if not out:
                all_started.wait()
                self.assertTrue(release.wait(6))
                if member == "lint":
                    return answer(call("unit_send", {"to": "publish", "content": "checks passed"}))
                if member == "publish":
                    return answer(call("unit_receive", {"wait_seconds": 4}))
                return answer(call("unit_send", {"to": "leader", "content": "signed"}))
            if len(out) == 1:
                if member == "publish":
                    self.assertEqual(json.loads(out[0])[0]["content"], "checks passed")
                return answer(call("edit_file", {"path": member + ".txt", "new_str": member}, "edit"))
            return answer(text="finished " + member)

        self.api.respond = respond
        self.env.pop("NO_COLOR", None)
        w = self.window("leader", "--commander", "budget", "--max-concurrent-units", "3")
        w.send("/swarm unrelated L1 detail")
        self.wait(lambda: len(self.api.requests) == 4)
        snap = self.rpc("leader")
        self.assertEqual(len(snap["active_units"]), 3)
        w.expect("蜂群", timeout=3)
        for member in members:
            w.expect(member, timeout=2)
        self.assertEqual(snap["routing"]["commander"]["protocol"], "anthropic_messages")
        self.assertTrue(all(u["protocol"] == "openai_responses" for u in snap["active_units"]))
        release.set()
        w.expect("wave done", 10)
        w.expect("leader ›")
        self.assertEqual(self.rpc("leader")["active_units"], [])
        self.assertEqual([r["ok"] for r in reports], [True, True, True])
        self.assertFalse(list(Path(snap["socket"]).parent.glob("leader.wave-*")))
        self.assertEqual(len(json.loads(self.cli("sessions", "--json").stdout)), 4)
        for n, member in enumerate(members):
            actor = f"leader/wave-01/unit-{n+1}"
            report = reports[n]
            path = member + ".txt"
            self.assertEqual((self.root / path).read_text(), member)
            self.assertEqual(report["actor"], actor)
            self.assertEqual(report["changes"], [path])
            self.assertEqual(self.events(actor)[-1]["type"], "subagent_result")
            self.assertEqual(json.loads(self.cli("journal", actor, "--json").stdout)[0]["path"], path)
        self.cli("rollback", reports[1]["actor"])
        self.assertFalse((self.root / "build.txt").exists())
        self.assertTrue((self.root / "lint.txt").exists())

    def test_limits_invalid_assignments_and_forbidden_grandchildren(self):
        self.sequence(
            answer(call("spawn_unit", {"units": [{"task": "a"}, {"task": "b"}, {"task": "c"}]})),
            answer(call("spawn_unit", {"units": [{"task": "a", "files": ["A"]}, {"task": "b", "files": ["a"]}]})),
            answer(call("spawn_unit", {"task": "bad", "profile": "locked"})),
            answer(call("spawn_unit", {"task": "bad", "profile": "pair", "reasoning_level": "off"})),
            answer(call("spawn_unit", {"task": "valid", "files": ["a"]})),
            answer(call("spawn_unit", {"task": "illegal"}, "x"),
                   call("corps_send", {"to": "other", "content": "test"}, "y"),
                   call("edit_file", {"path": "b", "new_str": "bad"}, "z")),
            answer(text="stopped"),
            answer(text="problem reported"))
        self.cli("--name", "chief", "--max-concurrent-units", "2", "check limits")
        out = outputs(self.api.requests[-1][2])
        self.assertEqual(len(out), 5)
        for reason, result in zip(["active_slots", "conflicting file ownership", "candidate", "high, max",
                                   '"ok":false'], out):
            self.assertIn(reason, result)
        self.assertEqual(json.loads(out[0])["active_slots"], [])
        self.assertFalse(json.loads(out[-1])["reports"][0]["ok"])
        self.assertFalse((self.root / "b").exists())
        results = outputs(self.api.requests[-2][2])
        self.assertEqual(len(results), 3)
        self.assertTrue(all("denied" in r for r in results))
        self.assertEqual(self.rows()[0]["wave"], 1)

    def test_child_failure_stays_local_and_rework_has_fresh_id(self):
        self.sequence(answer(call("spawn_unit", {"task": "flaky"})),
                      *[(503, {"error": "temporary"})] * 5,
                      answer(call("spawn_unit", {"task": "rework"})),
                      answer(text="new success"), answer(text="recovered"))
        self.cli("--name", "parent", "swarm", "finish")
        self.assertEqual([b["model"] for _, _, b in self.api.requests],
                         ["two", *(["none"] * 5), "two", "none", "two"])
        failed = json.loads(outputs(self.api.requests[6][2])[0])
        self.assertEqual(failed["tool_status"], "error")
        self.assertTrue(failed["reports"][0]["upstream_failed"])
        self.assertNotIn("flaky", json.dumps(self.api.requests[7][2]))
        self.assertEqual(self.events("parent/wave-02/unit-1")[-1]["payload"]["summary"], "new success")
        self.assertEqual(self.events("parent/wave-01/unit-1")[-1]["payload"]["ok"], False)
        self.assertEqual(self.rows()[0]["status"], "idle")

    def test_unit_approval_and_user_abort_cascade(self):
        lead = self.window("lead", "--mode", "auto")
        yes = answer(text='{"decision":"allow","reason":"ok"}')
        no = answer(text='{"decision":"reject","reason":"hold"}')
        self.sequence(answer(call("spawn_unit", {"task": "write value"})), yes,
                      answer(call("edit_file", {"path": "done", "new_str": "yes"})), no,
                      answer(text="worker finished"), answer(text="leader finished"))
        lead.send("start")
        lead.expect("裁决 [1/2/3]")
        state = self.rpc("lead")
        req = state["pending_approvals"][0]
        self.assertEqual(req["actor"], "lead/wave-01/unit-1")
        self.rpc("lead", "resolve_approval", approval_id=req["approval_id"], decision="allow_once")
        lead.expect("leader finished")
        lead.expect("lead ›")
        self.assertEqual((self.root / "done").read_text(), "yes")
        self.sequence(answer(call("spawn_unit", {"task": "long command"})), yes,
                      answer(call("shell", {"command": "touch started; sleep 4; touch unexpected"})), yes)
        lead.send("second")
        self.wait(lambda: (self.root / "started").exists())
        self.rpc("lead", "control", action="pause")
        self.wait(lambda: not self.rpc("lead")["active_units"])
        self.assertEqual(self.rpc("lead")["status"], "paused")
        self.rpc("lead", "control", action="resume")
        self.assertEqual(self.rpc("lead")["pending_approvals"], [])
        self.assertFalse((self.root / "unexpected").exists())

    def test_unit_timeout_releases_lease(self):
        self.sequence(answer(call("spawn_unit", {"task": "slow", "timeout_sec": 1})),
                      answer(call("shell", {"command": "sleep 5; touch unexpected"})),
                      answer(call("shell", {"command": "printf free"})), answer(text="done"))
        self.cli("--name", "timed", "check")
        self.assertIn("timed out", outputs(self.api.requests[-1][2])[0])
        self.assertIn("free", outputs(self.api.requests[-1][2])[-1])
        self.assertFalse((self.root / "unexpected").exists())

    def test_resume_after_leader_halt_keeps_completed_wave(self):
        self.sequence(answer(call("spawn_unit", {"task": "make a single change"})),
                      answer(call("edit_file", {"path": "value", "new_str": "one"})), answer(text="worker done"),
                      *[(503, {"error": "lost network"})] * 5,
                      answer(text="verified on resume"))
        self.cli("--name", "chief", "swarm", "write once", code=3)
        self.assertEqual(self.rows("chief")[0]["status"], "halted")
        self.assertIn("verified on resume", self.cli("resume", "chief").stdout)
        self.assertEqual(self.rows("chief")[0]["wave"], 1)
        self.assertEqual(len(json.loads(self.cli("journal", "chief", "--json").stdout)), 1)
        self.assertIn("worker done", outputs(self.api.requests[-1][2])[-1])
        self.assertNotIn("MUST call spawn_unit", self.api.requests[-1][2]["instructions"])

    def test_large_unit_mail_consumes_only_complete_rows(self):
        notes = ["a" * 13000, "b" * 13000]
        tasks = [{"name": i, "task": i, "files": []} for i in ("sender", "reader")]

        def respond(body):
            who = body["input"][0]["content"]
            out = outputs(body)
            if who == "start":
                if not out:
                    return answer(call("spawn_unit", {"units": tasks}))
                return answer(text="all done")
            if who == "sender":
                if not out:
                    return answer(call("unit_send", {"to":"reader", "content":"x" * 25000}, "huge"),
                                  *[call("unit_send", {"to":"reader", "content":s}, str(n))
                                    for n,s in enumerate(notes)])
                self.assertIn("too large", out[0])
                return answer(text="sent")
            if not out:
                return answer(call("unit_receive", {"wait_seconds": 3}, "r1"),
                              call("unit_receive", {"wait_seconds": 3}, "r2"),
                              call("unit_receive", {}, "r3"))
            self.assertEqual([r["content"] for item in out for r in json.loads(item)], notes)
            self.assertEqual(json.loads(out[-1]), [])
            return answer(text="received")

        self.api.respond = respond
        self.cli("swarm", "start")

    def test_parent_drains_every_mutation_and_final_report(self):
        self.sequence(answer(call("spawn_unit", {"task":"generate"})),
                      answer(call("shell", {"command":
                        "i=0; while [ $i -lt 320 ]; do echo data > file-$i; i=$((i+1)); done"})),
                      answer(text="bulk report"), answer(text="ok"))
        self.cli("--name", "bulk", "swarm", "same directory")
        report = json.loads(outputs(self.api.requests[-1][2])[-1])["reports"][0]
        self.assertEqual(report["summary"], "bulk report")
        self.assertEqual(len(report["changes"]), 320)
        self.assertEqual(len(self.rows("bulk")[0]["changes"]), 320)

    def test_concurrent_swarms_with_identical_unit_names_are_isolated(self):
        barrier = threading.Barrier(4, timeout=8)
        def respond(body):
            prompt = body["input"][0]["content"]
            out = outputs(body)
            if prompt in ("one","two"):
                if out:
                    self.assertTrue(all(r["ok"] for r in json.loads(out[-1])["reports"]))
                    return answer(text="team " + prompt + " ready")
                return answer(call("spawn_unit", {"units": [
                    {"name": role, "task": prompt + " " + role, "files": []}
                    for role in ("sender","receiver")
                ]}))
            team, role = prompt.split()
            if not out:
                barrier.wait()
                if role == "sender":
                    return answer(call("unit_send", {"to":"receiver","content":team}))
                return answer(call("unit_receive", {"wait_seconds":5}))
            if role == "receiver":
                self.assertEqual([note["content"] for note in json.loads(out[-1])],[team])
            return answer(text="finished")
        self.api.respond = respond
        one, two = self.window("team-one"), self.window("team-two")
        one.send("/swarm one")
        two.send("/swarm two")
        one.expect("team one ready", 12)
        two.expect("team two ready", 12)

    def test_competing_waves_report_conflicts_and_can_undo_by_worker(self):
        leaders = ["build-one", "build-two"]
        files = ["a.txt", "b.txt"]
        for path in files:
            (self.root / path).write_text("original\n")
        ready = threading.Barrier(len(leaders) * len(files), timeout=8)
        edits, reports = {}, {}

        def respond(body):
            prompt = body["input"][0]["content"]
            out = outputs(body)
            if prompt in leaders:
                if not out:
                    tasks = [{"task": prompt + " " + path, "files": [path]} for path in files]
                    return answer(call("spawn_unit", {"units": tasks}))
                reports[prompt] = json.loads(out[0])["reports"]
                return answer(text="reported " + prompt)
            owner, path = prompt.split()
            if not out:
                return answer(call("read_file", {"path": path}))
            if len(out) == 1:
                self.assertIn("original", out[0])
                ready.wait()  # All four readers saw the same initial versions.
                return answer(call("edit_file", {"path": path, "old_str": "original", "new_str": owner}, "edit"))
            edits[owner, path] = out[-1]
            return answer(text="returned")

        self.api.respond = respond
        windows = {name: self.window(name) for name in leaders}
        for name, win in windows.items():
            win.send(name)
        for name, win in windows.items():
            win.expect("reported " + name, 15)
        history = json.loads(self.cli("journal", "--json").stdout)
        self.assertEqual(len(history), len(files))
        for index, path in enumerate(files):
            winner = (self.root / path).read_text().strip()
            self.assertIn(winner, leaders)
            actor = next(row["actor"] for row in history if row["path"] == path)
            self.assertEqual(actor, f"{winner}/wave-01/unit-{index + 1}")
            for name in leaders:
                self.assertEqual(reports[name][index]["ok"], winner == name)
                if name != winner:
                    for expected in ("CAS conflict", "last_actor=" + actor, "-original", "+" + winner):
                        self.assertIn(expected, edits[name, path])
            self.cli("rollback", actor)
            self.assertEqual((self.root / path).read_text(), "original\n")

    def test_single_executor_crash_isolates_sibling(self):
        def respond(body):
            prompt = body["input"][0]["content"]
            out = outputs(body)
            if prompt == "isolate":
                if not out:
                    return answer(call("spawn_unit", {"units": [
                        {"name": "crasher", "task": "crash"},
                        {"name": "healthy", "task": "healthy", "files": ["good.txt"]}
                    ]}))
                reports = {r["name"]: r for r in json.loads(out[0])["reports"]}
                self.assertFalse(reports["crasher"]["ok"])
                self.assertFalse(reports["crasher"]["process_ok"])
                self.assertTrue(reports["healthy"]["ok"])
                self.assertEqual((self.root / "good.txt").read_text(), "alive")
                return answer(text="isolated")
            if prompt == "crash":
                if not out:
                    return answer(call("shell", {"command": "kill -9 $PPID"}))
                return answer(text="unreachable")
            if not out:
                return answer(call("edit_file", {"path": "good.txt", "new_str": "alive"}))
            return answer(text="healthy done")

        self.api.respond = respond
        res = self.cli("--name", "iso", "isolate")
        self.assertIn("isolated", res.stdout)
        row, = [e["payload"] for e in self.events("iso") if e["type"] == "tool_result"]
        reports = {r["name"]: r for r in json.loads(row["content"])["reports"]}
        self.assertFalse(reports["crasher"]["ok"])
        self.assertFalse(reports["crasher"]["process_ok"])
        self.assertTrue(reports["healthy"]["ok"])
        self.assertEqual((self.root / "good.txt").read_text(), "alive")

    def test_stale_wave_dir_and_orphan_log_cleanup(self):
        self.sequence(answer(call("spawn_unit", {"task": "work"})),
                      answer(text="done"), answer(text="ok"))
        self.cli("--name", "wavelead", "swarm", "check stale")
        run = next(self.home.glob("workspaces/*/run"))
        sessions = run.parent / "sessions"
        stale = run / "wavelead.wave-01"
        stale.mkdir()
        (stale / "unit-1.inbox.jsonl").write_text('{"id":"ghost","content":"old"}\n')
        orphan = sessions / "orphan-one.jsonl"
        orphan.write_text('{"seq":1,"actor":"orphan-one","corps_id":"orphan-one","type":"session_meta","payload":{"session_id":"s-orphan"}}\n')
        cleaned = json.loads(self.cli("clean", "--json").stdout)["cleaned"]
        self.assertIn("wavelead", cleaned)
        self.assertIn("orphan-one", cleaned)
        self.assertFalse(stale.exists())
        self.assertFalse(orphan.exists())

    def test_rejected_swarm_turn_marks_assistant_output_non_final(self):
        # F-18: A rejected /swarm turn must NOT mark assistant_output final=true
        # and must NOT pollute meta["summary"] or break subsequent resume.
        self.sequence(answer(text="premature unswarmed reply"),
                      answer(call("spawn_unit", {"task": "actual work"})),
                      answer(text="unit done"),
                      answer(text="real swarm summary"))
        res = self.cli("--name", "rej", "swarm", "must dispatch", code=1)
        self.assertIn("did not complete a successful wave", res.stderr)
        outputs_ev = [e["payload"] for e in self.events("rej") if e["type"] == "assistant_output"]
        self.assertEqual(len(outputs_ev), 1)
        self.assertFalse(outputs_ev[0]["final"])
        self.assertEqual(self.rows("rej")[0]["summary"], "")
        ok = self.cli("resume", "rej", "follow up")
        self.assertIn("real swarm summary", ok.stdout)
        self.assertEqual(self.rows("rej")[0]["summary"], "real swarm summary")

    def test_partial_failure_wave_completes_after_verification_but_not_validation_error(self):
        # F-18: Partial-failure wave (status == "error" with reports) completes once
        # commander runs a verification tool; validation-only spawn_unit errors do NOT.
        (self.root / "check.txt").write_text("verified\n")

        def respond(body):
            prompt = body["input"][0]["content"]
            out = outputs(body)
            if prompt == "partial goal":
                if not out:
                    return answer(call("spawn_unit", {"units": [
                        {"name": "okunit", "task": "okunit", "files": ["good.txt"]},
                        {"name": "badunit", "task": "badunit", "max_turns": 1},
                    ]}))
                if len(out) == 1:
                    return answer(call("read_file", {"path": "check.txt"}))
                return answer(text="verified partial wave")
            if prompt == "okunit":
                if not out:
                    return answer(call("edit_file", {"path": "good.txt", "new_str": "yes"}))
                return answer(text="okunit finished")
            return answer(call("read_file", {"path": "."}))

        self.api.respond = respond
        res = self.cli("--name", "part", "swarm", "partial goal")
        self.assertIn("verified partial wave", res.stdout)
        self.assertEqual((self.root / "good.txt").read_text(), "yes")

        # Negative counterexample: validation-only error (exceeding slots) + read_file
        # must still be rejected by the /swarm completion gate.
        self.sequence(
            answer(call("spawn_unit", {"units": [{"task": "a"}, {"task": "b"}]})),
            answer(call("read_file", {"path": "check.txt"})),
            answer(text="trying to bypass gate"),
        )
        bad = self.cli("--name", "bypass", "--max-concurrent-units", "1", "swarm", "try bypass",
                       code=1)
        self.assertIn("did not complete a successful wave", bad.stderr)
        ev = [e["payload"] for e in self.events("bypass") if e["type"] == "assistant_output"]
        self.assertFalse(ev[-1]["final"])


if __name__ == "__main__":
    unittest.main()
