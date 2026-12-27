"""Real terminals and concurrent KilnCode processes sharing the mock model endpoint."""
import concurrent.futures
import json
import os
import pty
import select
import signal
import subprocess
import threading
import time
import unittest

import cli as model
from cli import BIN, answer, call, outputs


class Window:
    def __init__(self, env, root, name, *options):
        self.master, slave = pty.openpty()
        self.p = subprocess.Popen([BIN, "--name", name, *options], stdin=slave, stdout=slave, stderr=slave,
                                  cwd=root, env=env, start_new_session=True)
        os.close(slave)
        self.buf = b""
        self.name = name

    def expect(self, needle, timeout=6):
        end = time.monotonic() + timeout
        token = needle.encode()
        while token not in self.buf:
            if time.monotonic() > end or self.p.poll() is not None:
                raise AssertionError(f"{self.name}: no {needle!r} in {self.buf.decode(errors='replace')!r}")
            if select.select([self.master], [], [], 0.1)[0]:
                self.buf += os.read(self.master, 65536)
        head, self.buf = self.buf.split(token, 1)
        return head.decode(errors="replace")

    def send(self, line):
        os.write(self.master, (line + "\n").encode())

    def exit(self):
        if self.p.poll() is None:
            self.send("/exit")
            try:
                self.p.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
        if self.master >= 0:
            os.close(self.master)
            self.master = -1


def split(first="alpha.txt", second="beta.txt"):
    return answer(call("delegate", {"tasks": [
        {"name": "alpha", "task": "do alpha", "files": [first]},
        {"name": "beta", "task": "do beta", "files": [second]},
    ]}))


class Teams(unittest.TestCase):
    setUp = model.CLI.setUp
    tearDown = model.CLI.tearDown
    cli = model.CLI.cli
    events = model.CLI.events
    sequence = model.CLI.sequence

    def window(self, name, *options, root=None):
        root = root or self.base / name
        root.mkdir(exist_ok=True)
        window = Window(self.env, root, name, *options)
        self.addCleanup(window.exit)
        window.expect(name + " ›")
        return window

    def test_three_tuis_live_questions_and_offline_messages(self):
        ci = self.window("ci")
        cd = self.window("cd")
        hub = self.window("hub")
        self.sequence(answer(text="build passed"), answer(text="deploy waiting"))
        ci.send("compile project")
        ci.expect("build passed")
        cd.send("deploy project")
        cd.expect("deploy waiting")
        hub.send("/agents")
        hub.expect("compile project")
        rows = json.loads(self.cli("agents", "--json").stdout)
        self.assertEqual({r["name"] for r in rows if r["online"]}, {"ci", "cd", "hub"})
        hub.send("/status cd")
        hub.expect("deploy waiting")
        self.assertEqual(len(self.api.requests), 2)
        self.sequence(answer(call("shell", {"command": "touch forbidden"})), answer(text="reply to hub"))
        hub.send("@ci what changed?")
        ci.expect("what changed?")
        hub.expect("reply to hub")
        req = self.api.requests[-1][2]
        self.assertEqual({t["name"] for t in req["tools"]}, {"list_files", "search", "read_file"})
        self.assertIn("compile project", req["input"][0]["content"])
        self.assertIn("denied", outputs(req)[0])
        self.assertFalse((self.base / "ci/forbidden").exists())
        hub.send("/msg cd handshake")
        cd.expect("handshake")
        cd.exit()
        self.assertFalse(json.loads(self.cli("agents", "cd", "--json").stdout)[0]["online"])
        hub.send("/msg cd after restart")
        hub.expect("离线")
        reopened = self.window("cd")
        reopened.expect("after restart")
        inbox = json.loads(self.cli("inbox", "cd", "--json").stdout)
        self.assertEqual([m["text"] for m in inbox], ["handshake", "after restart"])
        self.assertEqual(len(self.api.requests), 4)

    def test_name_ownership(self):
        win = self.window("ci")
        p = self.cli("--name", "ci", "hello", code=1)
        self.assertIn("already online", p.stderr)
        win.exit()
        self.assertIn("different workspace", self.cli("--name", "ci", "hello", code=1).stderr)
        self.assertIn("agent name", self.cli("--name", "../bad", "hello", code=1).stderr)
        self.assertEqual(self.api.requests, [])

    def test_parallel_same_workspace_coordination(self):
        started = threading.Barrier(2, timeout=4)

        def respond(body):
            seen = outputs(body)
            prompt = body["input"][0]["content"]
            if prompt == "build both":
                if not seen:
                    return split()
                result = json.loads(seen[-1])
                self.assertEqual(result["messages"][0]["text"], "beta confirms")
                self.assertEqual([r["ok"] for r in result["reports"]], [True, True])
                self.assertEqual((self.root / "alpha.txt").read_text(), "A")
                self.assertEqual((self.root / "beta.txt").read_text(), "B")
                return answer(text="both ready")
            self.assertNotIn("shell", [t["name"] for t in body["tools"]])
            self.assertNotIn("delegate", [t["name"] for t in body["tools"]])
            if not seen:
                started.wait()
            if prompt == "do alpha":
                if not seen:
                    return answer(call("write_file", {"path": "alpha.txt", "content": "A"}),
                                  call("send_message", {"to": "beta", "text": "read alpha"}, "mail"))
                return answer(text="wrote alpha")
            if not seen:
                return answer(call("receive_messages", {"wait_seconds": 3}))
            if len(seen) == 1:
                self.assertEqual(json.loads(seen[0])[0]["text"], "read alpha")
                return answer(call("read_file", {"path": "alpha.txt"}, "r"),
                              call("write_file", {"path": "beta.txt", "content": "B"}, "w"),
                              call("send_message", {"to": "leader", "text": "beta confirms"}, "m"))
            self.assertIn("1: A", seen[1])
            return answer(text="wrote beta")

        self.api.respond = respond
        leader = self.window("main", "--yes", root=self.root)
        leader.send("/swarm build both")
        leader.expect("both ready")
        sessions = json.loads(self.cli("sessions", "--json").stdout)
        main = next(s for s in sessions if s["role"] == "main")
        self.assertEqual(len([s for s in sessions if s["parent"] == main["id"]]), 2)
        peers = json.loads(self.cli("agents", "--json").stdout)
        self.assertEqual([p["name"] for p in peers], ["main"])
        self.assertEqual(peers[0]["workers"], ["alpha", "beta"])
        worker = next(s for s in sessions if s["role"] == "worker")
        self.assertIn("view-only", self.cli("--resume", worker["id"], "continue", code=1).stderr)

    def test_conflicting_ownership_stops_before_worker_start(self):
        for first, second in [("a", "./a"), ("a", "a/b"), ("A", "a"), ("x/y", "x/./y")]:
            self.sequence(split(first, second), answer(text="cannot proceed"))
            p = self.cli("--yes", "swarm", "do both", code=1)
            self.assertIn("conflicting file ownership", p.stderr)
            self.assertIn("did not complete", p.stderr)
            self.assertEqual(list(self.root.iterdir()), [])
        self.assertFalse((self.home / "swarms").exists())

    def test_hub_can_observe_a_live_swarm_without_joining_it(self):
        ready, release = threading.Event(), threading.Event()

        def respond(body):
            prompt = body["input"][0]["content"]
            seen = outputs(body)
            if prompt == "check ci":
                if not seen:
                    return answer(call("list_agents", {"name": "ci"}))
                members = json.loads(seen[-1])[0]["members"]
                self.assertEqual([m["name"] for m in members], ["alpha", "beta"])
                self.assertEqual(members[0]["status"], "working")
                self.assertEqual(members[0]["changes"], ["alpha.txt"])
                return answer(text="observed ci")
            if prompt == "build both":
                return answer(text="review complete") if seen else split()
            if prompt == "do alpha":
                if not seen:
                    return answer(call("write_file", {"path": "alpha.txt", "content": "ready"}))
                ready.set()
                self.assertTrue(release.wait(timeout=12))
            return answer(text="finished")

        self.api.respond = respond
        ci = self.window("ci", "--yes")
        hub = self.window("hub", "--read-only")
        ci.send("/swarm build both")
        try:
            self.assertTrue(ready.wait(timeout=4))
            hub.send("/status ci")
            hub.expect("do alpha")
            hub.expect("已改")
            hub.expect("alpha.txt")
            hub.expect("do beta")
            hub.send("/msg alpha private")
            hub.expect("unknown agent: alpha")
            hub.send("check ci")
            hub.expect("observed ci")
        finally:
            release.set()
        ci.expect("review complete")
        ci.exit()
        recorded = json.loads(self.cli("agents", "ci", "--json").stdout)[0]
        self.assertFalse(recorded["online"])
        self.assertEqual([m["status"] for m in recorded["members"]], ["done", "done"])
        self.assertEqual(recorded["members"][1]["files"], ["beta.txt"])
        self.assertEqual(recorded["members"][1]["changes"], [])
        self.assertEqual([a["name"] for a in json.loads(self.cli("agents", "--json").stdout)],
                         ["ci", "hub"])

    def test_cancelled_swarm_stops_reporting_work_in_progress(self):
        entered = threading.Barrier(3, timeout=5)
        release = threading.Event()

        def respond(body):
            if body["input"][0]["content"] == "hold":
                return split()
            if body["input"][0]["content"] == "new task":
                return answer(text="acquired")
            entered.wait()
            release.wait(timeout=8)
            return answer(text="late")

        self.api.respond = respond
        leader = self.window("ci", "--yes")
        leader.send("/swarm hold")
        try:
            entered.wait()
            leader.p.send_signal(signal.SIGINT)
            leader.expect("kilncode: interrupted")
            status = json.loads(self.cli("agents", "ci", "--json").stdout)[0]
            self.assertEqual([m["status"] for m in status["members"]], ["interrupted"] * 2)
            self.assertEqual(status["status"], "error")
        finally:
            release.set()
        self.assertIn("acquired", self.cli("--yes", "new task", cwd=self.base / "ci").stdout)

    def test_member_cannot_write_another_file_or_run_shell(self):
        def respond(body):
            prompt = body["input"][0]["content"]
            seen = outputs(body)
            if prompt == "do both":
                return split() if not seen else answer(text="checked")
            if prompt == "do beta":
                return answer(text="beta report")
            if not seen:
                return answer(call("write_file", {"path": "beta.txt", "content": "bad"}),
                              call("shell", {"command": "touch bad"}, "s"),
                              call("write_file", {"path": "alpha.txt", "content": "ok"}, "w"))
            self.assertIn("outside assigned files", seen[0])
            self.assertIn("denied", seen[1])
            return answer(text="blocked")

        self.api.respond = respond
        self.cli("--yes", "swarm", "do both", code=1)
        self.assertEqual((self.root / "alpha.txt").read_text(), "ok")
        self.assertFalse((self.root / "bad").exists())
        self.assertFalse((self.root / "beta.txt").exists())
        reports = json.loads(next(e["content"] for e in self.events() if e.get("name") == "delegate"))["reports"]
        self.assertEqual(len(reports[0]["failures"]), 2)

    def test_unresolved_write_failure_is_not_success(self):
        for name in ("alpha", "beta"):
            (self.root / (name + ".txt")).write_text("old")

        def respond(body):
            prompt = body["input"][0]["content"]
            seen = outputs(body)
            if prompt == "do both":
                return split() if not seen else answer(text="all workers finished successfully")
            if not seen:
                return answer(call("write_file", {"path": prompt[3:] + ".txt", "content": "new"}))
            return answer(text="updated")

        self.api.respond = respond
        p = self.cli("--yes", "swarm", "do both", code=1)
        self.assertNotIn("finished successfully", p.stdout)
        reports = json.loads(next(e["content"] for e in self.events() if e.get("name") == "delegate"))["reports"]
        for report in reports:
            self.assertFalse(report["ok"])
            self.assertEqual(report["changes"], [])
            self.assertIn("read_file", report["failures"][0]["reason"])
            self.assertEqual((self.root / (report["name"] + ".txt")).read_text(), "old")

    def test_recovered_writes_noop_and_leader_inbox(self):
        for name in ("alpha", "beta"):
            (self.root / (name + ".txt")).write_text("old")

        def respond(body):
            prompt = body["input"][0]["content"]
            seen = outputs(body)
            if prompt == "do both":
                return split() if not seen else answer(text="all done")
            path = prompt[3:] + ".txt"
            request = {"path": path, "content": "old" if prompt == "do beta" else "new"}
            if not seen:
                return answer(call("write_file", request, "try"))
            if len(seen) == 1:
                return answer(call("read_file", {"path": path}, "read"), call("write_file", request, "write"))
            if len(seen) == 3 and prompt == "do beta":
                return answer(*[call("send_message", {"to": "leader", "text": str(i)}, str(i)) for i in range(11)])
            return answer(text="updated")

        self.api.respond = respond
        self.cli("--yes", "swarm", "do both")
        result = json.loads(outputs(self.api.requests[-1][2])[-1])
        self.assertEqual(len(result["messages"]), 11)
        self.assertEqual([r["changes"] for r in result["reports"]], [["alpha.txt"], []])
        self.assertEqual([r["failures"] for r in result["reports"]], [[], []])

    def test_leader_must_dispatch(self):
        self.sequence(answer(text="all workers are done"))
        result = self.cli("--read-only", "swarm", "go", code=1)
        self.assertNotIn("all workers are done", result.stdout)
        self.assertIn("did not complete", result.stderr)

    def test_serial_approvals_show_worker_contents(self):
        def respond(body):
            prompt = body["input"][0]["content"]
            if outputs(body):
                return answer(text="done")
            if prompt == "change both":
                return split()
            name = prompt[3:]
            return answer(call("write_file", {"path": name + ".txt", "content": "write-" + name}))

        self.api.respond = respond
        window = self.window("review", root=self.root)
        window.send("/swarm change both")
        first = window.expect("[y/N]")
        self.assertEqual("write-alpha" in first, "write-beta" not in first)
        self.assertEqual(list(self.root.iterdir()), [])
        window.send("y")
        second = window.expect("[y/N]")
        self.assertEqual("write-alpha" in second, "write-beta" not in second)
        self.assertNotEqual("write-alpha" in first, "write-alpha" in second)
        window.send("y")
        window.expect("done")
        self.assertEqual((self.root / "alpha.txt").read_text(), "write-alpha")
        self.assertEqual((self.root / "beta.txt").read_text(), "write-beta")

    def test_interrupted_approval_does_not_poison_next_turn(self):
        self.sequence(answer(call("write_file", {"path": "a", "content": "first"})),
                      answer(call("write_file", {"path": "b", "content": "second"}, "another")),
                      answer(text="next complete"))
        window = self.window("cancel", root=self.root)
        window.send("first")
        window.expect("[y/N]")
        os.kill(window.p.pid, signal.SIGINT)
        window.expect("interrupted")
        window.expect("cancel ›")
        window.send("second")
        window.expect("[y/N]")
        window.send("y")
        window.expect("next complete")
        self.assertFalse((self.root / "a").exists())
        self.assertEqual((self.root / "b").read_text(), "second")

    def test_large_mail_keeps_structured_reports(self):
        def respond(body):
            prompt = body["input"][0]["content"]
            if outputs(body):
                return answer(text="reviewed")
            if prompt == "do both":
                return split()
            if prompt == "do beta":
                return answer(text="done")
            return answer(*[call("send_message", {"to": "leader", "text": "X" * 6400}, str(i))
                            for i in range(4)])

        self.api.respond = respond
        self.cli("--yes", "swarm", "do both")
        report = json.loads(outputs(self.api.requests[-1][2])[-1])
        self.assertEqual(len(report["reports"]), 2)
        self.assertEqual(len(report["messages"]) + report["messages_omitted"], 4)

    def test_tui_agent_can_contact_another_project_and_use_reply(self):
        ci = self.window("ci")
        hub = self.window("hub")
        self.sequence(answer(call("send_message", {"to": "ci", "text": "artifact?", "wait_seconds": 5})),
                      answer(text="artifact.tar.gz"), answer(text="hub confirmed"))
        hub.send("contact ci")
        ci.expect("artifact?")
        hub.expect("hub confirmed")
        result = json.loads(outputs(self.api.requests[-1][2])[-1])
        self.assertEqual(result["replies"][0]["text"], "artifact.tar.gz")
        self.assertEqual(result["replies"][0]["reply_to"], result["id"])

    def test_stale_progress_does_not_carry_between_tasks(self):
        self.sequence(answer(call("write_file", {"path": "a", "content": "1"})),
                      answer(text="done"), (503, {"error": "service unavailable"}))
        self.cli("--name", "ci", "--yes", "write")
        self.cli("--name", "ci", "report", code=1)
        state = json.loads(self.cli("agents", "ci", "--json").stdout)[0]
        self.assertEqual(state["status"], "error")
        self.assertEqual(state["task"], "report")
        self.assertEqual(state["changes"], [])

    def test_two_swarms_can_reuse_worker_names_without_crosstalk(self):
        barrier = threading.Barrier(4, timeout=5)

        def respond(body):
            project, role = body["input"][0]["content"].split("/")
            seen = outputs(body)
            if role == "lead":
                if seen:
                    return answer(text="done")
                return answer(call("delegate", {"tasks": [
                    {"name": "sender", "task": project + "/sender", "files": []},
                    {"name": "reader", "task": project + "/reader", "files": ["report.txt"]}]}))
            if not seen:
                barrier.wait()
                if role == "sender":
                    return answer(call("send_message", {"to": "reader", "text": project}))
                return answer(call("receive_messages", {"wait_seconds": 3}))
            if role == "reader" and len(seen) == 1:
                incoming = json.loads(seen[0])
                self.assertEqual([m["text"] for m in incoming], [project])
                return answer(call("write_file", {"path": "report.txt", "content": incoming[0]["text"]}, "write"))
            return answer(text="ok")

        self.api.respond = respond
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            runs = []
            for project in ("project_ci", "project_cd"):
                root = self.base / project
                root.mkdir()
                runs.append(pool.submit(self.cli, "--yes", "--name", project, "swarm",
                                        project + "/lead", cwd=root))
            for run in runs:
                run.result(timeout=10)
        for project in ("project_ci", "project_cd"):
            self.assertEqual((self.base / project / "report.txt").read_text(), project)
        self.assertEqual(len(list((self.home / "swarms").iterdir())), 2)
        rows = json.loads(self.cli("agents", "--json").stdout)
        self.assertEqual({row["name"] for row in rows}, {"project_ci", "project_cd"})

    def test_read_only_cannot_delegate_a_write(self):
        self.sequence(split(), answer(text="blocked"))
        result = self.cli("--read-only", "swarm", "change both", code=1)
        self.assertIn("read-only swarm", result.stderr)
        self.assertEqual(list(self.root.iterdir()), [])
        self.assertFalse((self.home / "swarms").exists())

    def test_incoming_note_preserves_an_unfinished_prompt(self):
        hub = self.window("hub")
        ci = self.window("ci")
        os.write(hub.master, "保留".encode())
        ci.send("/msg hub new information")
        hub.expect("new information")
        hub.send("草稿")
        hub.expect("成功")
        self.assertEqual(self.api.requests[0][2]["input"][0]["content"], "保留草稿")

    def test_writers_exclude_overlapping_roots(self):
        active, release = threading.Event(), threading.Event()

        def respond(body):
            if body["input"][0]["content"] == "hold":
                active.set()
                self.assertTrue(release.wait(timeout=5))
            return answer(text="ok")

        self.api.respond = respond
        (self.root / "sub").mkdir()
        with subprocess.Popen([BIN, "--yes", "hold"], cwd=self.root, env=self.env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as running:
            try:
                self.assertTrue(active.wait(timeout=4))
                for directory in [self.root, self.root / "sub", self.base]:
                    self.assertIn("workspace busy", self.cli("--yes", "write", cwd=directory, code=1).stderr)
                self.cli("--read-only", "read")
            finally:
                release.set()
            self.assertEqual(running.wait(timeout=4), 0)
        self.cli("--yes", "write")


if __name__ == "__main__":
    unittest.main(verbosity=2)
