"""Additional collaboration, concurrency, and security boundary tests mixed into Collaboration."""
import json
import os
from pathlib import Path
import signal
import socket
import threading
import time

from support import KEY, answer, call, outputs, profiles, wire_user_prompts


class CollaborationExtra:
    def test_concurrent_shell_and_edit_file_do_not_block_and_attribute_cleanly(self):
        done_edit = threading.Event()

        def respond(body):
            who = wire_user_prompts(body)[0]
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
        receiver = self.window("rx", "--mode", "auto")
        sender = self.window("tx")
        self.sequence(answer(text='{"decision":"reject","reason":"ask first"}'),
                      answer(text="fresh local ok"))
        sender.send("@rx please run")
        receiver.expect("裁决 [1/2/3]")
        os.kill(receiver.p.pid, signal.SIGINT)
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
                audit_requests.append(json.loads(wire_user_prompts(body)[0]))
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
        w = self.window("resilient")
        sock_path = self.rows("resilient")[0]["socket"]
        # SHUT_WR after request still receives complete JSON response.
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(3)
        s.connect(sock_path)
        s.sendall(b'{"op":"snapshot"}\n')
        s.shutdown(socket.SHUT_WR)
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
