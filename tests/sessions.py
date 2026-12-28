"""Resume, inbox and startup boundaries exercised through real CLI processes."""
import json
from pathlib import Path
import signal
import subprocess
import threading
import unittest

import extensions
from support import BIN, CLI, answer, call, profiles


class Sessions(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))

    def test_committed_answer_beats_stale_thinking_snapshot(self):
        saved = {}

        def respond(_):
            saved["path"] = next(self.home.rglob("dev.meta.json"))
            saved["snapshot"] = json.loads(saved["path"].read_text())
            return answer(text="committed")

        self.api.respond = respond
        self.cli("--name", "dev", "original task")
        meta = saved["snapshot"]
        self.assertTrue(meta["unfinished"])
        meta.update(online=False, pid=0)
        saved["path"].write_text(json.dumps(meta))
        self.api.respond = lambda _: answer(text="duplicate")
        self.cli("resume", "dev")
        self.cli("resume", "dev")
        self.assertEqual(len(self.api.requests), 1)
        row, = self.rows()
        self.assertEqual(row["summary"], "committed")
        self.assertFalse(row["unfinished"])

    def test_user_input_before_first_thinking_snapshot_runs_once(self):
        self.check_pending_task(inbound=False)

    def test_inbox_user_input_commits_cursor_before_snapshot(self):
        self.check_pending_task(inbound=True)

    def check_pending_task(self, inbound):
        w = self.window("dev")
        meta = next(self.home.rglob("dev.meta.json"))
        old = json.loads(meta.read_text())
        if inbound:
            self.cli("send", "dev", "pending task")
        else:
            w.send("pending task")
        w.expect("成功")
        w.exit()
        # Keep the real committed task but roll its index back to the idle prompt.
        log = next(self.home.rglob("dev.jsonl"))
        rows = log.read_bytes().splitlines(keepends=True)
        end = next(i + 1 for i, r in enumerate(rows) if json.loads(r)["type"] == "user_input")
        log.write_bytes(b"".join(rows[:end]))
        old.update(online=False, pid=0)
        meta.write_text(json.dumps(old))
        self.api.requests.clear()
        self.cli("resume", "dev")
        self.cli("resume", "dev")
        self.assertEqual(len(self.api.requests), 1)
        self.assertEqual(json.dumps(self.api.requests[0][2]["input"]).count("pending task"), 1)
        self.assertEqual([e["type"] for e in self.events("dev")].count("user_input"), 1)

    def check_interruption(self, action, sender):
        tx = self.window("tx")
        rx = self.window("rx")
        self.sequence(answer(call("shell", {"command": "touch started; exec sleep 30"})))
        mid = json.loads(self.cli("send", "--name", "tx", "rx", "work").stdout)["id"]
        self.wait(lambda: (self.root / "started").exists())
        sock = Path(self.rows("tx")[0]["socket"])
        if sender == "offline":
            tx.exit()
        elif sender == "disconnected":
            sock.rename(sock.with_suffix(".away"))
        old = self.rpc("rx")
        self.rpc("rx", "control", action=action)
        self.wait(lambda: any(e["type"] == "turn_error" for e in self.events("rx")))
        inbox = sock.with_suffix(".inbox.jsonl")
        self.assertTrue(inbox.exists())
        row, = map(json.loads, inbox.read_text().splitlines())
        self.assertEqual(row["in_reply_to"], mid)
        self.assertIn("未完成", row["content"])
        self.assertFalse(self.rpc("rx").get("reply_pending"))
        if sender == "online":
            tx.expect("未完成")
        return rx, old, inbox

    def test_abort_delivers_to_online_sender(self):
        self.check_interruption("abort_tool", "online")

    def test_pause_delivers_without_a_live_socket(self):
        self.check_interruption("pause", "disconnected")

    def test_abort_delivers_to_offline_sender(self):
        self.check_interruption("abort_tool", "offline")

    def test_queued_reply_not_duplicated_while_continuing(self):
        rx, old, inbox = self.check_interruption("abort_tool", "offline")
        rx.exit()
        delivered = inbox.read_bytes()
        # Stop immediately after the inbox append, before the local receipt
        # and turn_error were committed. Resume sees an unfinished tool turn.
        log = next(self.home.rglob("rx.jsonl"))
        rows = log.read_bytes().splitlines(keepends=True)
        end = next(i for i, r in enumerate(rows) if json.loads(r)["type"] == "corps_msg_out")
        log.write_bytes(b"".join(rows[:end]))
        old.update(online=False, pid=0)
        inbox.with_name("rx.meta.json").write_text(json.dumps(old))
        self.sequence(answer(text="continued"))
        # The interrupted shell still counts as unresolved.
        self.assertIn("continued", self.cli("resume", "rx", code=1).stdout)
        self.assertEqual(inbox.read_bytes(), delivered)
        self.assertFalse(self.rows("rx")[0].get("reply_pending"))

    def test_reply_survives_failed_enqueue_and_stale_pending_snapshot(self):
        self.cli("--name", "tx", "init")
        w = self.window("rx")
        inbox = next(self.home.rglob("tx.meta.json")).with_name("tx.inbox.jsonl")
        inbox.mkdir()
        self.api.respond = lambda _: answer(text="result to deliver")
        mid = json.loads(self.cli("send", "--name", "tx", "rx", "work").stdout)["id"]
        w.expect("回复未投递")
        w.exit()
        meta = inbox.with_name("rx.meta.json")
        pending = meta.read_bytes()
        self.assertEqual([r["id"] for r in json.loads(pending).get("reply_pending", [])], [mid])
        inbox.rmdir()
        self.cli("resume", "rx")
        # Delivery succeeded, but its sender crashed before updating the snapshot.
        meta.write_bytes(pending)
        self.cli("resume", "rx")
        row, = map(json.loads, inbox.read_text().splitlines())
        self.assertEqual((row["in_reply_to"], row["content"]), (mid, "result to deliver"))
        self.assertFalse(self.rows("rx")[0].get("reply_pending"))

    def test_cancel_idle_model_review_restores_idle(self):
        rx = self.window("rx", "--mode", "auto")
        tx = self.window("tx")
        waiting, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            if body["model"] == "auditor":
                waiting.set()
                release.wait(8)
                return answer(text='{"decision":"allow"}')
            return answer(text="local task complete")

        self.api.respond = respond
        tx.send("@rx check")
        self.assertTrue(waiting.wait(6))
        self.assertEqual(self.rpc("rx")["status"], "auditing")
        rx.p.send_signal(signal.SIGINT)
        tx.expect("指令已取消")
        release.set()
        snap = self.rpc("rx")
        self.assertEqual((snap["status"], snap["pending_approvals"]), ("idle", []))
        rx.send("local")
        rx.expect("local task complete")

    def test_inbox_hook_writes_are_independent_of_user_turns(self):
        extensions.Extensions.install(self, "received", """
row = json.load(sys.stdin)
open(row["content"] + ".txt", "w").write("record")
print(json.dumps({"action":"block" if row["content"] == "blocked" else "continue"}))
""", kind="hook", hook_point="on_corps_msg", harness={"mutates_files": True})
        rx = self.window("rx")
        self.sequence(answer(call("edit_file", {"path": "work", "new_str": "result"})),
                      answer(text="first completed"), answer(text="second completed"))
        for token in ("first", "second", "note", "blocked"):
            self.rpc("rx", "send_msg", **{"from": "operator", "content": token,
                                         "kind": "note" if token == "note" else "instruction"})
            rx.expect("✉ @operator")
            rx.expect("rx ›")
        rows = json.loads(self.cli("journal", "rx", "--json").stdout)
        ids = {r["path"]: r["turn_id"] for r in rows}
        self.assertNotIn(0, ids.values())
        self.assertEqual(len(set(ids.values())), 5)
        for name, turn in ids.items():
            if name != "work":
                self.cli("rollback", "rx", str(turn))
                self.assertFalse((self.root / name).exists())
        self.assertEqual((self.root / "work").read_text(), "result")

    def check_idle_note(self, size, manual=False):
        self.config({"profiles": {"pair": {"context_limit": 8192, "compact_ratio": .8}}}, local=True)
        w = self.window("rx")
        note = "X" * size + "NOTE_END"
        self.rpc("rx", "send_msg", **{"from": "operator", "kind": "note", "content": note})
        self.wait(lambda: any(e["type"] == "context_note" for e in self.events("rx")))
        if manual:
            w.send("/compact")
        w.send("fresh task")
        if size > 30000:
            self.wait(lambda: any(e["type"] in ("turn_error", "assistant_output")
                                  for e in self.events("rx")))
            self.assertEqual(len(self.api.requests), 0)
            self.assertIn("context_limit", self.rows("rx")[0]["last_error"])
            return
        w.expect("成功")
        sent = self.api.requests[0][2]
        self.assertEqual(json.dumps(sent).count(note), 1)
        self.assertEqual(self.context("rx", 1), sent)

    def test_unsent_note_crosses_new_goal_and_threshold(self):
        self.check_idle_note(22200)

    def test_manual_compaction_preserves_unsent_note(self):
        self.check_idle_note(4000, manual=True)

    def test_unsent_note_below_threshold(self):
        self.check_idle_note(4000)

    def test_unfit_note_is_rejected_before_inference(self):
        self.check_idle_note(32000)

    def prepare_startup(self):
        self.cli("--name", "ready", "init")
        return next(self.home.rglob("ready.meta.json")).parent

    def test_failed_bind_does_not_reserve_session_name(self):
        run = self.prepare_startup()
        blocker = run / "dev.sock"
        blocker.mkdir()
        self.assertIn("bind corps socket", self.cli("--name", "dev", "first", code=1).stderr)
        blocker.rmdir()
        self.assertFalse((run.parent / "sessions/dev.jsonl").exists())
        self.cli("--name", "dev", "retry")

    def test_unwritable_first_event_does_not_reserve_session_name(self):
        run = self.prepare_startup()
        p = subprocess.run(["/bin/sh", "-c", 'trap "" XFSZ; ulimit -f 0 || exit 2; exec "$@"',
                            "sh", BIN, "--name", "dev", "first"], cwd=self.root, env=self.env,
                           capture_output=True, timeout=10)
        self.assertEqual(p.returncode, 1, p.stderr)
        self.assertFalse((run.parent / "sessions/dev.jsonl").exists())
        self.cli("--name", "dev", "retry")

    def test_failed_first_snapshot_preserves_history_for_resume(self):
        run = self.prepare_startup()
        # Block only the atomic temporary snapshot for this process.
        p = subprocess.run(["/bin/sh", "-c", 'mkdir "$1/dev.meta.json.$$.1.tmp"; shift; exec "$@"',
                            "sh", str(run), BIN, "--name", "dev", "first"],
                           cwd=self.root, env=self.env, capture_output=True, timeout=10)
        self.assertEqual(p.returncode, 1, p.stderr)
        first, = self.events("dev")
        self.assertEqual(first["payload"]["kind"], "open")
        self.cli("--name", "dev", "overwrite", code=1)
        self.assertEqual(self.events("dev"), [first])
        self.cli("resume", "dev", "retry")
        self.assertEqual(self.rows("dev")[0]["session_id"], first["payload"]["session_id"])
        self.assertEqual(self.events("dev")[0], first)

    def test_preexisting_empty_history_is_not_discarded(self):
        run = self.prepare_startup()
        log = run.parent / "sessions/dev.jsonl"
        log.touch()
        inode = log.stat().st_ino
        self.cli("--name", "dev", "overwrite", code=1)
        self.assertEqual(log.stat().st_ino, inode)

    def test_reconcile_restores_board_and_midturn_mail_cursors(self):
        w = self.window("rx")
        self.rpc("rx", "send_msg", **{"from": "operator", "kind": "note", "content": "note-one"})
        self.wait(lambda: any(e["type"] == "corps_msg_in" for e in self.events("rx")))
        space = next(p for p in self.home.glob("workspaces/*") if p.is_dir())
        (space / "blackboard.jsonl").write_text(
            json.dumps({"actor": "peer", "ts_ms": 1, "kind": "notice", "content": "board-one"}) + "\n"
        )
        self.sequence(answer(text="ok"))
        w.send("sync")
        w.expect("ok")
        w.exit()
        meta_path = space / "run/rx.meta.json"
        meta = json.loads(meta_path.read_text())
        meta.update(seq=1, mail_cursor=0, board_cursor=0, online=False, pid=0)
        meta_path.write_text(json.dumps(meta))
        self.api.requests.clear()
        self.sequence(answer(text="after"))
        self.cli("resume", "rx", "next")
        payload = json.dumps(self.api.requests[-1][2])
        self.assertEqual(payload.count("note-one"), 1)
        self.assertEqual(payload.count("board-one"), 1)


if __name__ == "__main__":
    unittest.main()
