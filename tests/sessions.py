"""Resume, inbox and startup boundaries exercised through real CLI processes."""
import json
import os
from pathlib import Path
import signal
import subprocess
import threading
import unittest

import extensions
from support import BIN, CLI, answer, call, profiles, resp_msg, wire_conv, wire_user_prompts


class SessionRoutes(CLI):
    def setUp(self):
        super().setUp()
        url = self.env["KILNCODE_BASE_URL"]
        self.data = {
            "providers": {"main": {"base_url": url}, "lab": {"base_url": url + "/lab"}},
            "profiles": {"lead": {"provider": "main", "model": "lead-v1"},
                         "worker": {"provider": "lab", "model": "worker-v1"},
                         "spare": {"provider": "lab", "model": "spare-v1"}},
            "roles": {"commander": {"default": "lead", "default_reasoning": "high"},
                      "executor": {"default": "worker", "default_reasoning": "low"},
                      "auditor": {"profile": "lead"}},
        }
        self.config(self.data)

    def test_repeating_role_selection_preserves_defaults_and_resumed_effort(self):
        def levels(routes):
            return tuple(routes[k]["reasoning_level"] for k in ("commander", "executor"))

        flags = ("--commander", "lead", "--executor", "worker")
        self.assertEqual(levels(json.loads(self.cli("models", *flags).stdout)["routing"]), ("high", "low"))
        w = self.window("same", "--commander-effort", "medium", "--executor-effort", "high")
        w.exit()
        self.window("same", *flags, "--executor-effort", "medium", resume=True)
        self.assertEqual(levels(self.rpc("same")["routing"]), ("medium", "medium"))
        self.assertFalse(self.api.requests)

    def test_resume_rejects_same_alias_after_model_provider_or_endpoint_change(self):
        self.window("pin").exit()
        for role, section, name, field, change in [
            ("commander", "profiles", "lead", "model", "replacement"),
            ("executor", "profiles", "worker", "provider", "main"),
            ("executor", "providers", "lab", "base_url", self.env["KILNCODE_BASE_URL"] + "/other"),
        ]:
            with self.subTest(role=role, field=field):
                settings = json.loads(json.dumps(self.data))
                settings[section][name][field] = change
                self.config(settings)
                failure = self.cli("resume", "pin", f"--{role}-effort", "low", code=1)
                self.assertIn("--" + role, failure.stderr)
        self.window("pin", "--executor", "worker", resume=True)
        self.assertEqual(self.rpc("pin")["routing"]["executor"]["reasoning_level"], "low")
        self.assertFalse(self.api.requests)

    def test_resume_without_destination_fingerprints_requires_both_roles_before_any_request(self):
        self.window("old").exit()
        meta = next(self.home.rglob("old.meta.json"))
        saved = json.loads(meta.read_text())
        for route in saved["routing"].values():
            route.pop("target", None)
        meta.write_text(json.dumps(saved))
        log = next(self.home.rglob("old.jsonl"))
        before = meta.read_bytes(), log.read_bytes()
        failure = self.cli("resume", "old", "continue", code=1)
        self.assertIn("--commander", failure.stderr)
        self.assertIn("--executor", failure.stderr)
        self.assertIn("--executor", self.cli("resume", "old", "--commander", "lead", "continue", code=1).stderr)
        self.assertFalse(self.api.requests)
        self.assertEqual(before, (meta.read_bytes(), log.read_bytes()))
        self.window("old", "--commander", "lead", "--executor", "worker", resume=True)

    def test_resuming_with_same_provider_does_not_pick_another_profile(self):
        self.window("sameprovider", "--commander", "worker", "--effort", "medium").exit()
        failure = self.cli("resume", "sameprovider", "--provider", "main", code=1)
        self.assertIn("--model", failure.stderr)
        self.window("sameprovider", "--provider", "lab", resume=True)
        route = self.rpc("sameprovider")["routing"]["commander"]
        self.assertEqual((route["profile"], route["reasoning_level"]), ("worker", "medium"))

    def test_unknown_executor_route_does_not_fall_back_to_another_default(self):
        self.window("partial").exit()
        meta = next(self.home.rglob("partial.meta.json"))
        saved = json.loads(meta.read_text())
        del saved["routing"]["executor"]
        meta.write_text(json.dumps(saved))
        failure = self.cli("resume", "partial", "continue", code=1)
        self.assertIn("--executor", failure.stderr)
        self.assertFalse(self.api.requests)

    def test_resume_restores_only_temporary_windows_including_inactive_profiles(self):
        before = (self.home / "config.yaml").read_bytes()
        w = self.window("windows")
        for cmd, label in [("/window executor", "上下文窗口"), ("512K", "自动压缩比例"),
                           ("90%", "应用范围"), ("仅本次会话", "压缩阈值 90%")]:
            w.send(cmd)
            w.expect(label)
        w.exit()
        self.assertEqual(before, (self.home / "config.yaml").read_bytes())
        self.data["profiles"]["lead"].update(context_limit=256000, compact_ratio=0.7)
        self.config(self.data)
        resumed = self.window("windows", resume=True)
        routes = self.rpc("windows")["routing"]
        for role, limit, ratio in [("commander", 256000, 0.7), ("executor", 512000, 0.9)]:
            self.assertEqual((routes[role]["context_limit"], routes[role]["compact_ratio"]), (limit, ratio))
        self.rpc("windows", "switch_model", role="executor", profile="spare")
        resumed.exit()
        again = self.window("windows", resume=True)
        self.rpc("windows", "switch_model", role="executor", profile="worker")
        worker = self.rpc("windows")["routing"]["executor"]
        self.assertEqual((worker["context_limit"], worker["compact_ratio"]), (512000, 0.9))
        again.exit()
        self.data["profiles"]["worker"].update(model="new", context_limit=768000)
        self.config(self.data)
        self.window("windows", "--executor", "worker", resume=True)
        self.assertEqual(self.rpc("windows")["routing"]["executor"]["context_limit"], 768000)
        self.assertFalse(self.api.requests)

    def test_persisting_a_window_stops_overriding_future_yaml_changes(self):
        w = self.window("save")
        for scope in ("仅本次会话", "设为默认"):
            for cmd, label in [("/window executor", "上下文窗口"), ("512K", "自动压缩比例"),
                               ("90%", "应用范围"), (scope, "压缩阈值 90%")]:
                w.send(cmd)
                w.expect(label)
            w.expect("save ›")
        w.exit()
        self.data["profiles"]["worker"].update(context_limit=384000, compact_ratio=0.7)
        self.config(self.data)
        self.window("save", resume=True)
        worker = self.rpc("save")["routing"]["executor"]
        self.assertEqual((worker["context_limit"], worker["compact_ratio"]), (384000, 0.7))


class Sessions(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))

    def test_clear_starts_fresh_without_losing_files_routes_or_replay(self):
        w = self.window("fresh", "--commander-effort", "max")
        self.sequence(answer(call("edit_file", {"path": "note", "new_str": "saved"})),
                      answer(text="first reply"), answer(text="second reply"),
                      answer(text="last reply"))
        w.send("first task")
        w.expect("first reply")
        w.expect("fresh ›")
        w.send("/compact")
        w.expect("已追加压缩")
        before = self.rpc("fresh")
        os.write(w.master, b"/")
        self.assertIn("/clear", w.expect("↑↓ 选择 · Tab 补全 · Esc 收起"))
        w.send("clear")
        w.expect("已开始新对话")
        w.expect("Ctrl+C ×2 退出")
        os.write(w.master, b"\033[5~")
        self.assertNotIn("first reply", w.expect("Ctrl+C ×2 退出"))
        after = self.rpc("fresh")
        for field in ("session_id", "routing", "permission_mode"):
            self.assertEqual(before[field], after[field])
        self.assertLess(after["context"]["used"], before["context"]["used"])
        cleared = ("task", "label", "summary", "last_error", "unfinished", "changes")
        self.assertFalse(any(after[key] for key in cleared))
        self.assertEqual(self.rpc("fresh", "tail_turns")["turns"], [])
        self.assertEqual((self.root / "note").read_text(), "saved")
        self.assertEqual(len(self.api.requests), 2)
        w.send("second task")
        w.expect("second reply")
        w.expect("fresh ›")
        self.assertEqual(wire_conv(self.api.requests[2][2]), [resp_msg("user", "second task")])
        self.assertEqual(self.api.requests[2][2]["reasoning"]["effort"], "xhigh")
        w.send("/compact")
        w.expect("已追加压缩")
        w.exit()
        self.cli("resume", "fresh", "last task")
        sent = json.dumps(wire_conv(self.api.requests[-1][2]))
        self.assertIn("second reply", sent)
        self.assertNotIn("Prior:", sent)
        self.assertNotIn("first", sent)
        self.assertEqual(len(self.api.requests), 4)
        for i, (_, _, body) in enumerate(self.api.requests, 1):
            self.assertEqual(self.context("fresh", i), body)
        self.cli("rollback", "fresh")
        self.assertFalse((self.root / "note").exists())

    def test_clear_forgets_previous_read_before_edit(self):
        path = self.root / "note"
        path.write_text("before")
        self.sequence(answer(call("read_file", {"path": "note"})), answer(text="read done"),
                      answer(call("edit_file", {"path": "note", "new_str": "after",
                                                "replace_all": True})), answer(text="checked"))
        w = self.window("reads")
        w.send("read it")
        w.expect("read done")
        w.expect("reads ›")
        w.send("clear")
        w.expect("已开始新对话")
        w.send("edit it")
        w.expect("checked")
        self.assertIn("read_file required", str(self.api.requests[-1][2]["input"]))
        self.assertEqual(path.read_text(), "before")

    def test_clear_does_not_carry_hooks_from_failed_request_across_compaction(self):
        extensions.Extensions.install(self, "inject", """
task = json.load(sys.stdin)["task"]
print(json.dumps({"action":"inject", "message":"hook-" + task}))
""", kind="hook", hook_point="pre_turn")
        w = self.window("inject")
        self.sequence((400, {"message": "cannot start"}), answer(text="fresh turn"))
        w.send("rejected")
        w.expect("HTTP 400")
        w.expect("inject ›")
        w.send("/compact")
        w.expect("已追加压缩")
        w.send("/clear")
        w.expect("已开始新对话")
        w.send("accepted")
        w.expect("fresh turn")
        old, new = [str(wire_conv(body)) for _, _, body in self.api.requests]
        self.assertIn("hook-rejected", old)
        self.assertIn("hook-accepted", new)
        self.assertNotIn("rejected", new)

    def test_clear_recovery_beats_stale_snapshot_and_keeps_pending_mail_once(self):
        w = self.window("mail")
        w.send("previous conversation")
        w.expect("成功")
        self.rpc("mail", "send_msg", **{"from": "operator", "kind": "note", "content": "kept-note"})
        self.wait(lambda: any(e["type"] == "context_note" for e in self.events("mail")))
        w.send("/compact")
        w.expect("已追加压缩")
        stale = self.rpc("mail")
        for command in ("/clear", "clear"):
            w.send(command)
            w.expect("已开始新对话")
            w.expect("待发送")
        w.exit()
        stale.update(online=False, pid=0)
        next(self.home.rglob("mail.meta.json")).write_text(json.dumps(stale))
        resumed = self.window("mail", resume=True)
        state = self.rpc("mail")
        self.assertFalse(state["summary"] or state["task"] or state["label"])
        self.assertEqual(self.rpc("mail", "tail_turns")["turns"], [])
        resumed.send("/context")
        self.assertNotIn("previous conversation", resumed.expect("本次对话尚未发送请求"))
        resumed.send("/context 1")
        resumed.expect('"input"')
        resumed.expect("PgDn")
        self.assertEqual(wire_user_prompts(self.context("mail", 1)), ["previous conversation"])
        resumed.send("next")
        resumed.expect("成功")
        self.assertEqual(len(self.api.requests), 2)
        sent = self.api.requests[-1][2]
        self.assertEqual(json.dumps(sent["input"]).count("kept-note"), 1)
        self.assertNotIn("previous conversation", json.dumps(sent))
        self.assertEqual(self.context("mail", 2), sent)
        resumed.expect("Ctrl+C ×2 退出")
        resumed.send("/clear")
        self.assertNotIn("待发送", resumed.expect("/show 可查看历史"))
        resumed.send("after delivery")
        resumed.expect("成功")
        self.assertEqual(wire_conv(self.api.requests[-1][2]), [resp_msg("user", "after delivery")])

    def test_clear_is_local_and_exact_even_before_setup(self):
        self.config({})
        w = self.window("blank")
        for command in ("clear", "/clear"):
            w.send(command)
            w.expect("已开始新对话")
        w.send("/clear history")
        w.expect("用法 /clear")
        self.assertFalse(self.api.requests)
        self.assertFalse(any(e["type"] == "user_input" for e in self.events("blank")))
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        other = self.window("plain")
        other.send("clear the warnings")
        other.expect("成功")
        self.assertEqual(wire_user_prompts(self.api.requests[0][2])[0], "clear the warnings")

    def test_clear_does_not_discard_paused_queue(self):
        w = self.window("queue")
        release = threading.Event()
        self.addCleanup(release.set)

        def respond(_):
            release.wait(10)
            return answer(text="finished")

        self.api.respond = respond
        w.send("running")
        self.wait(lambda: self.api.requests)
        os.write(w.master, b"pending\t")
        w.expect("已排队 1 条")
        self.rpc("queue", "switch_model", role="commander", profile="fast")
        release.set()
        w.expect("队列已暂停")
        w.send("/clear")
        w.expect("请先取回排队消息")
        os.write(w.master, b"\033[1;3A")
        w.expect("queue › pending")
        os.write(w.master, b"\025")
        self.assertEqual(self.rpc("queue")["task"], "running")
        self.assertEqual(len(self.api.requests), 1)

    def test_session_read_lock_is_independent_of_corps_name(self):
        for name in ("blackboard", "file_journal"):
            with self.subTest(name=name):
                w = self.window(name)
                w.send("inspect")
                w.expect("成功")
                w.send("/show")
                w.expect("session_meta", timeout=2)
                w.send("/context")
                w.expect('"input"')
                w.send("/stats")
                w.expect('"profiles"')
                self.assertEqual(self.rpc(name)["corps_id"], name)
                w.exit()

    def test_recovered_wave_counts_all_omitted_changes_and_risks(self):
        # Reuse the same real wave prefix with successively longer paths to exercise
        # all three compaction stages without creating thousands of files on disk.
        self.sequence(answer(call("spawn_unit", {"task": "inspect"}, "wave")),
                      answer(text="finished"), answer(text="done"))
        self.cli("--name", "lead", "swarm", "collect")
        path = next(self.home.rglob("lead.jsonl"))
        snapshot = next(self.home.rglob("lead.meta.json"))
        rows = self.events("lead")
        member = next(e for e in rows if e["type"] == "subagent_result")
        cut = member["seq"]
        meta = json.loads(snapshot.read_text())
        meta.update(seq=cut, status="tool_running", unfinished=True, tool="spawn_unit")
        for width, keep in ((1250, 16), (1800, 4), (6300, 0)):
            with self.subTest(width=width):
                member["payload"].update(changes=["a" * width + str(n) for n in range(20)],
                                         risks=["warning" + str(n) for n in range(12)])
                path.write_text("".join(json.dumps(e) + "\n" for e in rows[:cut]))
                snapshot.write_text(json.dumps(meta))
                self.sequence(answer(text="checked"))
                self.cli("resume", "lead")
                result = next(e["payload"] for e in self.events("lead") if e["type"] == "tool_result")
                report, = json.loads(result["content"])["reports"]
                self.assertEqual(len(report.get("changes", [])), keep)
                for key, total in (("changes", 20), ("risks", 12)):
                    if keep:
                        self.assertEqual(len(report[key]) + report[key + "_omitted"], total)
                    else:
                        self.assertEqual(report[key + "_count"], total)

    def test_no_room_for_tool_summary_rejects_oversized_request(self):
        self.config({"profiles": {"pair": {"context_limit": 8192}}}, local=True)
        (self.root / "large").write_text("a" * 16000)
        self.cli("run", "--name", "size", "probe")
        setup = next(e["payload"] for e in self.events("size")
                     if e["type"] == "session_meta" and e["payload"]["kind"] == "setup")
        est = lambda s: (sum(c.isascii() for c in s) + 3) // 4 + sum(not c.isascii() for c in s)
        tools_text = json.dumps(setup["tools"], ensure_ascii=False, separators=(",", ":"))
        setup_tokens = (16 + est(setup["base_instructions"]) + est(setup["developer_policy"]) + 4
                        + est(setup["user_context"]) + 4 + est(tools_text))
        for left in (1, 32, 48, 49):
            with self.subTest(left=left):
                # Include the two 16-token margins and the empty notes array.
                task = "a b c d ".ljust(4 * (8192 - 33 - setup_tokens - left), "x")
                self.api.requests.clear()
                self.sequence(answer(call("read_file", {"path": "large"})), answer(text="wrong"))
                result = self.cli("--name", f"n{left}", code=1, input=task)
                self.assertIn("context", result.stderr)
                self.assertEqual(len(self.api.requests), 1)
                self.assertEqual(sum(e["type"] == "model_request" for e in self.events(f"n{left}")), 1)

    def test_compaction_keeps_only_live_events_with_exact_historical_replay(self):
        self.config({"profiles": {"pair": {"context_limit": 8192}}}, local=True)
        (self.root / "large").write_text("line " * 2600)
        self.sequence(*(answer(call("read_file", {"path": "large"}, "same")) for _ in range(8)),
                      answer(text="first answer"), answer(text="second answer"))
        self.cli("run", "--name", "long", "first task")
        w = self.window("long", resume=True)
        w.send("second task")
        w.expect("second answer")
        self.wait(lambda: self.rows("long")[0]["status"] == "idle")
        data = self.events("long")
        boundary = max(e["seq"] for e in data if e["type"] == "compaction")
        self.assertGreater(boundary, 20)
        self.assertEqual([e["seq"] for e in data], list(range(1, len(data) + 1)))
        self.assertEqual([t["task"] for t in self.rpc("long", "tail_turns")["turns"]],
                         ["first task", "second task"])
        for n, (_, _, body) in enumerate(self.api.requests, 1):
            self.assertEqual(self.context("long", n), body)
        self.assertEqual(sum(e["type"] == "session_meta" and e["payload"]["kind"] == "setup"
                             for e in data), 1)
        self.assertEqual(self.rpc("long")["context"].get("resident_events", len(data)),
                         len(data) - boundary + 1)
        self.assertEqual([t["task"] for t in self.rpc("long", "tail_turns", limit=1)["turns"]],
                         ["second task"])

    def test_interrupted_call_after_compaction_repairs_with_global_id(self):
        self.config({"profiles": {"pair": {"context_limit": 8192}}}, local=True)
        (self.root / "large").write_text("line " * 3600)
        self.sequence(answer(call("read_file", {"path": "large"}, "first")),
                      answer(call("read_file", {"path": "large"}, "second")),
                      answer(call("read_file", {"path": "."}, "legacy/id")),
                      answer(text="completed"))
        self.cli("run", "--name", "repair", "keep this goal")
        log = next(self.home.rglob("repair.jsonl"))
        snapshot = next(self.home.rglob("repair.meta.json"))
        data = self.events("repair")
        cut = next(e["seq"] for e in data if e["type"] == "tool_call"
                   and e["payload"]["call_id"] == "legacy/id")
        self.assertTrue(any(e["type"] == "compaction" for e in data[:cut]))
        log.write_text("".join(json.dumps(e) + "\n" for e in data[:cut]))
        meta = json.loads(snapshot.read_text())
        meta.update(seq=cut, unfinished=True, status="tool_running")
        snapshot.write_text(json.dumps(meta))
        self.sequence(answer(text="resumed"))
        self.cli("resume", "repair")
        events = self.events("repair")
        synthetic, = [e for e in events if e["payload"].get("synthetic")]
        self.assertEqual((synthetic["seq"], synthetic["payload"]["status"]), (cut + 1, "unknown"))
        body = self.api.requests[-1][2]
        self.assertEqual(self.context("repair", 4), body)
        pairs = [item["call_id"] for item in body["input"] if "call_id" in item]
        self.assertEqual(len(pairs), 2)
        self.assertEqual(pairs[0], pairs[1])
        self.assertNotEqual(pairs[0], "legacy/id")
        self.assertEqual(sum(e["type"] == "user_input" for e in events), 1)

    def test_committed_answer_beats_stale_thinking_snapshot(self):
        saved = {}

        def respond(_):
            saved["path"] = next(self.home.rglob("dev.meta.json"))
            saved["snapshot"] = json.loads(saved["path"].read_text())
            return answer(text="committed")

        self.api.respond = respond
        self.cli("run", "--name", "dev", "original task")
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
        self.cli("run", "--name", "tx", "init")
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
        self.cli("run", "--name", "ready", "init")
        return next(self.home.rglob("ready.meta.json")).parent

    def test_failed_bind_does_not_reserve_session_name(self):
        run = self.prepare_startup()
        blocker = run / "dev.sock"
        blocker.mkdir()
        self.assertIn("bind corps socket", self.cli("run", "--name", "dev", "first", code=1).stderr)
        blocker.rmdir()
        self.assertFalse((run.parent / "sessions/dev.jsonl").exists())
        self.cli("run", "--name", "dev", "retry")

    def test_unwritable_first_event_does_not_reserve_session_name(self):
        run = self.prepare_startup()
        p = subprocess.run(["/bin/sh", "-c", 'trap "" XFSZ; ulimit -f 0 || exit 2; exec "$@"',
                            "sh", BIN, "run", "--name", "dev", "first"], cwd=self.root, env=self.env,
                           capture_output=True, timeout=10)
        self.assertEqual(p.returncode, 1, p.stderr)
        self.assertFalse((run.parent / "sessions/dev.jsonl").exists())
        self.cli("run", "--name", "dev", "retry")

    def test_failed_first_snapshot_preserves_history_for_resume(self):
        run = self.prepare_startup()
        # Block atomic rename onto the target snapshot path so the first publish fails.
        blocker = run / "dev.meta.json"
        blocker.mkdir()
        try:
            self.cli("run", "--name", "dev", "first", code=1)
        finally:
            blocker.rmdir()
        first, = self.events("dev")
        self.assertEqual(first["payload"]["kind"], "open")
        self.cli("run", "--name", "dev", "overwrite", code=1)
        self.assertEqual(self.events("dev"), [first])
        self.cli("resume", "dev", "retry")
        self.assertEqual(self.rows("dev")[0]["session_id"], first["payload"]["session_id"])
        self.assertEqual(self.events("dev")[0], first)

    def test_preexisting_empty_history_is_not_discarded(self):
        run = self.prepare_startup()
        log = run.parent / "sessions/dev.jsonl"
        log.touch()
        inode = log.stat().st_ino
        self.cli("run", "--name", "dev", "overwrite", code=1)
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

    def test_gc_objects_respects_leases_locks_and_preserves_live_sessions(self):
        import fcntl
        self.sequence(
            answer(call("edit_file", {"path": "old.txt", "new_str": "old-content"})),
            answer(text="old done"),
            answer(call("edit_file", {"path": "keep.txt", "new_str": "keep-content"})),
            answer(text="keep done"),
        )
        self.cli("run", "--name", "old1", "edit old")
        self.cli("run", "--name", "keep", "edit keep")
        space = next(p for p in self.home.glob("workspaces/*") if p.is_dir())
        objects = space / "objects"
        leases = space / "run/leases"
        orphan = objects / ("a" * 64)
        orphan.write_text("orphan-blob")
        journal_rows = [json.loads(line) for line in (space / "file_journal.jsonl").read_text().splitlines()]
        keep_hashes = {r["after_hash"] for r in journal_rows if r["path"] == "keep.txt"}
        old_hashes = {r["after_hash"] for r in journal_rows if r["path"] == "old.txt"}
        self.assertTrue(keep_hashes and old_hashes)

        # Negative test 1: holding leases/journal.lock blocks gc_objects() from deleting objects.
        with (leases / "journal.lock").open("a+") as jlk:
            fcntl.flock(jlk.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.cli("clean", "old1")
            self.assertTrue(orphan.exists())
            for h in old_hashes:
                self.assertTrue((objects / h).exists())
            fcntl.flock(jlk.fileno(), fcntl.LOCK_UN)

        # Negative test 2: holding leases/scan.lock also blocks gc_objects().
        self.api.respond = lambda _: answer(text="ok")
        self.cli("run", "--name", "old2", "noop")
        with (leases / "scan.lock").open("a+") as slk:
            fcntl.flock(slk.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.cli("clean", "old2")
            self.assertTrue(orphan.exists())
            fcntl.flock(slk.fileno(), fcntl.LOCK_UN)

        # Negative test 3: an online corps holding keep.lock prevents GC while active.
        w = self.window("keep", resume=True)
        self.cli("run", "--name", "old3", "noop")
        self.cli("clean", "old3")
        self.assertTrue(orphan.exists())
        w.exit()

        # Positive test: once locks are free, GC deletes orphan & cleaned-session objects
        # while preserving live offline session "keep" so rollback still works.
        self.cli("run", "--name", "old4", "noop")
        self.cli("clean", "old4")
        self.assertFalse(orphan.exists())
        for h in old_hashes:
            self.assertFalse((objects / h).exists())
        for h in keep_hashes:
            self.assertTrue((objects / h).exists())
        self.cli("rollback", "keep")
        self.assertFalse((self.root / "keep.txt").exists())

    def test_high_reserved_task_no_compaction_thrashing_and_completed_goal_accounting(self):
        self.config({"profiles": {"pair": {"context_limit": 8192, "compact_ratio": 0.8}}}, local=True)
        big_task = "TASK_HEADER\n" + ("A" * 22000) + "\nTASK_FOOTER"
        marker = "UNVIEWED_TOOL_OUTPUT_MARKER_12345"
        self.sequence(
            answer(call("shell", {"command": f"echo {marker}"})),
            answer(text="saw marker cleanly"),
        )
        self.cli("run", "--name", "thrash", big_task)
        self.assertEqual(len(self.api.requests), 2)
        # Step 2 must see the verbatim tool_result before any compaction can crush it.
        step2_input = json.dumps(self.api.requests[1][2]["input"])
        self.assertIn(marker, step2_input)
        self.assertIn("function_call_output", step2_input)
        events = self.events("thrash")
        # No mid-turn compaction between user_input and final assistant_output; end-of-turn compaction runs once.
        comp_indices = [i for i, e in enumerate(events) if e["type"] == "compaction"]
        final_idx = next(i for i, e in enumerate(events)
                         if e["type"] == "assistant_output" and e["payload"].get("final"))
        self.assertEqual(len(comp_indices), 1)
        self.assertGreater(comp_indices[0], final_idx)
        self.assertTrue(events[comp_indices[0]]["payload"].get("goal_completed"))
        # Log::account() must not count the huge completed active_task after goal_completed=true compaction.
        used_after = self.rows("thrash")[0]["context"]["used"]
        self.assertLess(used_after, 4500)

    def test_turn_error_closes_goal_visible_in_tail_and_zero_budget_compact_rejected(self):
        # Step 1 emits assistant narration + tool call, Step 2 fails with 400 -> turn_error.
        self.sequence(
            answer(call("shell", {"command": "echo hi"}), text="narration before failure"),
            (400, {"error": {"message": "bad upstream request detail"}}),
        )
        self.cli("run", "--name", "errturn", "aborted goal text", code=1)
        w = self.window("errturn", resume=True)
        turns = self.rpc("errturn", "tail_turns")["turns"]
        self.assertIn("narration before failure", turns[-1]["summary"])
        self.assertIn("bad upstream request detail", turns[-1]["summary"])
        # Manual /compact after turn_error must mark goal_completed=true so aborted goal is not resurrected.
        w.send("/compact")
        w.expect("已追加压缩")
        comp = [e for e in self.events("errturn") if e["type"] == "compaction"][-1]
        self.assertTrue(comp["payload"].get("goal_completed"))
        self.api.requests.clear()
        self.api.respond = lambda _: answer(text="fresh ok")
        w.send("brand new task")
        w.expect("fresh ok")
        user_msgs = wire_user_prompts(self.api.requests[-1][2])
        self.assertEqual(user_msgs[-1], "brand new task")
        self.assertNotIn("aborted goal text", user_msgs)
        w.exit()

        # Negative test: manual /compact with zero remaining budget fails instead of writing empty summary.
        self.config({"profiles": {"pair": {"context_limit": 200, "compact_ratio": 0.8}}}, local=True)
        w2 = self.window("errturn", resume=True)
        before_comps = sum(e["type"] == "compaction" for e in self.events("errturn"))
        w2.send("/compact")
        w2.expect("insufficient remaining context budget")
        w2.exit()
        after_comps = sum(e["type"] == "compaction" for e in self.events("errturn"))
        self.assertEqual(before_comps, after_comps)

    def test_crashed_nonfinal_assistant_without_tool_calls_repairs_and_rejects_oversize_event(self):
        from support import anthropic
        self.sequence(anthropic(text="initial"))
        self.cli("run", "--name", "crash", "--commander", "budget", "start")
        log_path = next(self.home.rglob("crash.jsonl"))
        rows = [json.loads(line) for line in log_path.read_text().splitlines()]
        # Simulate crash right after assistant_output(final=false) with zero tool_calls recorded.
        last_seq = rows[-1]["seq"]
        rows.append({
            **rows[-1],
            "seq": last_seq + 1, "parent_seq": last_seq, "type": "user_input",
            "payload": {"turn_id": 2, "text": "continue work", "label": "continue", "swarm": False},
        })
        rows.append({
            **rows[-1],
            "seq": last_seq + 2, "parent_seq": last_seq + 1, "type": "assistant_output",
            "payload": {"text": "calling tool...", "usage": {}, "final": False},
        })
        log_path.write_text("\n".join(json.dumps(r) for r in rows) + "\n")
        meta_path = next(self.home.rglob("crash.meta.json"))
        meta = json.loads(meta_path.read_text())
        meta.update(online=False, pid=0, unfinished=True)
        meta_path.write_text(json.dumps(meta))
        self.api.requests.clear()
        self.sequence(anthropic(text="repaired ok"))
        res = self.cli("resume", "crash")
        self.assertIn("repaired ok", res.stdout)
        # Replayed Anthropic messages must end on role="user" (no trailing assistant prefill).
        sent_msgs = self.api.requests[-1][2]["messages"]
        self.assertEqual(sent_msgs[-1]["role"], "user")

        # Negative test: >8 MiB event is rejected before writing so log reload is never bricked.
        huge_text = "Z" * (8 * 1024 * 1024 + 1024)
        self.sequence(anthropic(text=huge_text))
        res_big = self.cli("resume", "crash", "trigger huge", code=1)
        self.assertIn("8 MiB", res_big.stderr)
        # Log remains readable and valid after rejection.
        self.assertTrue(len(self.events("crash")) >= 3)

    def test_tui_empty_enter_rejects_approval_by_default_with_no_color(self):
        self.env["NO_COLOR"] = "1"
        w = self.window("tui", "--mode", "auto")
        self.sequence(
            answer(call("edit_file", {"path": "denied.txt", "new_str": "nope"})),
            answer(text='{"decision":"reject","reason":"needs human approval"}'),
            answer(text="rejected cleanly"),
        )
        w.send("write denied.txt")
        w.expect("裁决 [1/2/3] 默认拒绝")
        # Pressing Enter on an empty line must honor "默认拒绝" and reject immediately.
        w.send("")
        w.expect("rejected cleanly")
        w.exit()
        self.assertFalse((self.root / "denied.txt").exists())
        resolved = [e["payload"] for e in self.events("tui") if e["type"] == "approval_resolved"]
        self.assertEqual(resolved[-1]["decision"], "reject")

    def test_gc_objects_reclaims_rolled_back_and_untagged_blobs(self):
        # F-47: Cleaned session's operator rollback rows and legacy untagged rows must not pin blobs.
        import hashlib
        self.sequence(
            answer(call("edit_file", {"path": "gone.txt", "new_str": "gone-payload"})),
            answer(text="gone done"),
            answer(call("edit_file", {"path": "keep.txt", "new_str": "keep-payload"})),
            answer(text="keep done"),
        )
        self.cli("run", "--name", "rb", "create gone")
        self.cli("rollback", "rb")
        self.assertFalse((self.root / "gone.txt").exists())
        self.cli("run", "--name", "keep", "create keep")

        space = next(p for p in self.home.glob("workspaces/*") if p.is_dir())
        objects = space / "objects"
        gone_hash = hashlib.sha256(b"gone-payload").hexdigest()
        keep_hash = hashlib.sha256(b"keep-payload").hexdigest()
        legacy_hash = hashlib.sha256(b"legacy-payload").hexdigest()
        (objects / legacy_hash).write_text("legacy-payload")
        with (space / "file_journal.jsonl").open("a") as jf:
            jf.write(json.dumps({
                "actor": "legacy", "session_id": "", "turn_id": 1, "ts_ms": 1,
                "path": "legacy.txt", "via": "edit_file", "before_hash": "",
                "after_hash": legacy_hash, "before_mode": 420, "after_mode": 420,
                "patch": "", "reversible": True,
            }) + "\n")
        self.assertTrue((objects / gone_hash).exists())
        self.assertTrue((objects / legacy_hash).exists())

        self.cli("clean", "rb")
        self.assertFalse((objects / gone_hash).exists())
        self.assertFalse((objects / legacy_hash).exists())
        self.assertTrue((objects / keep_hash).exists())
        self.cli("rollback", "keep")
        self.assertFalse((self.root / "keep.txt").exists())

    def test_resolve_last_prefers_commander_over_swarm_board_and_skips_unreadable_dir(self):
        # F-49: resolve("last") prefers non-swarm_board sessions and tolerates unreadable dirs.
        import time
        self.sequence(answer(text="commander ok"))
        self.cli("run", "--name", "lead", "commander task")
        time.sleep(0.05)
        self.cli("board", "open", "--name", "newerboard", "--task", "board task")

        space = next(p for p in self.home.glob("workspaces/*") if p.is_dir())
        locked = space / "sessions" / "locked.sub"
        locked.mkdir()
        locked.chmod(0)
        self.addCleanup(lambda: locked.exists() and locked.chmod(0o700))

        # Default `context` (resolves "last") must select `lead`, not the newer swarm board.
        ctx = json.loads(self.cli("context").stdout)
        self.assertIn("commander task", json.dumps(ctx))
        listed = json.loads(self.cli("sessions", "--json").stdout)
        self.assertTrue(any(r["actor"] == "lead" for r in listed))

        # When only a swarm board session remains, `show` (resolve("last")) falls back to it.
        self.cli("clean", "lead")
        shown = self.cli("show").stdout
        self.assertIn("board_state", shown)

    def test_short_api_key_matching_tool_text_does_not_repeat_setup_meta(self):
        # F-51: A short local dummy API key (>=4 chars) matching tool descriptions must not
        # cause Log::setup() to append a duplicate session_meta on every model step.
        (self.root / "a.txt").write_text("hello\n")
        self.sequence(
            answer(call("read_file", {"path": "a.txt"}, "r1")),
            answer(call("read_file", {"path": "a.txt"}, "r2")),
            answer(text="done"),
        )
        self.cli("run", "--name", "shortkey", "read twice", env={"KILNCODE_API_KEY": "test"})
        setups = [e for e in self.events("shortkey")
                  if e["type"] == "session_meta" and e["payload"].get("kind") == "setup"]
        self.assertEqual(len(setups), 1)


if __name__ == "__main__":
    unittest.main()
