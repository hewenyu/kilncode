"""Verify mid-turn steering, pre-write feedback, timing telemetry, approval cards,
partial delivery on halt, compaction preservation, and setup env-key reuse."""
import http.server
import json
import os
import socket
import threading
import time
import unittest

from support import CLI, Window, answer, anthropic, call, profiles, stream, use


def openai_sse(text="", calls=()):
    events = [{"type": "response.created", "response": {"id": "resp_1", "status": "in_progress"}}]
    if text:
        events.append({"type": "response.output_text.delta", "delta": text})
    events.append({"type": "response.completed", "response": answer(*calls, text=text)})
    return stream(*events)


class SteeringAndFeedback(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.env["NO_COLOR"] = "1"
        # Ensure tests that verify missing/specific env vars never inherit host secrets.
        for key in ("OPENAI_API_KEY", "ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN"):
            self.env.pop(key, None)

    def open_win(self, name, *extra, dims=(28, 110)):
        w = Window(self.env, self.root, name, *extra, dimensions=dims)
        self.addCleanup(w.exit)
        w.expect(name + " ›", timeout=4)
        return w

    def send_cr(self, w, text):
        os.write(w.master, (text + "\r").encode())

    def test_prewrite_feedback_visible_in_noninteractive_stderr_and_timing_logged(self):
        old_file = self.root / "pelican.html"
        old_file.write_text("OLD-PELICAN")
        prewrite = "保留 pelican.html，另建 pelican-bike.html"
        final = "已新建 pelican-bike.html，旧图未修改。"
        self.sequence(
            openai_sse(
                text=prewrite,
                calls=[call("edit_file", {"path": "pelican-bike.html", "new_str": "<svg>bike</svg>"})],
            ),
            openai_sse(text=final),
        )
        p = self.cli("run", "--name", "prewrite", "draw a pelican on a bike")
        self.assertIn(prewrite, p.stderr)
        self.assertEqual(p.stdout.strip(), final)
        self.assertNotIn(prewrite, p.stdout)
        self.assertNotIn("本轮交付", p.stderr)
        self.assertEqual(old_file.read_text(), "OLD-PELICAN")
        self.assertEqual((self.root / "pelican-bike.html").read_text(), "<svg>bike</svg>")
        outputs = [e["payload"] for e in self.events("prewrite") if e["type"] == "assistant_output"]
        self.assertEqual(len(outputs), 2)
        for out in outputs:
            timing = out.get("timing")
            self.assertIsInstance(timing, dict, out)
            self.assertGreaterEqual(timing["first_visible_text_ms"], 0)
            self.assertGreaterEqual(timing["stream_ms"], 0)

    def test_simple_greeting_stays_lean_without_delivery_spam(self):
        self.sequence(answer(text="你好，有什么可以帮你？"))
        w = self.open_win("lean")
        self.send_cr(w, "hello")
        out = w.expect("你好，有什么可以帮你？", timeout=4)
        tail = w.expect("lean ›", timeout=3)
        self.assertEqual(len(self.api.requests), 1)
        self.assertFalse(any(e["type"] == "tool_call" for e in self.events("lean")))
        self.assertNotIn("本轮交付", out + tail)

    def test_midturn_enter_steering_skips_unexecuted_conflicting_write_both_protocols(self):
        steering = "别覆盖旧图，改新建 v2.html"
        for proto, commander in [("openai_responses", "pair"), ("anthropic_messages", "budget")]:
            with self.subTest(protocol=proto):
                self.api.requests.clear()
                target = self.root / "pelican.html"
                target.write_text("ORIGINAL")
                v2 = self.root / "v2.html"
                started = self.root / "steer_tool_started"
                rel = self.root / "steer_tool_release"
                for path in (v2, started, rel, self.root / "should-not-run"):
                    path.unlink(missing_ok=True)
                hold_cmd = (
                    "touch steer_tool_started; while [ ! -f steer_tool_release ]; "
                    "do sleep 0.05; done; echo tool1-done"
                )

                def respond(body, proto=proto):
                    if len(self.api.requests) == 1:
                        if proto == "openai_responses":
                            return answer(
                                call("shell", {"command": hold_cmd}, "c0"),
                                call("edit_file", {"path": "pelican.html", "replace_all": True,
                                                   "new_str": "OVERWRITTEN"}, "c1"),
                                call("shell", {"command": "touch should-not-run"}, "c2"),
                            )
                        return anthropic(
                            use("shell", {"command": hold_cmd}, "t0"),
                            use("edit_file", {"path": "pelican.html", "replace_all": True,
                                              "new_str": "OVERWRITTEN"}, "t1"),
                            use("shell", {"command": "touch should-not-run"}, "t2"),
                        )
                    if len(self.api.requests) == 2:
                        if proto == "openai_responses":
                            return answer(call("edit_file", {"path": "v2.html", "new_str": "V2"}, "c3"))
                        return anthropic(use("edit_file", {"path": "v2.html", "new_str": "V2"}, "t3"))
                    return answer(text="done v2") if proto == "openai_responses" else anthropic(text="done v2")

                self.api.respond = respond
                name = "steer_" + proto.split("_")[0]
                w = self.open_win(name, "--commander", commander)
                self.send_cr(w, "update pelican")
                self.wait(lambda: started.exists())
                # Enter during active tool 1 queues a Steer that skips remaining unexecuted calls.
                self.send_cr(w, steering)
                time.sleep(0.15)
                rel.write_text("go")
                out = w.expect("done v2", timeout=6)
                w.expect(name + " ›", timeout=3)
                self.assertIn("已注入补充指令", out)
                # Conflicting overwrite and sibling call must never have executed.
                self.assertEqual(target.read_text(), "ORIGINAL")
                self.assertFalse((self.root / "should-not-run").exists())
                self.assertEqual(v2.read_text(), "V2")
                tool_results = [e["payload"] for e in self.events(name) if e["type"] == "tool_result"]
                skipped = [r for r in tool_results if r["status"] == "skipped_by_steering"]
                self.assertEqual(len(skipped), 2)
                second_body = json.dumps(self.api.requests[1][2], ensure_ascii=False)
                self.assertIn(steering, second_body)
                self.assertIn("用户中途纠偏指令", second_body)
                # Cross-protocol replay via `kilncode context` and `resume --commander <other>` must be valid.
                other = "budget" if commander == "pair" else "pair"
                replayed = json.loads(self.cli("context", name, "--step", "2").stdout)
                replayed_text = json.dumps(replayed, ensure_ascii=False)
                self.assertIn(steering, replayed_text)
                self.assertIn("用户中途纠偏指令", replayed_text)
                self.assertIn("Skipped before execution", replayed_text)
                w.exit()
                self.sequence(
                    anthropic(text="cross-ok") if other == "budget" else answer(text="cross-ok")
                )
                self.cli("resume", name, "--commander", other, "continue")

    def test_midturn_enter_preempts_inflight_stream_and_tab_does_not_preempt(self):
        # 1. Enter during an active SSE stream preempts immediately (< 2.5s vs 10s block),
        #    retracting the partial draft with zero upstream_retry or turn_error events.
        stream_started = threading.Event()
        stream_release = threading.Event()
        sse_requests = []

        class SlowSSEHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                sse_requests.append(body)
                idx = len(sse_requests)
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()
                try:
                    if idx == 1:
                        chunks = [
                            {"type": "response.created", "response": {"id": "resp_slow", "status": "in_progress"}},
                            {"type": "response.reasoning.delta", "delta": "long thinking..."},
                            {"type": "response.output_text.delta", "delta": "stale draft"},
                        ]
                        for ev in chunks:
                            self.wfile.write(("data: " + json.dumps(ev) + "\r\n\r\n").encode())
                            self.wfile.flush()
                        stream_started.set()
                        stream_release.wait(10)
                        done_ev = {"type": "response.completed", "response": answer(text="stale done")}
                        self.wfile.write(("data: " + json.dumps(done_ev) + "\r\n\r\n").encode())
                        self.wfile.flush()
                    else:
                        data = openai_sse(text="white static done")
                        self.wfile.write(data)
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass

        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), SlowSSEHandler)
        t = threading.Thread(target=srv.serve_forever, args=(0.02,), daemon=True)
        t.start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        self.addCleanup(stream_release.set)
        self.config(profiles(f"http://127.0.0.1:{srv.server_port}"))

        steer_text = "改成白底静态图"
        w = self.open_win("preempt")
        self.send_cr(w, "draw animated dark pelican")
        self.assertTrue(stream_started.wait(4))
        w.expect("stale draft", timeout=3)
        t0 = time.monotonic()
        self.send_cr(w, steer_text)
        w.expect("已加入中途引导", timeout=3)
        out = w.expect("white static done", timeout=4)
        elapsed = time.monotonic() - t0
        w.expect("preempt ›", timeout=3)
        self.assertLess(elapsed, 2.5, f"expected instant stream preemption, took {elapsed:.2f}s")
        self.assertIn("已注入补充指令", out)
        self.assertEqual(len(sse_requests), 2)
        second_text = json.dumps(sse_requests[1], ensure_ascii=False)
        self.assertIn(steer_text, second_text)
        self.assertIn("用户中途纠偏指令", second_text)
        evts = self.events("preempt")
        self.assertFalse(any(e["type"] in ("upstream_retry", "turn_error", "tool_call") for e in evts))
        outputs = [e["payload"]["text"] for e in evts if e["type"] == "assistant_output"]
        self.assertEqual(outputs, ["white static done"])
        replayed = json.loads(self.cli("context", "preempt", "--step", "2").stdout)
        self.assertEqual(replayed, sse_requests[1])
        w.exit()

        # 2. Tab (FollowUp) must NOT preempt an in-flight stream and must NOT skip step-1 tools.
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.api.requests.clear()
        tab_wait, tab_release = threading.Event(), threading.Event()
        self.addCleanup(tab_release.set)

        def tab_respond(body):
            if len(self.api.requests) == 1:
                tab_wait.set()
                tab_release.wait(8)
                return answer(call("edit_file", {"path": "keep_me.txt", "new_str": "NOT-SKIPPED"}, "k1"))
            return answer(text="tab-done")

        self.api.respond = tab_respond
        w2 = self.open_win("tabkeep")
        self.send_cr(w2, "create keep_me")
        self.assertTrue(tab_wait.wait(4))
        os.write(w2.master, b"follow up after step\t")
        w2.expect("已排队 1 条", timeout=3)
        time.sleep(0.25)
        self.assertEqual(len(self.api.requests), 1, "Tab must not preempt in-flight model request")
        tab_release.set()
        out2 = w2.expect("tab-done", timeout=6)
        w2.expect("tabkeep ›", timeout=3)
        self.assertIn("已注入补充指令", out2)
        self.assertEqual((self.root / "keep_me.txt").read_text(), "NOT-SKIPPED")
        self.assertFalse(any(
            e["type"] == "tool_result" and e["payload"].get("status") == "skipped_by_steering"
            for e in self.events("tabkeep")
        ))
        self.assertIn("follow up after step", json.dumps(self.api.requests[1][2], ensure_ascii=False))

    def test_uds_steer_rpc_preempts_active_turn_and_rejects_idle(self):
        def raw_rpc(sock_path, payload):
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(4)
                s.connect(sock_path)
                s.sendall((json.dumps(payload) + "\n").encode())
                line = s.makefile("rb").readline()
                return json.loads(line)

        waiting, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            if len(self.api.requests) == 1:
                waiting.set()
                release.wait(10)
                return answer(text="stale-rpc-reply")
            return answer(text="rpc-steered-ok")

        self.api.respond = respond
        w = self.open_win("rpcsteer")
        sock_path = self.rows("rpcsteer")[0]["socket"]
        # Idle and empty steers must be rejected cleanly.
        idle_res = raw_rpc(sock_path, {"op": "steer", "content": "too early"})
        self.assertFalse(idle_res["ok"])
        self.assertIn("idle", idle_res["error"])
        empty_res = raw_rpc(sock_path, {"op": "steer", "content": "   "})
        self.assertFalse(empty_res["ok"])

        self.send_cr(w, "slow task")
        self.assertTrue(waiting.wait(4))
        t0 = time.monotonic()
        ack = raw_rpc(sock_path, {"op": "steer", "content": "rpc instant steer"})
        self.assertEqual(ack, {"ok": True, "queued": True, "mode": "mid_turn_steer"})
        out = w.expect("rpc-steered-ok", timeout=4)
        elapsed = time.monotonic() - t0
        w.expect("rpcsteer ›", timeout=3)
        self.assertLess(elapsed, 2.5, f"expected instant UDS steer preemption, took {elapsed:.2f}s")
        self.assertIn("已注入补充指令", out)
        self.assertEqual(len(self.api.requests), 2)
        second = json.dumps(self.api.requests[1][2], ensure_ascii=False)
        self.assertIn("rpc instant steer", second)
        self.assertIn("用户中途纠偏指令", second)
        evts = self.events("rpcsteer")
        self.assertFalse(any(e["type"] in ("upstream_retry", "turn_error") for e in evts))

    def test_tool_phase_typeahead_and_approval_preserve_draft_without_auto_approve(self):
        started = self.root / "tool_started"
        rel = self.root / "tool_release"
        shell_cmd = (
            "touch tool_started; while [ ! -f tool_release ]; do sleep 0.05; done; echo shell-finished"
        )
        self.sequence(
            answer(call("shell", {"command": shell_cmd}, "s1")),
            answer(text='{"decision":"allow","reason":"wait command"}'),
            answer(call("shell", {"command": "touch must-not-auto-run"}, "s2")),
            answer(text='{"decision":"reject","reason":"manual gate"}'),
            answer(text="after reject"),
        )
        w = self.open_win("draft", "--mode", "auto")
        self.send_cr(w, "run long tool then gated command")
        self.wait(lambda: started.exists())
        # Type draft without Enter while shell is running.
        os.write(w.master, b"pending draft")
        time.sleep(0.25)
        rel.write_text("go")
        w.expect("裁决 [1/2/3]", timeout=6)
        time.sleep(0.2)
        # Typeahead must never auto-approve the modal.
        self.assertFalse((self.root / "must-not-auto-run").exists())
        self.send_cr(w, "3 stop")
        w.expect("after reject", timeout=4)
        self.assertFalse((self.root / "must-not-auto-run").exists())
        w.expect("draft › pending draft", timeout=4)

    def test_halted_after_write_renders_partial_delivery_and_paths(self):
        # 1. Non-interactive `kilncode run`: 5 consecutive HTTP 500 -> Halted (exit code 3).
        self.sequence(
            answer(call("edit_file", {"path": "out.html", "new_str": "<p>partial</p>"})),
            (500, {"error": "boom1"}),
            (500, {"error": "boom2"}),
            (500, {"error": "boom3"}),
            (500, {"error": "boom4"}),
            (500, {"error": "boom5"}),
        )
        p = self.cli("run", "--name", "halt_cli", "write out.html", code=3)
        self.assertEqual((self.root / "out.html").read_text(), "<p>partial</p>")
        self.assertIn("本轮交付（已暂停）", p.stderr)
        self.assertIn("out.html", p.stderr)
        self.assertIn("未验证", p.stderr)
        self.assertIn("/rollback", p.stderr)

        # 2. Interactive PTY: halt after write, then send "继续" and verify final delivery keeps out.html.
        (self.root / "out.html").unlink()
        self.sequence(
            answer(call("edit_file", {"path": "out.html", "new_str": "<p>kept</p>"})),
            (500, {"error": "boom1"}),
            (500, {"error": "boom2"}),
            (500, {"error": "boom3"}),
            (500, {"error": "boom4"}),
            (500, {"error": "boom5"}),
            answer(text="resumed complete"),
        )
        w = self.open_win("halt_tui")
        self.send_cr(w, "write out.html")
        w.expect("连续 5 次请求失败已暂停", timeout=8)
        w.expect("本轮交付（已暂停）", timeout=4)
        w.expect("out.html", timeout=2)
        w.expect("未验证", timeout=2)
        w.expect("/rollback", timeout=2)
        w.expect("halt_tui ›", timeout=3)
        self.send_cr(w, "继续")
        w.expect("resumed complete", timeout=4)
        w.expect("本轮交付", timeout=3)
        w.expect("out.html", timeout=2)
        w.expect("halt_tui ›", timeout=3)

    def test_edit_file_approval_card_shows_delete_replace_all_and_multiline_diff(self):
        (self.root / "victim.txt").write_text("gone soon")
        (self.root / "multi.txt").write_text("line one\nline two\nline three\n")
        self.sequence(
            answer(call("edit_file", {"path": "victim.txt", "delete": True}, "e1")),
            answer(text='{"decision":"reject","reason":"review delete"}'),
            answer(text="delete denied"),
            answer(call("edit_file", {"path": "multi.txt", "replace_all": True,
                                      "old_str": "line one\nline two",
                                      "new_str": "new alpha\nnew beta"}, "e2")),
            answer(text='{"decision":"reject","reason":"review replace"}'),
            answer(text="replace denied"),
        )
        w = self.open_win("apcard", "--mode", "auto")
        self.send_cr(w, "delete file")
        del_card = w.expect("裁决 [1/2/3]", timeout=4)
        self.assertIn("[删除文件]", del_card)
        self.send_cr(w, "3 stop")
        w.expect("delete denied", timeout=4)
        self.assertTrue((self.root / "victim.txt").exists())
        w.expect("apcard ›", timeout=3)

        self.send_cr(w, "replace file")
        rep_card = w.expect("裁决 [1/2/3]", timeout=4)
        self.assertIn("[整文件替换]", rep_card)
        self.assertIn("- line one", rep_card)
        self.assertIn("- line two", rep_card)
        self.assertIn("+ new alpha", rep_card)
        self.assertIn("+ new beta", rep_card)
        self.send_cr(w, "3 stop")
        w.expect("replace denied", timeout=4)
        self.assertEqual((self.root / "multi.txt").read_text(), "line one\nline two\nline three\n")

    def test_compaction_preserves_active_user_steering_and_long_note(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["pair"]["context_limit"] = 8192
        cfg["profiles"]["pair"]["compact_ratio"] = 0.8
        self.config(cfg)
        long_steering = "必须保留这段超过五百字节的中途纠偏要求：" + ("keep-edge-rule-" * 42) + "END-MARKER"
        self.assertGreater(len(long_steering.encode()), 500)
        waiting, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def high_usage(resp):
            resp["usage"] = {"input_tokens": 8400, "output_tokens": 64}
            return resp

        def respond(body):
            n = len(self.api.requests)
            if n == 1:
                waiting.set()
                release.wait(8)
                return high_usage(answer(call("shell", {"command": "echo first"}, "c1")))
            if n == 2:
                return high_usage(answer(call("shell", {"command": "echo second"}, "c2")))
            return answer(text="compaction done")

        self.api.respond = respond
        w = self.open_win("cmp")
        self.send_cr(w, "long task")
        self.assertTrue(waiting.wait(4))
        self.send_cr(w, long_steering)
        w.expect("已加入中途引导", timeout=3)
        release.set()
        w.expect("compaction done", timeout=8)
        w.expect("cmp ›", timeout=3)
        self.assertTrue(any(e["type"] == "compaction" for e in self.events("cmp")))
        # Verify steering survives both initial compaction (step 2) and post-sent compaction (step 3).
        for idx in (1, 2):
            body_text = json.dumps(self.api.requests[idx][2], ensure_ascii=False)
            self.assertIn(long_steering, body_text, f"missing steering in request #{idx + 1}")
            self.assertIn("用户中途纠偏指令", body_text)

    def test_setup_wizard_detects_env_key_without_plaintext_secret(self):
        fake_key = "sk-fake-openai-env-token-123456"
        cfg_file = self.home / "config.yaml"
        cfg_file.unlink(missing_ok=True)
        url = self.env.pop("KILNCODE_BASE_URL")
        self.env.pop("KILNCODE_API_KEY", None)
        self.env["OPENAI_API_KEY"] = fake_key

        # Intercept outbound CONNECT locally so the test never leaves 127.0.0.1.
        connects = []

        class ProxyHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_CONNECT(self):
                connects.append(self.path)
                self.send_response(502)
                self.end_headers()

        proxy = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ProxyHandler)
        t = threading.Thread(target=proxy.serve_forever, args=(0.02,), daemon=True)
        t.start()
        self.addCleanup(proxy.server_close)
        self.addCleanup(proxy.shutdown)
        proxy_url = f"http://127.0.0.1:{proxy.server_port}"
        wiz_env = {**self.env, "HTTPS_PROXY": proxy_url, "https_proxy": proxy_url,
                   "ALL_PROXY": proxy_url, "all_proxy": proxy_url, "NO_PROXY": "", "no_proxy": ""}

        # Negative counterexample: custom loopback URL must NOT auto-detect OPENAI_API_KEY.
        w_custom = Window(wiz_env, self.root, "cust")
        self.addCleanup(w_custom.exit)
        for label, value in [("Enter 开始配置", ""), ("选择服务预设", "自定义服务 (OpenAI"),
                             ("Base URL", url)]:
            w_custom.expect(label, timeout=4)
            w_custom.send(value)
        key_screen = w_custom.expect("输入 API 密钥", timeout=4)
        self.assertNotIn("检测到环境变量 OPENAI_API_KEY", key_screen)
        w_custom.exit()

        # Built-in OpenAI preset detects OPENAI_API_KEY, reuses it on Enter, and stores api_key_env only.
        w = Window(wiz_env, self.root, "wiz")
        self.addCleanup(w.exit)
        w.expect("Enter 开始配置", timeout=4)
        w.send("")
        w.expect("选择服务预设", timeout=4)
        w.send("OpenAI")
        detected = w.expect("输入 API 密钥", timeout=4)
        self.assertIn("检测到环境变量 OPENAI_API_KEY", detected)
        w.send("")  # Enter reuses OPENAI_API_KEY without typing plaintext
        w.expect("手动输入模型 ID", timeout=6)
        self.assertTrue(any("api.openai.com" in target for target in connects), connects)
        w.send("gpt-env-test")
        w.expect("选择推理强度", timeout=4)
        w.send("high")
        w.expect("确认提供商", timeout=4)
        confirm = w.expect("Enter 确认", timeout=4)
        self.assertIn("复用环境变量 OPENAI_API_KEY", confirm)
        w.send("")
        w.expect("已保存", timeout=4)
        saved = cfg_file.read_text()
        self.assertRegex(saved, r'api_key_env:\s*"?OPENAI_API_KEY"?')
        self.assertNotIn(fake_key, saved)
        w.exit()

        # Re-target the saved provider to loopback and verify runtime sends Authorization: Bearer <fake>.
        self.api.get_respond = lambda *_: (200, {"data": [{"id": "gpt-env-test"}]})
        cfg_file.write_text(saved.replace("https://api.openai.com/v1", url + "/v1"))
        self.api.requests.clear()
        self.cli("run", "--name", "envrun", "ping")
        path, headers, _ = self.api.requests[0]
        self.assertEqual(path, "/v1/responses")
        self.assertEqual(headers.get("Authorization"), "Bearer " + fake_key)


if __name__ == "__main__":
    unittest.main()
