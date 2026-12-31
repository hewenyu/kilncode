"""Check the embedded dashboard over loopback with real socket-backed commanders."""
import http.client
import json
import os
import subprocess
import unittest
import urllib.parse

from support import BIN, CLI, answer, call, profiles


class Console(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.start_web(self.root, self.home)

    def start_web(self, cwd, home):
        args = [BIN, "ui"] if cwd == self.root and home == self.home else [BIN, "-C", str(self.root), "ui"]
        self.web = subprocess.Popen(args, cwd=cwd,
                                    env={**self.env, "KILNCODE_HOME": str(home)}, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(self.stop_web, self.web)
        self.web.stdout.readline()
        url = urllib.parse.urlsplit(self.web.stdout.readline().strip())
        self.assertEqual(url.hostname, "127.0.0.1")
        self.address, self.token = url.netloc, url.fragment
        self.assertGreaterEqual(len(self.token), 32)

    def stop_web(self, web):
        if web.poll() is None:
            web.terminate()
        web.communicate(timeout=6)

    def fetch(self, path, data=None, status=200, headers=None):
        conn = http.client.HTTPConnection(self.address, timeout=8)
        self.addCleanup(conn.close)
        h = {"X-Kiln-Token": self.token}
        h.update(headers or {})
        if data:
            h["Content-Type"] = "application/json"
        conn.request("POST" if data else "GET", path, json.dumps(data) if data else None, h)
        resp = conn.getresponse()
        self.assertEqual(resp.status, status, path)
        self.assertEqual(resp.getheader("Cache-Control"), "no-store")
        if path == "/api/events":
            self.addCleanup(resp.close)
            return resp
        body = resp.read().decode()
        self.assertNotIn(self.token, body)
        return json.loads(body) if path.startswith("/api") else body

    def test_send_is_bound_to_the_displayed_session(self):
        self.window("same")
        api = "/api/corps/same"
        row = self.rows("same")[0]
        msg = {"op": "send_msg", "content": "draft"}
        self.fetch(api, {**msg, "target_session_id": "older-session"}, 409)
        self.assertEqual(len(self.api.requests), 0)
        self.fetch(api, {**msg, "target_session_id": row["session_id"]})
        self.wait(lambda: len(self.api.requests) == 1)

    def test_stale_effort_cannot_change_a_different_model_in_the_same_session(self):
        self.window("shift")
        api = "/api/corps/shift"
        self.fetch(api, {"op": "switch_model", "role": "commander", "profile": "locked"})
        before = self.rpc("shift")["seq"]
        req = {"op": "set_reasoning", "role": "commander", "reasoning_level": "high"}
        self.fetch(api, {**req, "expected_profile": "pair"}, 409)
        self.assertEqual(before, self.rpc("shift")["seq"])
        self.fetch(api, {**req, "expected_profile": "locked"})
        self.assertFalse(self.api.requests)

    def test_recreated_name_rejects_stale_controls_and_routes(self):
        self.cli("run", "--name", "same", "old task")
        previous = self.rows("same")[0]["session_id"]
        self.cli("clean", "same")
        self.window("same")
        api = "/api/corps/same"
        before = self.rpc("same")
        self.assertNotEqual(previous, before["session_id"])
        for op in [{"op": "control", "action": "pause"},
                   {"op": "set_reasoning", "role": "commander", "reasoning_level": "max"},
                   {"op": "switch_model", "role": "commander", "profile": "locked"}]:
            with self.subTest(op=op):
                stale = {**op, "target_session_id": previous}
                self.assertIn("session changed", self.fetch(api, stale, 409)["error"])
                # The receiver must also check if a replacement occurs after Web lookup.
                result = self.cli("rpc", "same", json.dumps(stale), code=1)
                self.assertIn("session changed", result.stderr)
        after = self.rpc("same")
        for key in ("status", "routing", "seq"):
            self.assertEqual(before[key], after[key])
        self.fetch(api, {"op": "control", "action": "pause",
                         "target_session_id": before["session_id"]})
        self.assertEqual(self.rpc("same")["status"], "paused")
        self.fetch(api, {"op": "control", "action": "resume"})

    def test_embed_and_authenticate_every_control_request(self):
        self.assertIn("kilncode", self.fetch("/"))
        self.assertIn("resolve_approval", self.fetch("/app.js"))
        self.assertIn(".node", self.fetch("/style.css"))
        self.fetch("/api/corps", status=403, headers={"X-Kiln-Token": ""})
        self.fetch("/api/corps", status=403, headers={"Host": "untrusted.invalid"})
        self.fetch("/api/corps", status=403, headers={"Origin": "https://untrusted.invalid"})
        self.fetch("/api/corps/ci", {"op": "resume"}, 403, {"X-Kiln-Token": "wrong"})
        self.assertEqual(self.fetch("/api/corps")["corps"], [])

    def test_aggregator_physical_approval_and_live_updates(self):
        w = self.window("agent", "--mode", "auto", root=self.base / "subproject")
        api = "/api/corps/agent"
        self.assertEqual(self.fetch("/api/corps")["corps"][0]["corps_id"], "agent")
        stream = self.fetch("/api/events")

        def event(kind):
            for _ in range(100):
                line = stream.readline()
                if line.startswith(b"data: "):
                    e = json.loads(line[6:])
                    if e["type"] == kind:
                        return e
            self.fail("missing " + kind)

        self.assertEqual(event("subscribed")["corps_id"], "agent")
        self.fetch(api, {"op": "switch_model", "role": "commander", "profile": "locked"})
        self.assertEqual(event("model_switch")["payload"]["reasoning_level"], "high")
        self.fetch(api, {"op": "set_reasoning", "role": "commander", "reasoning_level": "max"}, 409)
        self.assertEqual(self.api.requests, [])
        self.sequence(answer(call("edit_file", {"path": "result", "new_str": "verified"})),
                      answer(text='{"decision":"reject","reason":"requires permission"}'),
                      answer(text="approved from web"))
        w.send("write a file")
        msg = event("approval_requested")["payload"]
        w.expect("裁决 [1/2/3]")
        self.fetch(api, {"op": "resolve_approval", "approval_id": msg["approval_id"],
                         "decision": "allow_once", "target_session_id": "prior"}, 409)
        self.fetch(api, {"op": "resolve_approval", "approval_id": msg["approval_id"], "decision": "allow_once"})
        w.expect("approved from web")
        self.assertEqual(event("approval_resolved")["payload"]["decision"], "allow_once")
        self.assertEqual(self.fetch(api, {"op": "journal"})["changes"][-1]["path"], "result")
        self.assertEqual((self.base / "subproject/result").read_text(), "verified")

    def test_resume_run_and_stop_headless(self):
        self.cli("run", "--name", "ci", "first")
        path = "/api/corps/ci"
        self.assertEqual(self.fetch(path, {"op": "tail_turns"})["turns"][0]["task"], "first")
        self.addCleanup(self.close_headless)
        self.fetch(path, {"op": "resume", "target_session_id": "prior"}, 409)
        self.assertFalse(self.rows("ci")[0]["online"])
        self.assertTrue(self.fetch(path, {"op": "resume"})["online"])
        self.fetch(path, {"op": "resume"}, 409)
        self.fetch(path, {"op": "control", "action": "pause"})
        self.fetch(path, {"op": "send_msg", "content": "second"})
        self.assertEqual(len(self.api.requests), 1)
        self.fetch(path, {"op": "control", "action": "resume"})
        self.wait(lambda: len(self.api.requests) == 2 and self.rows("ci")[0]["status"] == "idle")
        self.assertIn("second", self.fetch(path, {"op": "tail_turns"})["turns"][-1]["task"])
        self.assertEqual(self.fetch(path, {"op": "board"})["entries"], [])
        self.fetch(path, {"op": "control", "action": "shutdown"})
        self.wait(lambda: not self.rows("ci")[0]["online"])

    def close_headless(self):
        if self.rows("ci")[0]["online"]:
            self.rpc("ci", "control", action="shutdown")

    def test_multiline_full_text_and_concurrent_sse_streams(self):
        self.sequence(answer(text="line one\nline two\nline three"))
        self.cli("run", "--name", "multi", "task line 1\ntask line 2")
        turn = self.fetch("/api/corps/multi", {"op": "tail_turns"})["turns"][0]
        self.assertNotIn("\n", turn["summary"])
        self.assertIn("line one\nline two\nline three", turn["full_text"])
        self.assertIn("task line 1\ntask line 2", turn["full_task"])
        streams = [self.fetch("/api/events") for _ in range(10)]
        for s in streams:
            self.assertEqual(s.readline(), b": connected\n")
        # Control plane remains responsive despite 10 active SSE streams (ThreadPool(32)).
        corps = self.fetch("/api/corps")["corps"]
        self.assertEqual(corps[0]["corps_id"], "multi")

    def test_resume_uses_original_home_across_directory_changes(self):
        self.cli("run", "--name", "ci", "first")
        self.addCleanup(self.close_headless)
        original = self.rows("ci")[0]["session_id"]
        for cwd in (self.base, self.root):
            for home in (os.path.relpath(self.home, cwd), self.home):
                with self.subTest(cwd=cwd, home=home):
                    self.stop_web(self.web)
                    self.start_web(cwd, home)
                    self.assertEqual(self.fetch("/api/corps")["corps"][0]["session_id"], original)
                    api = "/api/corps/ci"
                    self.assertEqual(self.fetch(api, {"op": "resume"})["session_id"], original)
                    self.fetch(api, {"op": "control", "action": "shutdown"})
                    self.wait(lambda: not self.rows("ci")[0]["online"])
                    self.assertFalse(self.fetch("/api/corps")["corps"][0]["online"])

    def test_revision_orders_refreshes_without_new_log_events(self):
        self.window("watch")
        first = self.rpc("watch")
        self.rpc("watch", "control", action="pause")
        paused = self.rpc("watch")
        self.assertEqual(first["seq"], paused["seq"])
        self.assertGreater(paused.get("revision", 0), first.get("revision", 0))
        self.assertEqual(paused["revision"], self.fetch("/api/corps")["corps"][0]["revision"])

    def test_sec_fetch_site_cross_site_rejected(self):
        self.fetch("/api/corps", status=403, headers={"Sec-Fetch-Site": "cross-site"})
        self.assertEqual(self.fetch("/api/corps", headers={"Sec-Fetch-Site": "same-origin"})["corps"], [])
        self.assertEqual(self.fetch("/api/corps", headers={"Sec-Fetch-Site": "none"})["corps"], [])

    def test_sse_stream_cap_returns_429_without_starving_control(self):
        streams = [self.fetch("/api/events") for _ in range(16)]
        for s in streams:
            self.assertEqual(s.readline(), b": connected\n")
        err = self.fetch("/api/events", status=429)
        self.assertIn(b"too many", err.read())
        self.assertEqual(self.fetch("/api/corps")["corps"], [])

    def test_journal_works_with_dash_c_and_relative_home(self):
        self.sequence(answer(call("edit_file", {"path": "note.txt", "new_str": "hello"})),
                      answer(text="done"))
        self.cli("run", "--name", "ci", "write note")
        self.stop_web(self.web)
        rel_home = os.path.relpath(self.home, self.base)
        self.start_web(self.base, rel_home)
        changes = self.fetch("/api/corps/ci", {"op": "journal"})["changes"]
        self.assertEqual(changes[-1]["path"], "note.txt")

    def test_resume_startup_only_session_and_clean_removes_stderr_log(self):
        # Create a real startup-only session (log with open event, no .meta.json).
        self.cli("run", "--name", "seed", "init")
        run = next(self.home.rglob("seed.meta.json")).parent
        blocker = run / "boot.meta.json"
        blocker.mkdir()
        try:
            self.cli("run", "--name", "boot", "first", code=1)
        finally:
            blocker.rmdir()
        self.assertFalse((run / "boot.meta.json").exists())
        # Web resume must handle startup-only sessions without crashing on missing "socket".
        resumed = self.fetch("/api/corps/boot", {"op": "resume"})
        self.assertTrue(resumed["online"])
        self.addCleanup(lambda: any(r["corps_id"] == "boot" and r["online"] for r in self.rows())
                        and self.rpc("boot", "control", action="shutdown"))
        self.assertTrue((run / "boot.stderr.log").exists())
        self.fetch("/api/corps/boot", {"op": "control", "action": "shutdown"})
        self.wait(lambda: not self.rows("boot")[0]["online"])
        # kilncode clean must remove .stderr.log alongside other run artifacts.
        self.cli("clean", "boot")
        self.assertFalse((run / "boot.stderr.log").exists())

    def test_console_scrubs_secrets_and_enforces_op_allowlist(self):
        extra_secret = "sk-console-extra-secret-998877"
        self.stop_web(self.web)
        self.env["OPENAI_API_KEY"] = extra_secret
        self.start_web(self.root, self.home)
        w = self.window("scrub")
        w.send("/post board-secret " + extra_secret)
        w.expect("已发送到战情板")
        self.sequence(
            answer(call("edit_file", {"path": "leak.txt", "new_str": "val=" + extra_secret})),
            answer(text="done " + extra_secret),
        )
        w.send("task with " + extra_secret)
        w.expect("done ")

        api = "/api/corps/scrub"
        corps_body = json.dumps(self.fetch("/api/corps"), ensure_ascii=False)
        snap_body = json.dumps(self.fetch(api, {"op": "snapshot"}), ensure_ascii=False)
        board_body = json.dumps(self.fetch(api, {"op": "board"}), ensure_ascii=False)
        journal_body = json.dumps(self.fetch(api, {"op": "journal"}), ensure_ascii=False)
        turns_body = json.dumps(self.fetch(api, {"op": "tail_turns"}), ensure_ascii=False)
        for label, payload in (
            ("corps", corps_body),
            ("snapshot", snap_body),
            ("board", board_body),
            ("journal", journal_body),
            ("tail_turns", turns_body),
        ):
            with self.subTest(endpoint=label):
                self.assertNotIn(extra_secret, payload)
                self.assertIn("[REDACTED]", payload)

        # Unknown UDS operations must be rejected by the web allowlist before rpc().
        err = self.fetch(api, {"op": "bogus_internal_op"}, status=409)
        self.assertIn("unsupported control operation", err["error"])

    def test_rpc_interrupts_promptly_on_sigint(self):
        import signal, socket, time

        self.cli("run", "--name", "hung", "seed")
        meta_path = next(self.home.rglob("hung.meta.json"))
        sock_path = meta_path.with_name("hung.sock")
        lock_path = meta_path.with_name("hung.lock")
        if sock_path.exists():
            sock_path.unlink()
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(str(sock_path))
        srv.listen(4)
        self.addCleanup(srv.close)
        self.addCleanup(lambda: sock_path.exists() and sock_path.unlink())
        # Keep lock held and mark meta online so find_corps treats the socket as live.
        import fcntl
        lock_fd = os.open(lock_path, os.O_CREAT | os.O_RDWR, 0o600)
        fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        self.addCleanup(os.close, lock_fd)
        meta = json.loads(meta_path.read_text())
        meta.update(online=True, pid=os.getpid())
        meta_path.write_text(json.dumps(meta))

        srv.settimeout(5.0)
        proc = subprocess.Popen(
            [BIN, "rpc", "hung", '{"op":"snapshot"}'],
            cwd=self.root, env=self.env, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        self.addCleanup(lambda: proc.poll() is None and (proc.kill(), proc.wait()))
        conn, _ = srv.accept()
        self.addCleanup(conn.close)
        conn.settimeout(5.0)
        self.assertTrue(conn.recv(4096), "rpc client should send request before blocking")
        t0 = time.monotonic()
        proc.send_signal(signal.SIGINT)
        _, stderr = proc.communicate(timeout=4)
        elapsed = time.monotonic() - t0
        self.assertEqual(proc.returncode, 130, stderr)
        self.assertLess(elapsed, 1.5)


if __name__ == "__main__":
    unittest.main()
