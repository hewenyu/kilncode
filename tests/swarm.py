"""Actual forked L2 units coordinated by a single L1 process."""
import json
from pathlib import Path
import threading
import unittest

from support import CLI, answer, anthropic, call, outputs, profiles, use, wire_dev_texts, wire_system_text, wire_user_prompts


class Swarm(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))

    def test_long_assignment_uses_measured_files_instead_of_a_cut_off_report(self):
        brief = "检查工时统计并处理跨日记录" * 24
        summary = "已写入文件。\n## 详细说明\n" + "参数与边界。" * 45
        task = {"task": brief, "files": ["worklog.py"], "name": "impl"}
        self.sequence(answer(call("spawn_unit", task)),
                      answer(call("edit_file", {"path": "worklog.py", "new_str": "pass"})),
                      answer(text=summary), answer(text="verified"))
        r = self.cli("--name", "brief", "--executor", "pair", "--executor-effort", "max", "swarm", brief)
        status = self.cli("status", "brief").stdout
        self.assertIn("已分配  impl  worklog.py", r.stderr)
        self.assertIn("成功  impl  已改 worklog.py", r.stderr)
        self.assertIn("执行模型  two · max", status)
        for view in [r.stderr, status]:
            self.assertNotIn("[truncated]", view)
            self.assertNotIn("## 详细说明", view)
            self.assertIn("worklog.py", view)
        self.assertIn("## 详细说明", self.rows("brief")[0]["last_units"][0]["summary"])

    def test_discovery_does_not_delegate_model_selection(self):
        url = self.env.pop("KILNCODE_BASE_URL") + "/v1"
        self.env.pop("KILNCODE_API_KEY")
        self.config({})
        self.api.get_respond = lambda *_: (200, {"data": [{"id": model} for model in ("lead", "worker", "other")]})
        self.sequence(answer(call("spawn_unit", {"units": [
                          {"task": "inspect", "files": [], "profile": "other", "reasoning_level": "high"}]})),
                      answer(text="checked"), answer(text="complete"))
        w = self.window("fresh")
        for text, expected in [("", "选择服务预设"), ("自定义服务 (OpenAI", "Base URL"),
                               (url, "输入 API 密钥"), ("mock-discovery-key", "选择模型"),
                               ("lead", "选择推理强度"), ("high", "确认提供商"),
                               ("单独配置执行模型", "选择模型"), ("worker", "选择推理强度"),
                               ("low", "确认提供商"), ("调整上下文窗口", "256K"),
                               ("256K", "80%"), ("80%", "上下文窗口"),
                               ("128K", "80%"), ("80%", "确认提供商"),
                               ("", "已保存")]:
            w.send(text)
            w.expect(expected)
        self.assertEqual(self.rpc("fresh")["routing"]["executor"]["model"], "worker")
        w.send("/swarm inspect")
        w.expect("complete")
        _, lead, worker, final = [body for _, _, body in self.api.requests]
        self.assertEqual((worker["model"], worker["reasoning"]["effort"]), ("worker", "low"))
        self.assertNotIn('"other"', wire_system_text(lead))
        task = next(t["parameters"] for t in lead["tools"] if t["name"] == "spawn_unit")
        for spec in (task, task["properties"]["units"]["items"]):
            self.assertTrue({"profile", "reasoning_level"}.isdisjoint(spec["properties"]))
        report, = json.loads(outputs(final)[0])["reports"]
        self.assertEqual((report["profile"], report["reasoning_level"]), ("worker", "low"))

    def test_legacy_dispatch_cannot_override_user_route_or_effort(self):
        data = profiles(self.env["KILNCODE_BASE_URL"])
        data["profiles"]["fast"]["base_url"] += "/unused"
        self.config(data)
        for i, change in enumerate(({"profile": "fast"}, {"reasoning_level": "high"},
                                    {"profile": "missing", "reasoning_level": "wrong"})):
            with self.subTest(change=change):
                self.api.requests.clear()
                self.sequence(answer(call("spawn_unit", {"task": "inspect", **change})),
                              answer(text="checked"), answer(text="complete"))
                self.cli("--name", f"pin{i}", "--executor", "pair", "--executor-effort", "max",
                         "swarm", "inspect")
                self.assertEqual(len(self.api.requests), 3)
                path, _, worker = self.api.requests[1]
                self.assertEqual((path, worker["model"], worker.get("reasoning", {}).get("effort")),
                                 ("/v1/responses", "two", "xhigh"))
                unit, = self.rows(f"pin{i}")[0]["last_units"]
                self.assertEqual((unit["model"], unit["provider"], unit["reasoning_level"]),
                                 ("two", "pair", "max"))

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
            member = wire_user_prompts(body)[0].split()[1]
            out = outputs(body)
            self.assertEqual(body["model"], "none")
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

    def test_snapshot_drains_worker_progress_before_answering(self):
        # Queue a snapshot and worker updates while the commander is descheduled.
        import os
        import signal
        import socket
        import subprocess
        from support import BIN

        ready = threading.Event()
        proceed = threading.Event()

        def respond(body):
            if outputs(body):
                return answer(text="finished")
            if wire_user_prompts(body)[0] == "start":
                return answer(call("spawn_unit", {"name": "watch", "task": "hold"}))
            ready.set()
            self.assertTrue(proceed.wait(8))
            return answer(call("shell", {"command":
                "touch ready; until test -e release; do sleep .05; done"}))

        self.api.respond = respond
        with subprocess.Popen([BIN, "swarm", "--name", "monitor", "start"], cwd=self.root,
                              env=self.env, stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
            try:
                self.assertTrue(ready.wait(8))
                leader = self.rows("monitor")[0]
                self.assertEqual(leader["pid"], proc.pid)
                with socket.socket(socket.AF_UNIX) as client:
                    client.settimeout(6)
                    os.kill(proc.pid, signal.SIGSTOP)
                    try:
                        _, status = os.waitpid(proc.pid, os.WUNTRACED)
                        self.assertTrue(os.WIFSTOPPED(status))
                        proceed.set()
                        self.wait(lambda: (self.root / "ready").exists())
                        client.connect(leader["socket"])
                        client.sendall(b'{"op":"snapshot"}\n')
                    finally:
                        os.kill(proc.pid, signal.SIGCONT)
                    with client.makefile("rb") as stream:
                        row, = json.loads(stream.readline())["active_units"]
                    self.assertEqual((row["status"], row.get("tool")), ("tool_running", "shell"))
            finally:
                proceed.set()
                (self.root / "release").touch()
                _, err = proc.communicate(timeout=10)
            self.assertEqual(proc.returncode, 0, err)

    def test_worker_progress_tracks_dispatch_not_queued_calls(self):
        (self.root / "later.txt").write_text("private-output")
        task = {"name": "check", "task": "verify totals", "context": "private-context"}
        self.sequence(answer(call("spawn_unit", task)),
                      answer(call("edit_file", {"path": "first.txt", "new_str": "private-input"}, "write"),
                             call("shell", {"command": "touch ready; until test -e release; do sleep .05; done"}, "wait"),
                             call("read_file", {"path": "later.txt"}, "read")),
                      answer(text="totals verified"), answer(text="wave complete"))
        win = self.window("progress")
        win.send("/swarm verify")
        try:
            # The entire batch is logged up front. The future read must not replace the running tool.
            self.wait(lambda: (self.root / "ready").exists())
            # The shell can signal readiness before the leader consumes its state frame.
            def shell_snapshot():
                active, = self.rpc("progress")["active_units"]
                self.assertNotEqual(active.get("tool"), "read_file")
                return active if active.get("tool") == "shell" else None

            active = self.wait(shell_snapshot)
            self.assertEqual((active["status"], active.get("tool"), active.get("path")),
                             ("tool_running", "shell", "first.txt"))
            self.assertEqual(active["task"], "verify totals")
            self.assertIn("private-context", wire_user_prompts(self.api.requests[1][2])[0])
            self.assertEqual([(t["name"], t["status"]) for t in active["recent_tools"]],
                             [("edit_file", "ok"), ("shell", "running")])
            self.assertEqual(active["recent_tools"][1]["path"], "")
            self.assertGreater(active["started_ms"], 0)
        finally:
            (self.root / "release").touch()
        win.expect("wave complete")
        done, = self.rpc("progress")["last_units"]
        self.assertEqual((done["tool"], done["status"], done["path"], done["summary"]),
                         ("", "done", "later.txt", "totals verified"))
        self.assertEqual(done["started_ms"], active["started_ms"])
        self.assertGreaterEqual(done["finished_ms"], done["started_ms"])
        self.assertEqual([t["name"] for t in done["recent_tools"]], ["edit_file", "shell", "read_file"])
        self.assertTrue(all(t["status"] == "ok" and t["duration_ms"] >= 0 for t in done["recent_tools"]))
        self.assertNotIn("later.txt", json.dumps(active))
        for marker in ["private-context", "private-input", "private-output", "until test"]:
            self.assertNotIn(marker, json.dumps([active, done]))

    def test_worker_progress_keeps_only_recent_safe_targets(self):
        paths = [f"part-{n}" for n in range(9)] + ["\x1b[31m" + self.env["KILNCODE_API_KEY"]]
        for path in paths[:-1] + ["\x1b[31m[REDACTED]"]:
            (self.root / path).write_text("private-output")
        self.sequence(answer(call("spawn_unit", {"task": "check parts", "files": []})),
                      answer(*(call("read_file", {"path": path}, str(i)) for i, path in enumerate(paths))),
                      answer(text="checked"), answer(text="verified"))
        self.cli("--name", "recent", "swarm", "verify")
        done, = self.rows("recent")[0]["last_units"]
        self.assertEqual([t["path"] for t in done["recent_tools"]], paths[2:-1] + ["?[31m[REDACTED]"])
        self.assertEqual(done["path"], "?[31m[REDACTED]")
        self.assertNotIn("private-output", json.dumps(done))
        self.assertNotIn("recent_tools", outputs(self.api.requests[-1][2])[0])

    def test_limits_invalid_assignments_and_forbidden_grandchildren(self):
        self.assertIn("candidate", self.cli("models", "--executor", "locked", code=1).stderr)
        self.assertIn("high, max", self.cli("models", "--executor", "pair",
                                            "--executor-effort", "off", code=1).stderr)
        self.sequence(
            answer(call("spawn_unit", {"units": [{"task": "a"}, {"task": "b"}, {"task": "c"}]})),
            answer(call("spawn_unit", {"units": [{"task": "a", "files": ["A"]}, {"task": "b", "files": ["a"]}]})),
            answer(call("spawn_unit", {"task": "bad", "unrecognized": "field"})),
            answer(call("spawn_unit", {"units": [{"task": "bad", "unrecognized": "field"}]})),
            answer(call("spawn_unit", {"task": "valid", "files": ["a"]})),
            answer(call("spawn_unit", {"task": "illegal"}, "x"),
                   call("corps_send", {"to": "other", "content": "test"}, "y"),
                   call("edit_file", {"path": "b", "new_str": "bad"}, "z")),
            answer(text="stopped"),
            answer(text="problem reported"))
        self.cli("run", "--name", "chief", "--max-concurrent-units", "2", "check limits")
        out = outputs(self.api.requests[-1][2])
        self.assertEqual(len(out), 5)
        for reason, result in zip(["active_slots", "conflicting file ownership", "unknown argument", "unknown argument",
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
        pending, = state["active_units"]
        self.assertEqual((pending["status"], pending["tool"], pending["path"]),
                         ("awaiting_approval", "edit_file", "done"))
        self.rpc("lead", "resolve_approval", approval_id=req["approval_id"], decision="allow_once")
        lead.expect("leader finished")
        lead.expect("lead ›")
        self.assertEqual((self.root / "done").read_text(), "yes")
        applied, = self.rpc("lead")["last_units"][0]["recent_tools"]
        self.assertEqual((applied["name"], applied["status"]), ("edit_file", "ok"))
        self.sequence(answer(call("spawn_unit", {"task": "long command"})), yes,
                      answer(call("shell", {"command": "touch started; sleep 4; touch unexpected"})), yes)
        lead.send("second")
        self.wait(lambda: (self.root / "started").exists())
        self.rpc("lead", "control", action="pause")
        self.wait(lambda: not self.rpc("lead")["active_units"])
        self.assertEqual(self.rpc("lead")["status"], "paused")
        paused, = self.rpc("lead")["last_units"]
        self.assertEqual((paused["tool"], paused["recent_tools"][-1]["status"]), ("", "interrupted"))
        self.rpc("lead", "control", action="resume")
        self.assertEqual(self.rpc("lead")["pending_approvals"], [])
        self.assertFalse((self.root / "unexpected").exists())

    def test_unit_timeout_releases_lease(self):
        self.sequence(answer(call("spawn_unit", {"task": "slow", "timeout_sec": 1})),
                      answer(call("shell", {"command": "sleep 5; touch unexpected"})),
                      answer(call("shell", {"command": "printf free"})), answer(text="done"))
        self.cli("run", "--name", "timed", "check")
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
        self.assertNotIn("MUST call spawn_unit", wire_dev_texts(self.api.requests[-1][2])[-1])

    def test_large_unit_mail_consumes_only_complete_rows(self):
        notes = ["a" * 13000, "b" * 13000]
        tasks = [{"name": i, "task": i, "files": []} for i in ("sender", "reader")]

        def respond(body):
            who = wire_user_prompts(body)[0]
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
            prompt = wire_user_prompts(body)[0]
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
            prompt = wire_user_prompts(body)[0]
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
            prompt = wire_user_prompts(body)[0]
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
        res = self.cli("run", "--name", "iso", "isolate")
        self.assertIn("isolated", res.stdout)
        row, = [e["payload"] for e in self.events("iso") if e["type"] == "tool_result"]
        reports = {r["name"]: r for r in json.loads(row["content"])["reports"]}
        self.assertFalse(reports["crasher"]["ok"])
        self.assertFalse(reports["crasher"]["process_ok"])
        self.assertTrue(reports["healthy"]["ok"])
        failed, healthy = self.rows("iso")[0]["last_units"]
        self.assertEqual((failed["tool"], failed["recent_tools"][-1]["status"]), ("", "error"))
        self.assertEqual((healthy["path"], healthy["recent_tools"][-1]["status"]), ("good.txt", "ok"))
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
        cleaned = json.loads(self.cli("clean", "--all", "--json").stdout)["cleaned"]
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
            prompt = wire_user_prompts(body)[0]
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

    def test_parallel_spawn_calls_and_units_use_one_wave(self):
        tasks = [{"task": name, "name": name, "files": []} for name in ("d", "a", "c", "b")]
        for label, calls in [
            ("array", [call("spawn_unit", {"units": tasks}, "all")]),
            ("separate", [call("spawn_unit", task, task["name"]) for task in tasks]),
        ]:
            with self.subTest(label=label):
                barrier = threading.Barrier(4, timeout=5)
                lock = threading.Lock()
                active = peak = 0

                def respond(body):
                    nonlocal active, peak
                    if body["model"] == "two":
                        return answer(text="done") if outputs(body) else answer(*calls)
                    member = wire_user_prompts(body)[0]
                    with lock:
                        active += 1
                        peak = max(peak, active)
                    try:
                        barrier.wait()
                    except threading.BrokenBarrierError:
                        pass  # Return even on serial execution to observe the actual wave count.
                    finally:
                        with lock:
                            active -= 1
                    return answer(text="checked " + member)

                self.api.respond = respond
                self.cli("--name", label, "--max-concurrent-units", "4", "swarm", "inspect")
                self.assertEqual((peak, self.rows(label)[0]["wave"], barrier.broken), (4, 1, False))
                ids = [c["call_id"] for c in calls]
                assignments = [e["payload"] for e in self.events(label) if e["type"] == "subagent_spawn"]
                self.assertEqual([a["call_id"] for a in assignments], ids if label == "separate" else ids * 4)
                history = self.api.requests[-1][2]["input"]
                self.assertEqual([i["call_id"] for i in history if i.get("type") == "function_call"], ids)
                results = [i for i in history if i.get("type") == "function_call_output"]
                self.assertEqual([i["call_id"] for i in results], ids)
                for result in results:
                    report = json.loads(result["output"])
                    self.assertEqual(report["wave"], "wave-01")
                    names = [t["name"] for t in tasks] if label == "array" else [result["call_id"]]
                    self.assertEqual([r["summary"] for r in report["reports"]],
                                     ["checked " + name for name in names])

    def test_unsafe_spawn_batches_rejected_before_any_work(self):
        first = call("spawn_unit", {"task": "one", "files": ["x"]}, "first")
        second = call("spawn_unit", {"task": "two", "files": ["y"]}, "second")
        for i, rest in enumerate([
            [call("spawn_unit", {"units": [{"task": "two"}]}, "nested")],
            [call("spawn_unit", {"task": 42}, "invalid")],
            [call("spawn_unit", {"task": "two", "unknown": True}, "unknown")],
            [call("spawn_unit", {"task": "two", "files": [], "required_tools": ["shell"]}, "tools")],
            [call("spawn_unit", {"task": "two", "files": ["x"]}, "overlap")],
            [second, call("spawn_unit", {"task": "three"}, "excess")],
            [call("edit_file", {"path": "oops", "new_str": "bad"}, "write"), second],
        ]):
            with self.subTest(calls=rest):
                name = f"unsafe{i}"
                self.api.requests.clear()
                self.api.respond = lambda b: (answer(first, *rest) if b["model"] == "two" and not outputs(b)
                                              else answer(text="stopped"))
                run = self.cli("--name", name, "--max-concurrent-units", "2", "swarm", "inspect", code=1)
                self.assertIn("did not complete a successful wave", run.stderr)
                self.assertEqual(run.stderr.count("single spawn_unit with a units array"), 1)
                self.assertEqual([b["model"] for _, _, b in self.api.requests], ["two", "two"])
                self.assertFalse((self.root / "oops").exists())
                self.assertNotIn("subagent_spawn", [e["type"] for e in self.events(name)])
                replies = outputs(self.api.requests[-1][2])
                self.assertEqual(len(replies), len(rest) + 1)
                for reply in replies:
                    self.assertIn("single spawn_unit with a units array", reply)
                if any(c["name"] == "edit_file" for c in rest):
                    self.assertIn("Mixed", replies[0])

    def test_split_wave_reports_isolate_mail_changes_and_failure(self):
        def respond(body):
            if "messages" in body:
                if len(body["messages"]) == 1:
                    return anthropic(use("spawn_unit", {"task": "good", "files": ["good.txt"]}, "one"),
                                     use("spawn_unit", {"task": "bad", "max_turns": 1}, "two"))
                return anthropic(text="premature success")
            if wire_user_prompts(body)[0] == "bad":
                return answer(call("unit_send", {"to": "leader", "content": "failed"}))
            if not outputs(body):
                return answer(call("unit_send", {"to": "leader", "content": "done"}, "note"),
                              call("edit_file", {"path": "good.txt", "new_str": "yes"}, "write"))
            return answer(text="good result")

        self.api.respond = respond
        run = self.cli("--name", "partial", "--commander", "budget", "swarm", "inspect", code=1)
        self.assertIn("max_turns reached", run.stderr)
        self.assertNotIn('"reports":', run.stderr)
        blocks = self.api.requests[-1][2]["messages"][-1]["content"]
        tool_blocks = [b for b in blocks if b.get("type") == "tool_result"]
        self.assertEqual(blocks[:len(tool_blocks)], tool_blocks)
        self.assertEqual([(b["tool_use_id"], b["is_error"]) for b in tool_blocks], [("one", False), ("two", True)])
        reports = [json.loads(b["content"]) for b in tool_blocks]
        self.assertEqual([[m["content"] for m in r["messages"]] for r in reports], [["done"], ["failed"]])
        self.assertEqual([r["reports"][0]["ok"] for r in reports], [True, False])
        rows = [e["payload"] for e in self.events("partial") if e["type"] == "tool_result"]
        self.assertEqual([row["changed"] for row in rows], [True, False])
        (self.root / "checked").write_text("verified")
        self.sequence(anthropic(use("read_file", {"path": "checked", "verify_wave": "wave-01"})),
                      anthropic(text="reviewed"))
        self.cli("resume", "partial")

    def test_split_wave_repair_tracks_each_call_without_replay(self):
        self.sequence(answer(call("spawn_unit", {"task": "one"}, "z"), call("spawn_unit", {"task": "two"}, "a")),
                      answer(text="first"), answer(text="second"), answer(text="done"))
        self.cli("--name", "recover", "swarm", "inspect")
        log = next(self.home.glob("workspaces/*/sessions/recover.jsonl"))
        snapshot = log.parent.parent / "run/recover.meta.json"
        events = [json.loads(line) for line in log.read_text().splitlines()]
        reports = [e for e in events if e["type"] == "subagent_result"]
        committed = next(e for e in events if e["type"] == "tool_result")
        for cut, expected in [(reports[0]["seq"], 1), (reports[1]["seq"], 0), (committed["seq"], 0)]:
            with self.subTest(cut=cut):
                log.write_text("".join(json.dumps(e) + "\n" for e in events[:cut]))
                meta = json.loads(snapshot.read_text())
                meta.update(seq=cut, status="tool_running", tool="spawn_unit", unfinished=True, summary="")
                snapshot.write_text(json.dumps(meta))
                self.api.requests.clear()
                self.sequence(answer(text="reviewed"))
                self.cli("resume", "recover", code=expected)
                self.assertEqual(len(self.api.requests), 1)
                rows = [e["payload"] for e in self.events("recover") if e["type"] == "tool_result"]
                self.assertEqual([row["call_id"] for row in rows], ["z", "a"])
                for n, row in enumerate(rows, 1):
                    actor = f"recover/wave-01/unit-{n}"
                    report = json.loads(row["content"])
                    self.assertEqual(report["wave"], "wave-01")
                    if expected and actor != reports[0]["payload"]["actor"]:
                        self.assertEqual((row["status"], report["missing"]), ("unknown", [actor]))
                    else:
                        self.assertEqual((row["status"], report["reports"][0]["actor"]), ("ok", actor))

    def test_spawn_batch_denial_applies_to_every_call(self):
        tasks = [{"task": name} for name in ("first", "second")]
        self.sequence(answer(*(call("spawn_unit", task, task["task"]) for task in tasks)),
                      answer(text='{"decision":"reject","reason":"hold"}'), answer(text="no work"))
        lead = self.window("lead", "--mode", "auto")
        lead.send("inspect")
        lead.expect("裁决 [1/2/3]")
        approval, = self.rpc("lead")["pending_approvals"]
        self.assertEqual(approval["arguments"], {"units": tasks})
        self.rpc("lead", "resolve_approval", approval_id=approval["approval_id"], decision="reject")
        lead.expect("no work")
        rows = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"]
        self.assertEqual([(row["call_id"], row["status"]) for row in rows],
                         [("first", "denied"), ("second", "denied")])
        self.assertEqual([b["model"] for _, _, b in self.api.requests], ["two", "auditor", "two"])

    def test_abort_spawn_batch_settles_all_original_calls(self):
        release = threading.Event()

        def respond(body):
            if body["model"] == "two":
                return answer(call("spawn_unit", {"task": "one"}, "one"),
                              call("spawn_unit", {"task": "two"}, "two"))
            release.wait(10)
            return answer(text="too late")

        self.api.respond = respond
        win = self.window("abort")
        win.send("/swarm inspect")
        try:
            self.wait(lambda: len(self.api.requests) == 3)
            self.rpc("abort", "control", action="abort_tool")
            self.wait(lambda: self.rpc("abort")["status"] == "idle")
        finally:
            release.set()
        self.assertEqual(self.rpc("abort")["active_units"], [])
        rows = [e["payload"] for e in self.events("abort") if e["type"] == "tool_result"]
        self.assertCountEqual([r["call_id"] for r in rows], ["one", "two"])
        for row in rows:
            member, = json.loads(row["content"])["reports"]
            self.assertEqual((row["status"], member["status"], member["call_id"]),
                             ("error", "interrupted", row["call_id"]))


if __name__ == "__main__":
    unittest.main()
