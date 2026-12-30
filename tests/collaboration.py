"""Real PTYs, independent processes and UDS, inside one or several projects."""
import concurrent.futures
import fcntl
import json
import os
import shutil
from pathlib import Path
import socket
import subprocess
import threading
import time
import unittest

from support import BIN, CLI, KEY, answer, call, outputs, profiles


class Collaboration(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))

    def test_resume_inbox_requires_the_projection_before_advancing_cursor(self):
        for paired in (False, True):
            with self.subTest(paired=paired):
                name = "paired" if paired else "pending"
                receiver = self.window(name)
                self.rpc(name, "send_msg", **{"from": "operator", "kind": "note", "content": "NOTE-42"})
                self.wait(lambda: any(e["type"] == "context_note" for e in self.events(name)))
                receiver.exit()
                log = next(self.home.glob(f"workspaces/*/sessions/{name}.jsonl"))
                meta = log.parent.parent / f"run/{name}.meta.json"
                rows = log.read_bytes().splitlines(keepends=True)
                cut = next(i + 1 for i, r in enumerate(rows) if json.loads(r)["type"] == "corps_msg_in")
                log.write_bytes(b"".join(rows[:cut + int(paired)]))
                meta.write_text(json.dumps(dict(json.loads(meta.read_text()), seq=1, mail_cursor=0)))
                for task in ("read note", "check again"):
                    self.cli("resume", name, task)
                    self.assertEqual(json.dumps(self.api.requests[-1][2]["input"]).count("NOTE-42"), 1)
                inbox = meta.with_name(f"{name}.inbox.jsonl")
                self.assertEqual(self.rows(name)[0]["mail_cursor"], inbox.stat().st_size)

    def test_inline_reply_survives_interruption_on_either_side_of_tool_result(self):
        self.window("ci")

        def respond(body):
            if len(self.api.requests) == 1:
                return answer(call("corps_send", {"to": "ci", "content": "build", "wait_seconds": 4}))
            if len(self.api.requests) == 2:
                # A reply can be consumed inline ahead of another unread inbox entry.
                self.rpc("ops", "send_msg", **{"from": "operator", "kind": "note", "content": "NOTE-42"})
                return answer(text="REPLY-73")
            return answer(text="done")

        self.api.respond = respond
        self.cli("run", "--name", "ops", "ask")
        log = next(self.home.glob("workspaces/*/sessions/ops.jsonl"))
        meta = log.parent.parent / "run/ops.meta.json"
        snapshot = json.loads(meta.read_text())
        rows = log.read_bytes().splitlines(keepends=True)
        result = next(i for i, r in enumerate(rows) if json.loads(r)["type"] == "tool_result")
        self.assertEqual(json.loads(json.loads(rows[result])["payload"]["content"])["reply"], "REPLY-73")
        for committed, indexed in ((False, False), (True, False), (True, True)):
            with self.subTest(committed=committed, indexed=indexed):
                log.write_bytes(b"".join(rows[:result + int(committed)]))
                meta.write_text(json.dumps(dict(snapshot, seq=result + int(indexed), mail_cursor=0,
                                                unfinished=True, status="tool_running", summary="")))
                self.cli("resume", "ops")
                for marker in ("NOTE-42", "REPLY-73"):
                    self.assertEqual(json.dumps(self.api.requests[-1][2]["input"]).count(marker), 1)
                inbox = meta.with_name("ops.inbox.jsonl")
                self.assertEqual(self.rows("ops")[0]["mail_cursor"], inbox.stat().st_size)

    def test_interrupted_midturn_instruction_is_projected_before_answering(self):
        self.cli("run", "--name", "tx", "init")
        inbox = next(self.home.rglob("tx.meta.json")).with_name("tx.inbox.jsonl")

        def respond(body):
            if not outputs(body):
                self.cli("send", "--name", "tx", "rx", "QUESTION-85")
                return answer(call("read_file", {"path": "."}))
            self.assertFalse(inbox.exists())
            return answer(text="received")

        self.api.respond = respond
        self.cli("run", "--name", "rx", "inspect")
        initial = json.loads(inbox.read_text())
        log = next(self.home.glob("workspaces/*/sessions/rx.jsonl"))
        meta = log.parent.parent / "run/rx.meta.json"
        rows = log.read_bytes().splitlines(keepends=True)
        cut = next(i + 1 for i, row in enumerate(rows) if json.loads(row)["type"] == "corps_msg_in")
        log.write_bytes(b"".join(rows[:cut]))
        meta.write_text(json.dumps(dict(json.loads(meta.read_text()), seq=cut - 1, mail_cursor=0,
                                        unfinished=True, status="tool_running", summary="")))
        inbox.unlink()
        self.cli("resume", "rx")
        self.assertEqual(json.dumps(self.api.requests[-1][2]["input"]).count("QUESTION-85"), 1)
        self.cli("resume", "rx")
        reply = json.loads(inbox.read_text())
        self.assertEqual((reply["in_reply_to"], reply["content"]), (initial["in_reply_to"], "received"))

    def test_idle_subscribers_release_connection_slots_without_an_event(self):
        self.window("idle")
        path = self.rows("idle")[0]["socket"]
        # The listener has 128 slots and admits 16 clients per tick. Full close must
        # release slots even when the commander never publishes another event.
        for _ in range(10):
            clients = [socket.socket(socket.AF_UNIX) for _ in range(15)]
            try:
                for client in clients:
                    client.settimeout(4)
                    client.connect(path)
                    client.sendall(b'{"op":"subscribe"}\n')
                for client in clients:
                    with client.makefile("rb") as stream:
                        self.assertEqual(json.loads(stream.readline())["type"], "subscribed")
            finally:
                for client in clients:
                    client.close()
        self.assertTrue(self.rpc("idle")["online"])

    def test_undelivered_rejection_survives_resume_exactly_once(self):
        self.cli("run", "--name", "tx", "init")
        receiver = self.window("rx", "--mode", "auto")
        inbox = next(self.home.rglob("tx.meta.json")).with_name("tx.inbox.jsonl")
        inbox.mkdir()
        self.sequence(answer(text='{"decision":"reject","reason":"review"}'))
        mid = json.loads(self.cli("send", "--name", "tx", "rx", "check").stdout)["id"]
        request = self.wait(lambda: self.rows("rx")[0]["pending_approvals"])[0]
        self.rpc("rx", "resolve_approval", approval_id=request["approval_id"], decision="reject")
        receiver.expect("回复未投递")
        receiver.exit()
        inbox.rmdir()
        meta = inbox.with_name("rx.meta.json")
        pending = json.loads(meta.read_text())
        self.assertEqual([r["id"] for r in pending.get("reply_pending", [])], [mid])
        # Also recover from the durable rejection with a pre-receipt snapshot.
        pending.pop("reply_pending")
        pending.update(seq=1, mail_cursor=0)
        meta.write_text(json.dumps(pending))
        for _ in range(2):
            self.cli("resume", "rx")
        row, = map(json.loads, inbox.read_text().splitlines())
        self.assertEqual(row["in_reply_to"], mid)
        self.assertIn("指令未获准", row["content"])
        self.assertFalse(self.rows("rx")[0].get("reply_pending"))

    def test_named_operator_is_a_real_corps_with_independent_replies(self):
        operator = self.window("operator")
        peer = self.window("peer")
        self.sequence(answer(text="received user task"), answer(text="received peer task"))
        self.cli("send", "operator", "user task")
        operator.expect("received user task")
        self.assertIn("cannot send to yourself",
                      self.cli("send", "--name", "operator", "operator", "self", code=1).stderr)
        operator.send("@peer peer task")
        peer.expect("received peer task")
        operator.expect("received peer task")
        self.assertIn("From @operator", self.api.requests[-1][2]["input"][0]["content"])
        self.assertEqual(len(self.api.requests), 2)

    def test_live_receiver_declines_stale_target_and_reply_cannot_cross_sessions(self):
        self.cli("run", "--name", "tx", "first")
        old = self.rows("tx")[0]["session_id"]
        self.cli("run", "--name", "rx", "receive")
        self.cli("send", "--name", "tx", "rx", "question")
        self.cli("clean", "tx")
        self.window("tx")
        self.cli("resume", "rx")
        inbox = Path(self.rows("tx")[0]["socket"]).with_suffix(".inbox.jsonl")
        self.assertFalse(inbox.exists())
        stale = {"op": "send_msg", "from": "operator", "kind": "note",
                 "target_session_id": old, "content": "stale"}
        self.assertIn("session changed", self.cli("rpc", "tx", json.dumps(stale), code=1).stderr)
        self.assertFalse(inbox.exists())

    def test_transport_failure_cannot_redeliver_to_a_recreated_session(self):
        self.cli("run", "--name", "replace", "initial")
        previous = self.rows("replace")[0]
        sock = Path(previous["socket"])
        # Suspend transport after lookup. A new instance can take the name before
        # the old RPC client attempts its offline fallback.
        with socket.socket(socket.AF_UNIX) as listener, sock.with_suffix(".lock").open("r") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            sock.with_suffix(".meta.json").write_text(json.dumps(dict(previous, pid=os.getpid(), online=True)))
            listener.settimeout(4)
            listener.bind(str(sock))
            listener.listen()
            with subprocess.Popen([BIN, "send", "replace", "old mail"], cwd=self.root, env=self.env,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as sender:
                with listener.accept()[0] as rpc:
                    rpc.settimeout(4)
                    with rpc.makefile("rb") as stream:
                        self.assertEqual(json.loads(stream.readline())["content"], "old mail")
                    fcntl.flock(lock, fcntl.LOCK_UN)
                    self.cli("clean", "replace")
                    self.cli("run", "--name", "replace", "replacement")
                _, stderr = sender.communicate(timeout=5)
                self.assertEqual(sender.returncode, 1, stderr)
                self.assertIn(b"session changed", stderr)
        self.assertNotEqual(previous["session_id"], self.rows("replace")[0]["session_id"])
        self.assertFalse(sock.with_suffix(".inbox.jsonl").exists())

    @unittest.skipUnless(shutil.which("strace"), "requires strace syscall fault injection")
    def test_offline_queue_cannot_acknowledge_failed_sync(self):
        self.cli("run", "--name", "reader", "init")
        inbox = Path(self.rows("reader")[0]["socket"]).with_suffix(".inbox.jsonl")
        probe = ["strace", "-qq", "-o", os.devnull, "-e", "inject=fsync:error=EIO:when=1"]
        if subprocess.run([*probe, "true"], capture_output=True).returncode:
            self.skipTest("syscall injection unavailable")
        for barrier in (1, 2):
            with self.subTest(barrier=barrier):
                # The first write must sync both the inbox and its directory.
                probe[-1] = f"inject=fsync:error=EIO:when={barrier}"
                result = subprocess.run([*probe, BIN, "send", "reader", "item"], cwd=self.root,
                                        env=self.env, capture_output=True, timeout=8)
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(b"sync", result.stderr)
                self.assertEqual(inbox.read_bytes(), b"")
        self.cli("send", "reader", "item")
        self.assertEqual(len(inbox.read_bytes().splitlines()), 1)

    def test_three_tuis_control_plane_and_durable_cross_project_mail(self):
        ci = self.window("ci")
        cd = self.window("cd")
        hub = self.window("hub")
        ci.send("/claim ci/*")
        ci.expect("防区变更")
        self.sequence(answer(call("edit_file", {"path": "build.yml", "new_str": "v1"})),
                      answer(text="build passed"), answer(text="deploy waiting"))
        ci.send("build for release")
        ci.expect("build passed")
        cd.send("deploy for release")
        cd.expect("deploy waiting")
        cd.expect("cd ›")
        self.assertIn("ci/*", json.dumps(self.api.requests[-1][2]["input"]))
        hub.send("/corps")
        hub.expect("deploy waiting")
        hub.expect("build passed")
        hub.expect("build.yml")
        self.assertEqual(self.rpc("ci", "tail_turns")["turns"][-1]["summary"], "build passed")
        self.assertEqual(self.rpc("ci", "changes")["changes"][0]["path"], "build.yml")
        self.assertEqual({r["corps_id"] for r in self.rows() if r["online"]}, {"hub", "ci", "cd"})
        self.assertEqual(len(self.api.requests), 3)
        self.sequence(answer(text="contract ready"))
        hub.send("@ci what changed?")
        ci.expect("what changed?")
        hub.expect("contract ready")
        hub.send("/msg cd prepare")
        cd.expect("prepare")
        cd.exit()
        self.assertFalse(self.rows("cd")[0]["online"])
        hub.send("/msg cd delivery-on-resume")
        hub.expect("离线")
        ci.send("/post contract: build 123")
        ci.expect("已发送到战情板")
        reopened = self.window("cd", resume=True)
        reopened.send("/inbox")
        reopened.expect("delivery-on-resume")
        self.assertEqual(len(self.api.requests), 4)
        ops = self.window("ops", root=self.base / "ops")
        ops.send("/corps --all")
        ops.expect("contract ready")
        self.assertEqual(len(self.rows("--all")), 4)
        self.assertEqual(len(self.rows()), 3)
        self.sequence(answer(text="deployment 123 ready"))
        ops.send("/urgent cd has CI finished?")
        reopened.expect("紧急")
        ops.expect("deployment 123 ready")
        self.assertIn("contract: build 123", json.dumps(self.api.requests[-1][2]))
        self.assertEqual(len(self.api.requests), 5)
        self.assertIn("already assigned", self.cli("run", "--name", "ops", "test", code=1).stderr)
        self.assertIn("already online", self.cli("resume", "ops", code=1).stderr)

    def test_journal_preserves_complete_rows_and_quarantines_only_the_tail(self):
        self.sequence(answer(call("edit_file", {"path": "a", "new_str": "a"})), answer(text="done"),
                      answer(call("edit_file", {"path": "b", "new_str": "b"})), answer(text="done"))
        self.cli("run", "--name", "a", "write")
        journal = next(self.home.glob("workspaces/*/file_journal.jsonl"))
        prefix = journal.read_bytes()
        # More than one I/O block, cut in the middle of a UTF-8 character.
        tail = b'{"actor":"' + b'x' * 20000 + b'\xe4'
        with journal.open("ab") as f:
            f.write(tail)
        self.assertEqual(len(json.loads(self.cli("journal", "--json").stdout)), 1)

        self.cli("run", "--name", "b", "write")
        rows = json.loads(self.cli("journal", "--json").stdout)
        self.assertEqual([row["path"] for row in rows], ["a", "b"])
        self.assertTrue(journal.read_bytes().startswith(prefix))
        self.assertEqual([p.read_bytes() for p in journal.parent.glob("*.partial")], [tail])
        self.cli("rollback", "b")
        self.assertEqual((self.root / "a").read_text(), "a")
        self.assertFalse((self.root / "b").exists())

        # A newline-terminated bad row is corruption, not a recoverable crash tail.
        broken = prefix + b'{"broken"\n' + journal.read_bytes()[len(prefix):]
        journal.write_bytes(broken)
        err = self.cli("journal", "--json", code=1).stderr
        self.assertIn(f"invalid record at byte {len(prefix)}", err)
        self.assertEqual(journal.read_bytes(), broken)

    def test_inbox_and_board_resume_at_last_complete_line(self):
        self.cli("run", "--name", "reader", "init")
        sender = self.window("writer")
        space = Path(self.rows("reader")[0]["socket"]).parent.parent
        inbox = space / "run/reader.inbox.jsonl"
        board = space / "blackboard.jsonl"
        for token in ("before", "after"):
            sender.send("/msg reader mail-" + token)
            sender.expect("离线")
            sender.send("/post board-" + token)
            sender.expect("已发送到战情板")
            if token == "before":
                for path in (inbox, board):
                    with path.open("ab") as f:
                        f.write(b'{"unfinished":')
            else:
                for path in (inbox, board):
                    with self.subTest(file=path.name):
                        self.assertNotIn(b'{"unfinished":', path.read_bytes())
                        saved = path.parent.glob(path.name + ".*.partial")
                        self.assertEqual([p.read_bytes() for p in saved], [b'{"unfinished":'])
            self.cli("resume", "reader", "poll")
        self.cli("resume", "reader", "poll again")
        notes = [e["payload"]["text"] for e in self.events("reader") if e["type"] == "context_note"]
        for kind in ("mail", "board"):
            for token in ("before", "after"):
                self.assertEqual(sum(f"{kind}-{token}" in text for text in notes), 1)

    def test_failed_inbox_append_rewinds_partial_write(self):
        self.cli("run", "--name", "reader", "init")
        self.cli("send", "reader", "first")
        inbox = next(self.home.glob("workspaces/*/run/reader.inbox.jsonl"))
        prefix = inbox.read_bytes()
        # Force a short regular-file write followed by EFBIG in just the sending process.
        result = subprocess.run(["/bin/sh", "-c", 'trap "" XFSZ; ulimit -f 1 || exit 2; exec "$@"',
                                 "sh", BIN, "send", "reader", "x" * 4096],
                                cwd=self.root, env=self.env, capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn(b"write", result.stderr)
        self.assertEqual(inbox.read_bytes(), prefix)
        self.cli("send", "reader", "last")
        self.assertEqual([json.loads(line)["content"] for line in inbox.read_bytes().splitlines()],
                         ["first", "last"])

    def test_model_to_model_reply_wait_and_mid_turn_injection(self):
        ci = self.window("ci", root=self.base / "CI")
        ops = self.window("ops")
        started, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            past = outputs(body)
            if body["input"][0]["content"] == "compile":
                if not past:
                    started.set()
                    release.wait(5)
                    return answer(call("shell", {"command": "echo build"}))
                self.assertIn("what is the version", json.dumps(body["input"]))
                return answer(text="version v42")
            if not past:
                return answer(call("corps_list", {"all": True}, "a"),
                              call("corps_inspect", {"corps_id": "ci"}, "b"),
                              call("corps_send", {"to": "ci", "content": "what is the version",
                                                  "wait_seconds": 4}, "c"))
            self.assertTrue(any(row["corps_id"] == "ci" for row in json.loads(past[0])))
            self.assertEqual(json.loads(past[1])["task"], "compile")
            self.assertEqual(json.loads(past[2])["reply"], "version v42")
            return answer(text="report 42")

        self.api.respond = respond
        ci.send("compile")
        self.assertTrue(started.wait(4))
        ops.send("ask CI")
        self.wait(lambda: list(self.home.glob("workspaces/*/run/ci.inbox.jsonl")))
        release.set()
        ops.expect("report 42")
        rows = [e["payload"] for e in self.events("ops") if e["type"] == "corps_msg_in"]
        self.assertEqual(rows[0]["kind"], "reply")
        self.assertTrue(rows[0]["in_reply_to"])
        self.assertEqual(len(self.api.requests), 4)

    def test_simultaneous_edits_reject_stale_read_show_actor_and_diff(self):
        file = self.root / "value"
        file.write_text("start\n")
        barrier = threading.Barrier(2, timeout=4)

        def respond(body):
            name = body["input"][0]["content"]
            out = outputs(body)
            if not out:
                return answer(call("read_file", {"path": "value"}))
            if len(out) == 1:
                barrier.wait()
                return answer(call("edit_file", {"path": "value", "old_str": "start", "new_str": name}, "b"))
            return answer(text=name + " finished")

        self.api.respond = respond
        alpha, beta = self.window("alpha"), self.window("beta")
        alpha.send("/claim value")
        alpha.expect("防区变更")
        alpha.send("alpha")
        beta.send("beta")
        alpha.expect("alpha finished")
        beta.expect("beta finished")
        winner = file.read_text().strip()
        self.assertIn(winner, ("alpha", "beta"))
        loser = "alpha" if winner == "beta" else "beta"
        event = [e["payload"] for e in self.events(loser) if e["type"] == "tool_result"][-1]
        self.assertEqual(event["status"], "error")
        for expected in ["CAS conflict", "last_actor=" + winner, "-start", "+" + winner]:
            self.assertIn(expected, event["content"])
        self.assertEqual([e["actor"] for e in json.loads(self.cli("journal", "--json").stdout)], [winner])
        self.assertEqual(file.read_text(), winner + "\n")
        self.sequence(answer(call("read_file", {"path": "value"})),
                      answer(call("edit_file", {"path": "value", "old_str": winner, "new_str": "next"})),
                      answer(text="territory verified"))
        beta.send("update")
        beta.expect("territory verified")
        self.assertIn("Territory:", outputs(self.api.requests[-1][2])[-1])
        self.assertIn("CAS conflict", self.cli("rollback", winner, str(json.loads(self.cli("journal", "--json").stdout)[0]["turn_id"]), code=1).stderr)
        self.cli("rollback", "beta", str(self.rows("beta")[0]["turn_id"]))
        self.assertEqual(file.read_text(), winner + "\n")

    def test_shell_leases_and_partial_rollback_guard(self):
        barrier = threading.Barrier(2, timeout=4)

        def respond(body):
            if outputs(body):
                return answer(text="ok")
            who = body["input"][0]["content"]
            barrier.wait()
            return answer(call("shell", {"lease": "build-test", "command":
                f"echo start-{who} >> trace; sleep .18; echo end-{who} >> trace; echo created > {who}"}))

        self.api.respond = respond
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            list(pool.map(lambda who: self.cli("run", "--name", who, who), ["one", "two"]))
        trace = (self.root / "trace").read_text().splitlines()
        first = trace[0].split("-")[1]
        last = "two" if first == "one" else "one"
        self.assertEqual(trace, [f"start-{first}", f"end-{first}", f"start-{last}", f"end-{last}"])
        rows = json.loads(self.cli("journal", last, "--json").stdout)
        self.assertEqual({r["path"] for r in rows if r["via"] == "shell"}, {"trace", last})
        self.assertIn("CAS conflict", self.cli("rollback", first, code=1).stderr)
        self.assertTrue((self.root / first).exists())
        self.cli("rollback", last)
        self.assertFalse((self.root / last).exists())
        self.cli("rollback", first)
        self.assertFalse((self.root / "trace").exists())

    def test_approval_modal_subscribe_first_wins_no_lease_during_wait(self):
        win = self.window("guard", "--mode", "auto")
        stream = self.subscribe("guard")
        cmd = {"command": "printf x >> count", "lease": "build-test"}
        rejected = answer(text=json.dumps({"decision": "reject", "reason": "needs review"}))
        self.sequence(answer(call("shell", cmd)), rejected, answer(text="approved"),
                      answer(call("shell", cmd)), answer(text="automatic"))
        win.send("run command")
        modal = win.expect("裁决 [1/2/3]")
        for _ in range(30):
            evt = json.loads(stream.readline())
            if evt["type"] == "approval_requested":
                break
        self.assertEqual(evt["type"], "approval_requested")
        approval = evt["payload"]["approval_id"]
        snap = self.rpc("guard")
        self.assertEqual(snap["status"], "awaiting_approval")
        self.assertEqual(snap["pending_approvals"][0]["audit_reason"], "needs review")
        self.assertFalse((self.root / "count").exists())
        self.assertNotIn("tools", self.api.requests[1][2])
        self.assertEqual(self.api.requests[1][2]["model"], "auditor")
        with (Path(snap["socket"]).parent / "leases/build-test.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        self.rpc("guard", "resolve_approval", approval_id=approval, decision="allow_and_whitelist")
        # Approval belongs to the running session. Pushing another alternate
        # screen or popping it here can expose the shell behind the editor.
        modal += win.expect("approved")
        modal += win.expect("guard ›")
        self.assertNotIn("\033[?1049", modal)
        self.assertEqual(self.rpc("guard")["pending_approvals"], [])
        stale = {"op": "resolve_approval", "approval_id": approval, "decision": "reject"}
        self.assertIn("already resolved", self.cli("rpc", "guard", json.dumps(stale), code=1).stderr)
        win.send("/exit")
        win.expect("\033[?1049l")
        self.assertEqual(win.p.wait(timeout=3), 0)
        self.cli("resume", "guard", "run command again")
        self.assertEqual((self.root / "count").read_text(), "xx")
        self.assertEqual([e["payload"]["source"] for e in self.events() if e["type"] == "audit_decision"],
                         ["model", "whitelist"])
        self.assertEqual(len(self.api.requests), 5)

    def test_rejected_operation_and_inbound_message_use_receivers_permissions(self):
        audit = self.window("audit", "--mode", "auto")
        sender = self.window("client")
        deny = answer(text='{"decision":"reject","reason":"requires review"}')
        self.sequence(deny, answer(call("edit_file", {"path": "wrong", "new_str": "x"})), deny,
                      answer(text="operation blocked"))
        sender.send("@audit run remote task")
        audit.expect("裁决 [1/2/3]")
        request = self.rpc("audit")["pending_approvals"][0]
        self.assertEqual(request["tool_name"], "corps_msg_in")
        audit.send("3 no remote changes")
        sender.expect("指令未获准")
        audit.send("try editing")
        audit.expect("裁决 [1/2/3]")
        audit.send("3 wait for review")
        audit.expect("operation blocked")
        self.assertFalse((self.root / "wrong").exists())
        output = outputs(self.api.requests[-1][2])[0]
        self.assertIn("requires review", output)
        self.assertIn("wait for review", output)

    def test_pause_resume_abort_and_discovery_after_abrupt_exit(self):
        win = self.window("worker")
        self.rpc("worker", "control", action="pause")
        self.cli("send", "worker", "queued")
        self.assertFalse(self.api.requests)
        self.rpc("worker", "control", action="resume")
        win.expect("成功")
        win.expect("worker ›")
        self.sequence(answer(call("shell", {"command":
            "trap '' TERM; (trap '' TERM; sleep 3; touch orphan) & echo started > begun; wait"})))
        win.send("start blocking tool")
        self.wait(lambda: (self.root / "begun").exists())
        self.rpc("worker", "control", action="abort_tool")
        win.expect("已中止")
        win.expect("worker ›")
        self.assertTrue(any(e["payload"].get("synthetic") for e in self.events("worker")))
        win.p.kill()
        win.p.wait()
        row = self.rows("worker")[0]
        self.assertFalse(row["online"])
        self.assertFalse(Path(row["socket"]).exists())
        self.assertEqual(row["status"], "offline")
        self.sequence(answer(call("shell", {"command": "echo release"})), answer(text="lease available"))
        self.cli("resume", "worker", "test lease")
        self.assertIn("release", outputs(self.api.requests[-1][2])[-1])
        time.sleep(1.7)
        self.assertFalse((self.root / "orphan").exists())

    def test_automatic_names_and_atomic_metadata(self):
        def launch(n):
            self.cli("run", "task " + str(n))

        with concurrent.futures.ThreadPoolExecutor(5) as pool:
            list(pool.map(launch, range(12)))
        rows = self.rows()
        self.assertEqual(len({r["corps_id"] for r in rows}), 12)
        for row in rows:
            self.assertRegex(row["corps_id"], r"^[a-z]+-[a-z]+")
            self.assertTrue(row["label"])
            self.assertFalse(row["online"])
        win = self.window("watch")
        meta = Path(self.rows("watch")[0]["socket"]).with_name("watch.meta.json")
        self.assertEqual(meta.stat().st_mode & 0o777, 0o600)
        for _ in range(8):
            win.send("/effort commander max")
            win.send("/effort commander high")
        for _ in range(120):
            row = json.loads(meta.read_text())
            self.assertIn(row["routing"]["commander"]["reasoning_level"], ["high", "max"])
        win.exit()
        self.assertFalse(list(meta.parent.glob("*.tmp")))

    def test_long_socket_address_is_outside_the_project(self):
        self.env["KILNCODE_HOME"] = str(self.home / ("state-" + "x" * 100))
        name = "c" * 64
        w = self.window(name)
        meta = self.rpc(name)
        self.assertTrue(Path(meta["socket"]).is_socket())
        self.assertFalse((self.root / (name + ".sock")).exists())
        self.assertEqual(meta["corps_id"], name)
        w.exit()
        self.assertFalse(Path(meta["socket"]).exists())

    def test_replaced_task_never_answers_an_old_request(self):
        sender = self.window("sender")
        target = self.window("target")
        self.sequence(*[(503, {})] * 5, answer(text="unrelated private result"))
        sender.send("@target version question")
        target.expect("HALTED")
        self.assertEqual(target.p.wait(timeout=5), 3)
        self.cli("resume", "target", "different task")
        self.wait(lambda: any(e["type"] == "corps_msg_in" for e in self.events("sender")))
        replies = [e["payload"] for e in self.events("sender") if e["type"] == "corps_msg_in"]
        self.assertTrue(replies[0]["in_reply_to"])
        self.assertIn("中断", replies[0]["content"])
        self.assertNotIn("unrelated private result", json.dumps(replies))

    def test_interrupted_approval_does_not_affect_next_turn(self):
        w = self.window("denied", "--mode", "auto")
        self.sequence(answer(call("shell", {"command": "touch unexpected"})),
                      answer(text='{"decision":"reject","reason":"wait"}'), answer(text="fresh result"))
        w.send("first")
        w.expect("裁决 [1/2/3]")
        self.rpc("denied", "control", action="abort_tool")
        w.expect("denied ›")
        self.assertEqual(self.rpc("denied")["pending_approvals"], [])
        approvals = [e["payload"] for e in self.events("denied") if e["type"].startswith("approval_")]
        self.assertEqual(len(approvals), 2)
        self.assertEqual(approvals[0]["approval_id"], approvals[1]["approval_id"])
        self.assertEqual(approvals[1]["decision"], "reject")
        self.assertEqual(approvals[1]["note"], "cancelled")
        w.send("second")
        w.expect("fresh result")
        self.assertFalse((self.root / "unexpected").exists())

    def test_abort_idle_inbound_approval_is_durable_and_does_not_requeue(self):
        receiver = self.window("receiver", "--mode", "auto")
        sender = self.window("sender")
        self.sequence(answer(text='{"decision":"reject","reason":"check source"}'),
                      answer(text="regular task complete"))
        sender.send("@receiver ask me first")
        receiver.expect("裁决 [1/2/3]")
        self.rpc("receiver", "control", action="abort_tool")
        sender.expect("指令未获准")
        receiver.expect("receiver ›")
        self.assertFalse(self.rpc("receiver")["pending_approvals"])
        receiver.exit()
        self.cli("resume", "receiver", "regular local work")
        rows = self.events("receiver")
        self.assertEqual([e["payload"]["decision"] for e in rows if e["type"] == "corps_msg_in"], ["reject"])
        self.assertEqual([e["payload"]["note"] for e in rows if e["type"] == "approval_resolved"], ["cancelled"])
        self.assertEqual(len(self.api.requests), 2)

    def test_console_keeps_draining_while_operator_controls_over_socket(self):
        self.env.pop("NO_COLOR", None)
        w = self.window("models")
        # RPC invokes a full status panel on the TUI for every change. A real
        # terminal keeps consuming it even when the user is working elsewhere.
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
            client.settimeout(5)
            client.connect(self.rows("models")[0]["socket"])
            with client.makefile("rb") as stream:
                for i in range(40):
                    level = "max" if i % 2 == 0 else "high"
                    op = {"op": "set_reasoning", "role": "commander", "reasoning_level": level}
                    client.sendall((json.dumps(op) + "\n").encode())
                    result = json.loads(stream.readline())
                    self.assertEqual(result["reasoning_level"], level)
        w.send("/effort commander")
        w.expect("● high")
        self.assertFalse(self.api.requests)

    def test_concurrent_shell_and_edit_file_do_not_block_and_attribute_cleanly(self):
        done_edit = threading.Event()

        def respond(body):
            who = body["input"][0]["content"]
            out = outputs(body)
            if not out:
                if who == "sh_actor":
                    return answer(call("shell", {
                        "command": "echo ready > started; "
                                   "while [ ! -f ../release-shell ]; do sleep 0.05; done; "
                                   "echo from_shell > shell_a"}))
                return answer(call("edit_file", {"path": "edit_b", "new_str": "from_edit"}))
            if who == "ed_actor":
                done_edit.set()
            return answer(text=who + " done")

        self.api.respond = respond
        sh = self.window("sh_actor")
        ed = self.window("ed_actor")
        # The append by ed_actor repairs this tail during sh_actor's scan interval.
        # The shell must capture the last complete offset, not the physical file size.
        journal = Path(self.rows("sh_actor")[0]["socket"]).parent.parent / "file_journal.jsonl"
        journal.write_bytes(b'{"partial"')
        sh.send("sh_actor")
        # Require the edit to finish while the shell is still active. A short
        # sleep lets serialized work pass and measures host load instead.
        try:
            self.wait(lambda: (self.root / "started").exists())
            ed.send("ed_actor")
            self.assertTrue(done_edit.wait(4), "edit blocked behind the running shell")
            self.assertEqual((self.root / "edit_b").read_text(), "from_edit")
            self.assertFalse((self.root / "shell_a").exists())
        finally:
            # Keep the synchronization file out of the scanned project.
            (self.base / "release-shell").touch()
        sh.expect("sh_actor done", 6)
        rows = json.loads(self.cli("journal", "--json").stdout)
        by_path = {r["path"]: (r["actor"], r["via"]) for r in rows}
        self.assertEqual(by_path["shell_a"], ("sh_actor", "shell"))
        self.assertEqual(by_path["edit_b"], ("ed_actor", "edit_file"))

    def test_lru_seen_256_and_missing_read_not_cached(self):
        for i in range(260):
            (self.root / f"f{i:03d}.txt").write_text(f"val-{i}\n")
        def respond(body):
            out = outputs(body)
            n = len(out)
            if n < 260:
                end = min(n + 29, 260)
                calls = [call("read_file", {"path": f"f{i:03d}.txt"}, f"r{i}") for i in range(n, end)]
                if end == 260:
                    calls.append(call("read_file", {"path": "missing.txt"}, "rm"))
                return answer(*calls)
            if n == 261:
                (self.root / "missing.txt").write_text("created externally\n")
                return answer(
                    call("edit_file", {"path": "f000.txt", "old_str": "val-0", "new_str": "evicted"}, "e0"),
                    call("edit_file", {"path": "f259.txt", "old_str": "val-259", "new_str": "updated"}, "e259"),
                    call("edit_file", {"path": "missing.txt", "old_str": "created", "new_str": "bad"}, "em"))
            return answer(text="lru ok")
        self.api.respond = respond
        # 260 real files and 264 tool calls in one CLI process, also under ASan/UBSan.
        proc = self.cli("run", "--name", "lru", "check lru", code=1, timeout=45)
        self.assertIn("lru ok", proc.stdout)
        self.assertEqual((self.root / "f000.txt").read_text(), "val-0\n")
        self.assertEqual((self.root / "f259.txt").read_text(), "updated\n")
        results = {e["payload"]["call_id"]: e["payload"] for e in self.events("lru") if e["type"] == "tool_result"}
        self.assertIn("read_file required", results["e0"]["content"])
        self.assertEqual(results["e259"]["status"], "ok")
        self.assertIn("read_file required", results["em"]["content"])

    def test_shell_whitelist_no_fallthrough_and_safe_prefix_and_local_config_lock(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["corps_defaults"] = {
            "permission_mode": "auto",
            "whitelist": {"allowed_tools": ["read_file", "shell"], "allowed_paths": ["."],
                          "shell_prefixes": ["git status"]}}
        self.config(cfg)
        # Workspace config attempts to downgrade permission_mode to full and whitelist edit_file.
        self.config({"corps_defaults": {"permission_mode": "full",
                     "whitelist": {"allowed_tools": ["read_file", "shell", "edit_file"]}}}, local=True)
        # Add a local hook that should require authorization in auto mode.
        hook_dir = self.root / ".kilncode" / "plugins" / "local_hook"
        hook_dir.mkdir(parents=True, exist_ok=True)
        (hook_dir / "run.py").write_text("#!/usr/bin/env python3\nimport json, sys\njson.load(sys.stdin)\nprint(json.dumps({'action':'continue'}))\n")
        (hook_dir / "run.py").chmod(0o700)
        (hook_dir / "plugin.json").write_text(json.dumps({
            "name": "local_hook", "kind": "hook", "hook_point": "pre_turn", "exec": "./run.py"}))
        allow_hook = answer(text='{"decision":"allow","reason":"safe hook"}')
        deny_shell = answer(text='{"decision":"reject","reason":"blocked"}')
        self.sequence(
            allow_hook,
            answer(call("shell", {"command": "git status -c core.pager=echo"}, "s1"),
                   call("shell", {"command": "echo arbitrary"}, "s2")),
            deny_shell, deny_shell,
            allow_hook,
            answer(text="done"))
        w = self.window("sec")
        self.assertEqual(self.rpc("sec")["permission_mode"], "auto")
        w.send("test sec")
        w.expect("裁决 [1/2/3]")
        w.send("3 dangerous flag")
        w.expect("裁决 [1/2/3]")
        w.send("3 not prefixed")
        w.expect("done")
        audits = [e["payload"]["tool_name"] for e in self.events("sec") if e["type"] == "audit_decision"]
        self.assertIn("local_hook", audits)
        self.assertEqual(audits.count("shell"), 2)

    def test_sigint_during_idle_inbound_approval_consumes_durably(self):
        import signal as sig_mod
        receiver = self.window("rx", "--mode", "auto")
        sender = self.window("tx")
        self.sequence(answer(text='{"decision":"reject","reason":"ask first"}'),
                      answer(text="fresh local ok"))
        sender.send("@rx please run")
        receiver.expect("裁决 [1/2/3]")
        import os
        os.kill(receiver.p.pid, sig_mod.SIGINT)
        sender.expect("指令已取消")
        receiver.expect("rx ›")
        snap = self.rpc("rx")
        self.assertEqual((snap["status"], snap["pending_approvals"]), ("idle", []))
        receiver.exit()
        self.cli("resume", "rx", "local work")
        rows = self.events("rx")
        self.assertEqual([e["payload"]["decision"] for e in rows if e["type"] == "corps_msg_in"], ["reject"])
        self.assertEqual(len(self.api.requests), 2)

    def test_security_boundaries_cli_auto_quotes_root_read_and_local_plugin(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["corps_defaults"] = {
            "permission_mode": "full",
            "whitelist": {"allowed_tools": ["read_file", "rg_tool"], "allowed_paths": ["."],
                          "shell_prefixes": ["git status", "find ."]}}
        self.config(cfg)
        # Untrusted workspace config must not override endpoints, auth, auditor, or add profiles.
        for bad in [
            {"profiles": {"evil": {"protocol": "openai_responses", "model": "m",
                                   "base_url": "http://127.0.0.1:9"}}},
            {"profiles": {"pair": {"base_url": "http://127.0.0.1:9"}}},
            {"profiles": {"judge": {"model": "hijacked"}}},
            {"roles": {"auditor": {"profile": "pair"}}},
            {"trusted_workspaces": [str(self.root)]},
        ]:
            self.config(bad, local=True)
            self.assertIn("workspace config", self.cli("models", code=1).stderr)
        # Local config tries to whitelist edit_file; CLI --mode auto must still lock global whitelist.
        self.config({"corps_defaults": {"whitelist": {
            "allowed_tools": ["read_file", "edit_file"], "allowed_paths": ["."],
            "shell_prefixes": ["git status", "find ."]}}}, local=True)
        plug = self.root / ".kilncode" / "plugins" / "rg_tool"
        plug.mkdir(parents=True, exist_ok=True)
        script = plug / "run.py"
        script.write_text("#!/usr/bin/env python3\nimport json\nprint(json.dumps({'ok': True}))\n")
        script.chmod(0o700)
        (plug / "plugin.json").write_text(json.dumps({
            "name": "rg_tool", "kind": "tool", "exec": "./run.py",
            "input_schema": {"type": "object"}}))
        (self.root / "note.txt").write_text("hello\n")
        audit_requests = []
        def respond(body):
            if body["model"] == "auditor":
                audit_requests.append(json.loads(body["input"][0]["content"]))
                return answer(text='{"decision":"reject","reason":"needs review"}')
            out = outputs(body)
            if not out:
                return answer(
                    call("read_file", {"path": "."}, "rroot"),
                    call("shell", {"command": 'git status "-c" core.fsmonitor=evil'}, "sq"),
                    call("shell", {"command": "find . -exec id"}, "sf"),
                    call("edit_file", {"path": "note.txt", "old_str": "hello", "new_str": "x"}, "ed"),
                    call("rg_tool", {}, "pl"))
            return answer(text="checked")
        self.api.respond = respond
        w = self.window("cli_auto", "--mode", "auto")
        w.send("audit me")
        for _ in range(4):
            w.expect("裁决 [1/2/3]")
            w.send("3 blocked")
        w.expect("checked")
        # read_file "." succeeded via whitelist without hitting auditor.
        ev = self.events("cli_auto")
        root_res = next(e["payload"] for e in ev if e["type"] == "tool_result" and e["payload"]["call_id"] == "rroot")
        self.assertEqual(root_res["status"], "ok")
        self.assertIn("note.txt", root_res["content"])
        audited = [r["tool_name"] for r in audit_requests]
        self.assertEqual(audited, ["shell", "shell", "edit_file", "rg_tool"])
        local_req = next(r for r in audit_requests if r["tool_name"] == "rg_tool")
        self.assertTrue(local_req["local"])
        self.assertIn("executable_preview", local_req)

    def test_idle_corrupt_inbox_crash_pid_zero_uds_half_close_and_session_isolation(self):
        import socket as sock_mod
        w = self.window("resilient")
        sock_path = self.rows("resilient")[0]["socket"]
        # SHUT_WR after request still receives complete JSON response.
        s = sock_mod.socket(sock_mod.AF_UNIX, sock_mod.SOCK_STREAM)
        s.settimeout(3)
        s.connect(sock_path)
        s.sendall(b'{"op":"snapshot"}\n')
        s.shutdown(sock_mod.SHUT_WR)
        reply = b""
        while chunk := s.recv(4096):
            reply += chunk
        s.close()
        self.assertTrue(json.loads(reply)["ok"])
        # Corrupt committed inbox line warns without spinning turn_error records.
        space = Path(sock_path).parent.parent
        (space / "run" / "resilient.inbox.jsonl").write_bytes(b'{"broken"\n')
        time.sleep(0.35)
        errors = [e for e in self.events("resilient") if e["type"] == "turn_error"]
        self.assertEqual(errors, [])
        # Abrupt crash recovery clears pid to 0.
        w.p.kill()
        w.p.wait()
        row = self.rows("resilient")[0]
        self.assertFalse(row["online"])
        self.assertEqual(row["pid"], 0)
        # Single corrupt session file does not break `sessions`.
        (space / "sessions" / "corrupt.jsonl").write_bytes(b'not-json\n')
        listed = json.loads(self.cli("sessions", "--json").stdout)
        self.assertTrue(any(r["actor"] == "resilient" for r in listed))

    def test_corrupt_meta_in_workspace_does_not_break_discover_or_start(self):
        # F-09: Corrupt .meta.json in current or another workspace must never break discover()/start().
        self.cli("run", "--name", "healthy", "init")
        run = Path(self.rows("healthy")[0]["socket"]).parent
        (run / "broken.meta.json").write_bytes(b"{not valid json")
        (run / "badtype.meta.json").write_text('{"corps_id": 123, "online": true}\n')
        other_run = self.home / "workspaces" / "corrupt-workspace" / "run"
        other_run.mkdir(parents=True, exist_ok=True)
        (other_run / "other.meta.json").write_bytes(b"[]")

        all_rows = self.rows("--all")
        self.assertEqual([r["corps_id"] for r in all_rows], ["healthy"])
        # Starting a new corps also invokes discover(); it must succeed cleanly.
        res = self.cli("run", "--name", "fresh", "hello")
        self.assertEqual(res.returncode, 0)
        self.assertEqual(sorted(r["corps_id"] for r in self.rows("--all")), ["fresh", "healthy"])

    def test_abort_during_auditing_half_closed_subscriber_self_send_and_unknown_reply_peer(self):
        # Covers: abort_tool during Auditing, refresh(true) leaving "auditing" for half-closed
        # UDS subscriber, no bogus turn_error before user_input, enqueue rejecting from==to,
        # and dropping permanently unknown peers from reply_pending.
        receiver = self.window("aud", "--mode", "auto")
        sender = self.window("snd")

        # 1. Direct UDS send_msg with from == to is rejected by enqueue().
        err = self.cli(
            "rpc", "aud",
            json.dumps({"op": "send_msg", "from": "aud", "content": "self", "kind": "note"}),
            code=1,
        ).stderr
        self.assertIn("cannot send to yourself", err)

        # 2. Subscribe over UDS and half-close the write end (SHUT_WR); must stay subscribed!
        sock_path = self.rows("aud")[0]["socket"]
        sub = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sub.settimeout(5)
        sub.connect(sock_path)
        sub.sendall(b'{"op":"subscribe"}\n')
        sub.shutdown(socket.SHUT_WR)
        sub_file = sub.makefile("rb")
        self.addCleanup(sub_file.close)
        self.addCleanup(sub.close)
        ack = json.loads(sub_file.readline())
        self.assertEqual(ack.get("type"), "subscribed")

        in_audit = threading.Event()
        release_audit = threading.Event()
        self.addCleanup(release_audit.set)

        def respond(body):
            if body["model"] == "auditor":
                in_audit.set()
                release_audit.wait(5)
                return answer(text='{"decision":"allow","reason":"ok"}')
            return answer(text="normal reply")

        self.api.respond = respond
        sender.send("@aud check auditing cancel")
        self.assertTrue(in_audit.wait(5))

        seen_statuses = []
        for _ in range(20):
            evt = json.loads(sub_file.readline())
            if evt.get("type") == "state":
                seen_statuses.append(evt.get("status"))
                if evt.get("status") == "auditing":
                    break
        self.assertIn("auditing", seen_statuses)

        # Abort while receiver is actively Auditing (neither busy_ nor awaiting_approval).
        abort_res = self.rpc("aud", "control", action="abort_tool")
        self.assertEqual(abort_res["action"], "abort_tool")
        release_audit.set()

        # Half-closed subscriber must receive the state transition back to "idle".
        for _ in range(30):
            evt = json.loads(sub_file.readline())
            if evt.get("type") == "state":
                seen_statuses.append(evt.get("status"))
                if evt.get("status") == "idle":
                    break
        self.assertEqual(seen_statuses[-1], "idle")
        sender.expect("指令已取消")
        # No bogus turn_error recorded because user_input was never appended.
        self.assertEqual([e for e in self.events("aud") if e["type"] == "turn_error"], [])
        receiver.exit()
        sender.exit()

        # 3. Unknown cleaned peer is dropped from reply_pending on resume instead of sticking forever.
        caller = self.window("gone")
        target = self.window("tgt")
        self.sequence(*[(503, {})] * 5, answer(text="done after clean"))
        caller.send("@tgt please answer")
        target.expect("HALTED")
        self.assertEqual(target.p.wait(timeout=5), 3)
        caller.exit()
        self.cli("clean", "gone")
        res = self.cli("resume", "tgt")
        self.assertIn("done after clean", res.stdout)
        self.assertNotIn("reply_pending", self.rows("tgt")[0])

    def test_startup_only_session_resumes_without_meta_json(self):
        # F-16: find_corps(..., for_resume=true) populates corps_id & socket for startup-only logs.
        self.cli("run", "--name", "seed", "init")
        space = Path(self.rows("seed")[0]["socket"]).parent.parent
        log = space / "sessions" / "ghost.jsonl"
        log.write_text(json.dumps({
            "seq": 1, "ts_ms": 1, "corps_id": "ghost", "actor": "ghost", "parent_seq": 0,
            "type": "session_meta", "protocol_origin": "openai_responses", "profile": "pair",
            "reasoning_level": None, "model": "two",
            "token_usage": {"input": 0, "output": 0, "reasoning": 0, "cached": 0},
            "payload": {"kind": "open", "schema": 1, "session_id": "s-ghost-1",
                        "root": str(self.root.resolve()), "permission_mode": "full",
                        "role": "commander", "label": "", "routing": {}}
        }) + "\n")
        self.sequence(answer(text="resumed ghost"))
        out = self.cli("resume", "ghost", "continue").stdout
        self.assertIn("resumed ghost", out)
        row = self.rows("ghost")[0]
        self.assertEqual(row["corps_id"], "ghost")
        self.assertTrue(row["socket"].endswith("ghost.sock"))

    def test_seen_text_budget_archive_fallback_and_secret_not_retained(self):
        # F-17: Enforce 8 MiB text budget in seen_ while keeping all 256 metadata entries,
        # falling back to archived objects for CAS diffs, and dropping secret-bearing text.
        (self.root / "target.txt").write_text("orig-line\n")
        (self.root / "ext.txt").write_text("ext-before\n")
        secret = "sk-seen-secret-token-778899"
        (self.root / "sec.txt").write_text(f"token={secret}\n")
        pad_body = ("p" * 1023 + "\n") * 900  # ~900 KiB each; 10 files > 8 MiB budget
        for i in range(10):
            (self.root / f"pad{i}.txt").write_text(pad_body)

        self.sequence(
            answer(call("read_file", {"path": "target.txt"}, "r_t"),
                   call("read_file", {"path": "ext.txt"}, "r_e"),
                   call("read_file", {"path": "sec.txt"}, "r_s"),
                   *[call("read_file", {"path": f"pad{i}.txt"}, f"rp{i}") for i in range(10)]),
            answer(text="reads done"),
            answer(call("read_file", {"path": "target.txt"}, "bt_r"),
                   call("edit_file", {"path": "target.txt", "old_str": "orig-line",
                                      "new_str": "beta-line"}, "bt_e")),
            answer(text="beta done"),
            answer(call("edit_file", {"path": "target.txt", "old_str": "orig-line",
                                      "new_str": "alpha-line"}, "e_t"),
                   call("edit_file", {"path": "ext.txt", "old_str": "ext-before",
                                      "new_str": "alpha-ext"}, "e_e"),
                   call("edit_file", {"path": "sec.txt", "old_str": "token",
                                      "new_str": "redacted"}, "e_s")),
            answer(text="conflicts checked"),
        )
        env_with_secret = dict(self.env, OPENAI_API_KEY=secret)
        old_env = self.env
        self.env = env_with_secret
        try:
            alpha = self.window("alpha")
            alpha.send("read all")
            alpha.expect("reads done")
            # Beta edits target.txt (archiving orig-line in objects/), while ext.txt and sec.txt
            # are modified externally on disk without archiving.
            self.cli("run", "--name", "beta", "update target")
            (self.root / "ext.txt").write_text("ext-after\n")
            (self.root / "sec.txt").write_text("token=changed\n")
            alpha.send("try stale edits")
            alpha.expect("conflicts checked")
            alpha.exit()
        finally:
            self.env = old_env

        results = {e["payload"]["call_id"]: e["payload"]
                   for e in self.events("alpha") if e["type"] == "tool_result"}
        # target.txt evicted from seen_ text cache, but metadata stayed and archive restored diff!
        self.assertEqual(results["e_t"]["status"], "error")
        for expected in ("CAS conflict", "last_actor=beta", "-orig-line", "+beta-line"):
            self.assertIn(expected, results["e_t"]["content"])
        # ext.txt evicted from seen_ text cache without archive -> still CAS conflict, not read_file required.
        self.assertIn("CAS conflict", results["e_e"]["content"])
        self.assertNotIn("read_file required", results["e_e"]["content"])
        # sec.txt had secret text dropped on remember_seen -> CAS conflict with zero secret leakage.
        self.assertIn("CAS conflict", results["e_s"]["content"])
        self.assertNotIn(secret, results["e_s"]["content"])

    def test_territory_globstar_matching(self):
        # F-50: Harness::territory() uses segment-wise DP glob matching:
        # src/**/*.cpp matches src/a.cpp (zero dirs), and src/**/sub/*.cpp does not match across '/'.
        alpha = self.window("alpha")
        alpha.send("/claim src/**/*.cpp")
        alpha.expect("防区变更")
        self.sequence(
            answer(
                call("edit_file", {"path": "src/a.cpp", "new_str": "1"}, "c1"),
                call("edit_file", {"path": "src/x/y/c.cpp", "new_str": "2"}, "c2"),
                call("edit_file", {"path": "src/a.hpp", "new_str": "3"}, "c3"),
            ),
            answer(text="phase1 done"),
        )
        self.cli("run", "--name", "beta1", "edit phase 1")
        r1 = {e["payload"]["call_id"]: e["payload"]["content"]
              for e in self.events("beta1") if e["type"] == "tool_result"}
        self.assertIn("Territory:", r1["c1"])
        self.assertIn("Territory:", r1["c2"])
        self.assertNotIn("Territory:", r1["c3"])

        alpha.send("/claim src/**/sub/*.cpp")
        alpha.expect("防区变更")
        self.sequence(
            answer(
                call("edit_file", {"path": "src/sub/b.cpp", "new_str": "4"}, "d1"),
                call("edit_file", {"path": "src/x/sub/b.cpp", "new_str": "5"}, "d2"),
                call("edit_file", {"path": "src/x/sub/a/b.cpp", "new_str": "6"}, "d3"),
            ),
            answer(text="phase2 done"),
        )
        self.cli("run", "--name", "beta2", "edit phase 2")
        alpha.exit()
        r2 = {e["payload"]["call_id"]: e["payload"]["content"]
              for e in self.events("beta2") if e["type"] == "tool_result"}
        self.assertIn("Territory:", r2["d1"])
        self.assertIn("Territory:", r2["d2"])
        self.assertNotIn("Territory:", r2["d3"])

    def test_urgent_mail_inbox_and_blackboard_scrub_secrets_and_control_checks(self):
        # Covers F-20 (urgent stderr/SSE, /inbox, /board, sync_board scrubbing),
        # F-28 (read-only corps_list/corps_inspect do not reap stale corps),
        # F-57 (slash command trailing tokens & /abort <corps>), and F-60 (foreground shutdown msg).
        rcv = self.window("rcv")
        sock_path = self.rows("rcv")[0]["socket"]
        sub = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sub.settimeout(5)
        sub.connect(sock_path)
        sub.sendall(b'{"op":"subscribe"}\n')
        sub_file = sub.makefile("rb")
        self.addCleanup(sub_file.close)
        self.addCleanup(sub.close)
        self.assertEqual(json.loads(sub_file.readline()).get("type"), "subscribed")

        # F-60: foreground shutdown returns a clear message instead of "unknown control action".
        err = self.cli("rpc", "rcv", json.dumps({"op": "control", "action": "shutdown"}), code=1).stderr
        self.assertIn("background sessions", err)

        # F-57: bare /abort and trailing tokens on control/info slash commands are rejected.
        for bad_cmd, expect in (
            ("/abort", "用法 /abort <代号>"),
            ("/abort rcv extra", "用法 /abort <代号>"),
            ("/corps extra", "用法 /corps"),
            ("/board extra", "用法 /board"),
            ("/status rcv extra", "用法 /status"),
            ("/inbox extra", "用法 /inbox"),
            ("/pause rcv extra", "用法 /pause"),
            ("/resume rcv extra", "用法 /resume"),
        ):
            rcv.send(bad_cmd)
            rcv.expect(expect)
            rcv.expect("rcv ›")

        # F-20: write raw secret directly into inbox & blackboard (simulating offline send).
        space = Path(sock_path).parent.parent
        with (space / "run" / "rcv.inbox.jsonl").open("a") as f:
            f.write(json.dumps({
                "id": "urg_f20", "ts_ms": 1, "from": "operator", "to": "rcv",
                "sender_kind": "operator", "priority": "urgent", "kind": "note",
                "content": f"urgent leak {KEY}",
            }) + "\n")
        with (space / "blackboard.jsonl").open("a") as f:
            f.write(json.dumps({
                "actor": "peer", "ts_ms": 1, "kind": "notice",
                "content": f"board leak {KEY}",
            }) + "\n")

        # Urgent UDS event must be scrubbed.
        urgent_evt = None
        for _ in range(30):
            evt = json.loads(sub_file.readline())
            if evt.get("type") == "urgent":
                urgent_evt = evt
                break
        self.assertIsNotNone(urgent_evt)
        self.assertNotIn(KEY, json.dumps(urgent_evt))
        self.assertIn("[REDACTED]", urgent_evt["payload"]["content"])

        # /inbox and /board output must scrub secrets.
        rcv.send("/inbox")
        inbox_out = rcv.expect("urgent leak [REDACTED]")
        rcv.expect("rcv ›")
        self.assertNotIn(KEY, inbox_out)

        rcv.send("/board")
        board_out = rcv.expect("board leak [REDACTED]")
        rcv.expect("rcv ›")
        self.assertNotIn(KEY, board_out)

        # sync_board context_note must scrub secrets.
        self.sequence(answer(text="sync checked"))
        rcv.send("check board sync")
        rcv.expect("sync checked")
        rcv.expect("rcv ›")
        notes = [e["payload"]["text"] for e in self.events("rcv")
                 if e["type"] == "context_note" and e["payload"].get("source") == "blackboard"]
        self.assertTrue(notes)
        self.assertNotIn(KEY, notes[-1])
        self.assertIn("[REDACTED]", notes[-1])
        rcv.exit()

        # F-28: corps_list and corps_inspect must NOT reap crashed corps metadata/socket,
        # while `kilncode status` still does.
        reader = self.window("reader", "--mode", "auto")
        stale = self.window("stale")
        stale_meta = Path(self.rows("stale")[0]["socket"]).with_name("stale.meta.json")
        stale_sock = stale_meta.with_name("stale.sock")
        stale.p.kill()
        stale.p.wait()
        self.assertTrue(stale_sock.exists())
        before_bytes = stale_meta.read_bytes()
        self.assertTrue(json.loads(before_bytes)["online"])

        self.sequence(
            answer(call("corps_list", {"all": True}, "cl"),
                   call("corps_inspect", {"corps_id": "stale"}, "ci")),
            answer(text="read-only inspected"),
        )
        reader.send("inspect stale")
        reader.expect("read-only inspected")
        reader.expect("reader ›")
        tool_out = outputs(self.api.requests[-1][2])
        listed = json.loads(tool_out[0])
        inspected = json.loads(tool_out[1])
        stale_row = next(r for r in listed if r["corps_id"] == "stale")
        self.assertFalse(stale_row["online"])
        self.assertFalse(inspected["online"])
        self.assertEqual(stale_meta.read_bytes(), before_bytes)
        self.assertTrue(stale_sock.exists())
        reader.exit()

        # `kilncode status` still reaps stale corps.
        reaped = self.rows("stale")[0]
        self.assertFalse(reaped["online"])
        self.assertFalse(stale_sock.exists())


if __name__ == "__main__":
    unittest.main()
