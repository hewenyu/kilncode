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

from collaboration_extra import CollaborationExtra
from support import BIN, CLI, answer, call, outputs, profiles, wire_user_prompts


class Collaboration(CollaborationExtra, CLI):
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
        self.assertIn("From @operator", wire_user_prompts(self.api.requests[-1][2])[0])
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
            if wire_user_prompts(body)[0] == "compile":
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
            name = wire_user_prompts(body)[0]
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
            who = wire_user_prompts(body)[0]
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


if __name__ == "__main__":
    unittest.main()
