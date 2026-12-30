"""Exercise live stream telemetry, resilient limit retries, partial max_tokens, and interactive halt."""
import http.server
import json
import threading
import unittest

from support import CLI, answer, call, profiles, stream, use


def _start_server(handler_cls):
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler_cls)
    t = threading.Thread(target=srv.serve_forever, args=(0.02,), daemon=True)
    t.start()
    return srv, t


class ProtocolsTelemetry(CLI):
    def test_retry_after_zero_precedence_and_separate_ceiling(self):
        attempts = []

        class HeaderPolicyHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                _ = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                n = len(attempts)
                attempts.append(n)
                if n == 0:
                    # Retry-After: 0 must retry immediately (0ms), not fall back to base_delay_ms.
                    self.send_response(429)
                    self.send_header("Retry-After", "0")
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                elif n == 1:
                    # Retry-After-Ms must win over Retry-After regardless of header order.
                    self.send_response(429)
                    self.send_header("Retry-After-Ms", "5")
                    self.send_header("Retry-After", "60")
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                elif n == 2:
                    # Server Retry-After (250ms) exceeds max_delay_ms (50ms) up to retry_after_max_ms (300ms).
                    self.send_response(429)
                    self.send_header("Retry-After", "0.25")
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                else:
                    data = json.dumps(answer(text="retry-policy-ok")).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)

        srv, _ = _start_server(HeaderPolicyHandler)
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        self.config({
            "retry": {"base_delay_ms": 200, "max_delay_ms": 50, "retry_after_max_ms": 300},
            "profiles": {"flash": {"base_url": f"http://127.0.0.1:{srv.server_port}"}},
        })
        res = self.cli("run", "--name", "ra_pol", "hi")
        self.assertEqual(res.stdout, "retry-policy-ok\n")
        delays = [e["payload"]["delay_ms"] for e in self.events("ra_pol") if e["type"] == "upstream_retry"]
        self.assertEqual(delays, [0, 5, 250])

        # Config validation rejects retry_after_max_ms > 300000.
        self.config({"retry": {"retry_after_max_ms": 300001}}, local=True)
        self.assertIn("retry_after_max_ms", self.cli("models", code=1).stderr)

    def test_sse_numeric_codes_expanded_limit_errors_and_reset_ms(self):
        self.config({"retry": {"base_delay_ms": 1, "max_delay_ms": 5, "retry_after_max_ms": 500}})
        self.sequence(
            b'event: error\ndata: {"type":"error","error":{"code":429,"retry_after_ms":12,"message":"slow"}}\n\n',
            b'event: error\ndata: {"type":"error","error":{"code":529,"message":"overloaded"}}\n\n',
            b'event: error\ndata: {"type":"error","error":{"type":"TOO_MANY_REQUESTS","reset_ms":15}}\n\n',
            stream({
                "type": "response.failed",
                "response": {"error": {"code": "concurrency_limit_exceeded", "retry_after": 0.02}},
            }),
            answer(text="sse-limit-recovered"),
        )
        res = self.cli("run", "--name", "sse_lim", "go")
        self.assertEqual(res.stdout, "sse-limit-recovered\n")
        delays = [e["payload"]["delay_ms"] for e in self.events("sse_lim") if e["type"] == "upstream_retry"]
        self.assertEqual(len(delays), 4)
        self.assertEqual(delays[0], 12)
        self.assertEqual(delays[2], 15)
        self.assertEqual(delays[3], 20)

        # Permanent invalid_request_error still fails immediately (0 retries).
        self.api.requests.clear()
        self.sequence(b'event: error\ndata: {"type":"error","error":{"type":"invalid_request_error","message":"bad"}}\n\n')
        self.cli("run", "--name", "sse_perm", "go", code=1)
        self.assertEqual(len(self.api.requests), 1)

    def test_http_403_waf_rate_limit_retries_while_bare_403_rejects(self):
        mode = ["cf"]
        calls = []

        class Waf403Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                _ = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                calls.append(mode[0])
                if mode[0] == "cf" and len(calls) == 1:
                    self.send_response(403)
                    self.send_header("cf-mitigated", "challenge")
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                elif mode[0] == "ra" and len(calls) == 1:
                    self.send_response(403)
                    self.send_header("Retry-After", "0")
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                elif mode[0] == "body" and len(calls) == 1:
                    payload = b'{"error":"Rate limit exceeded for tenant"}'
                    self.send_response(403)
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)
                elif mode[0] == "bare":
                    self.send_response(403)
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                else:
                    data = json.dumps(answer(text="ok-" + mode[0])).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)

        srv, _ = _start_server(Waf403Handler)
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        self.config({
            "retry": {"base_delay_ms": 1, "max_delay_ms": 10},
            "profiles": {"flash": {"base_url": f"http://127.0.0.1:{srv.server_port}"}},
        })
        for case in ("cf", "ra", "body"):
            mode[0] = case
            calls.clear()
            res = self.cli("run", "--name", "f403_" + case, "hi")
            self.assertEqual(res.stdout, f"ok-{case}\n")
            self.assertEqual(len(calls), 2)
            retries = [e["payload"] for e in self.events("f403_" + case) if e["type"] == "upstream_retry"]
            self.assertEqual(len(retries), 1)
            if case == "ra":
                self.assertEqual(retries[0]["delay_ms"], 0)

        mode[0] = "bare"
        calls.clear()
        res = self.cli("run", "--name", "f403_bare", "hi", code=1)
        self.assertIn("HTTP 403", res.stderr)
        self.assertEqual(len(calls), 1)
        self.assertFalse(any(e["type"] == "upstream_retry" for e in self.events("f403_bare")))

    def test_partial_max_tokens_and_response_incomplete_preservation(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        self.config(cfg)

        # 1. Anthropic SSE stop_reason="max_tokens" with partial text & no calls preserves text.
        self.sequence(stream(
            {"type": "message_start", "message": {"role": "assistant", "usage": {"input_tokens": 10}}},
            {"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}},
            {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "partial anthropic"}},
            {"type": "content_block_stop", "index": 0},
            {"type": "message_delta", "delta": {"stop_reason": "max_tokens"}, "usage": {"output_tokens": 20}},
            {"type": "message_stop"},
        ))
        res_ant = self.cli("run", "--name", "trunc_ant", "--commander", "budget", "write long")
        self.assertEqual(res_ant.stdout, "partial anthropic\n")
        ant_out = [e for e in self.events("trunc_ant") if e["type"] == "assistant_output"][-1]
        self.assertEqual(ant_out["payload"]["text"], "partial anthropic")

        # 2. OpenAI Responses SSE response.incomplete (max_output_tokens) preserves text.
        self.sequence(stream(
            {"type": "response.output_text.delta", "delta": "partial "},
            {"type": "response.incomplete", "response": {
                "status": "incomplete",
                "incomplete_details": {"reason": "max_output_tokens"},
                "output": [{"type": "message", "content": [{"type": "output_text", "text": "partial responses"}]}],
                "usage": {"input_tokens": 12, "output_tokens": 30},
            }},
        ))
        res_resp = self.cli("run", "--name", "trunc_resp", "--commander", "fast", "write long")
        self.assertEqual(res_resp.stdout, "partial responses\n")

        # 3. OpenAI Responses plain JSON status="incomplete" (max_output_tokens) preserves text.
        self.sequence({
            "object": "response",
            "status": "incomplete",
            "incomplete_details": {"reason": "max_output_tokens"},
            "output": [{"type": "message", "content": [{"type": "output_text", "text": "plain partial"}]}],
            "usage": {"input_tokens": 10, "output_tokens": 15},
        })
        res_plain = self.cli("run", "--name", "trunc_plain", "--commander", "fast", "write long")
        self.assertEqual(res_plain.stdout, "plain partial\n")

        # 4. Negative: max_tokens with tool_use or function_call must reject and NOT execute tool.
        self.sequence((200, {
            "type": "message",
            "stop_reason": "max_tokens",
            "content": [
                {"type": "text", "text": "running tool"},
                use("edit_file", {"path": "never.txt", "new_str": "bad"}, "toolu_trunc"),
            ],
            "usage": {"input_tokens": 10, "output_tokens": 10},
        }))
        self.cli("run", "--name", "trunc_tool_ant", "--commander", "budget", "edit", code=1)
        self.assertFalse((self.root / "never.txt").exists())

        self.sequence(stream({
            "type": "response.incomplete",
            "response": {
                "status": "incomplete",
                "incomplete_details": {"reason": "max_output_tokens"},
                "output": [call("edit_file", {"path": "never2.txt", "new_str": "bad"}, "call_trunc")],
                "usage": {"input_tokens": 10, "output_tokens": 10},
            },
        }))
        self.cli("run", "--name", "trunc_tool_resp", "--commander", "fast", "edit", code=1)
        self.assertFalse((self.root / "never2.txt").exists())

        # 5. Negative: empty text max_tokens still fails.
        self.sequence((200, {
            "type": "message",
            "stop_reason": "max_tokens",
            "content": [{"type": "thinking", "thinking": "only thinking", "signature": "sig"}],
            "usage": {"input_tokens": 10, "output_tokens": 10},
        }))
        self.cli("run", "--name", "trunc_empty", "--commander", "budget", "think", code=1)

    def test_live_midstream_usage_and_worker_unit_state_telemetry(self):
        release_worker = threading.Event()
        worker_started = threading.Event()
        self.addCleanup(release_worker.set)

        class LiveTelemetryHandler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def do_POST(self):
                raw = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                body = json.loads(raw)
                if self.path.endswith("/messages"):
                    # Executor streaming on Anthropic Messages: emit T=0 cache usage + thinking + text delta.
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.send_header("Transfer-Encoding", "chunked")
                    self.end_headers()

                    def send_chunk(data: bytes):
                        self.wfile.write(f"{len(data):x}\r\n".encode() + data + b"\r\n")
                        self.wfile.flush()

                    initial = [
                        b'event: message_start\ndata: {"type":"message_start","message":{"role":"assistant","usage":{"input_tokens":20,"cache_read_input_tokens":80,"cache_creation_input_tokens":0,"output_tokens":1}}}\n\n',
                        b'event: content_block_start\ndata: {"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}}\n\n',
                        b'event: content_block_delta\ndata: {"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"working through details carefully"}}\n\n',
                        b'event: content_block_stop\ndata: {"type":"content_block_stop","index":0}\n\n',
                        b'event: content_block_start\ndata: {"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}}\n\n',
                        b'event: content_block_delta\ndata: {"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"worker telemetry result"}}\n\n',
                    ]
                    closing = [
                        b'event: content_block_stop\ndata: {"type":"content_block_stop","index":1}\n\n',
                        b'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":24}}\n\n',
                        b'event: message_stop\ndata: {"type":"message_stop"}\n\n',
                    ]
                    try:
                        for frame in initial:
                            send_chunk(frame)
                        worker_started.set()
                        release_worker.wait(10.0)
                        for frame in closing:
                            send_chunk(frame)
                        self.wfile.write(b"0\r\n\r\n")
                        self.wfile.flush()
                    except (BrokenPipeError, ConnectionResetError, OSError):
                        pass
                    return

                # Commander on OpenAI Responses: dispatch 1 worker, then finish.
                outs = [i for i in body.get("input", []) if i.get("type") == "function_call_output"]
                reply = (answer(call("spawn_unit", {"name": "u1", "task": "analyze", "files": []}))
                         if not outs else answer(text="all telemetry done"))
                data = json.dumps(reply).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        srv, _ = _start_server(LiveTelemetryHandler)
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        cfg = profiles(f"http://127.0.0.1:{srv.server_port}")
        cfg["roles"]["executor"]["candidates"].append("budget")
        cfg["roles"]["executor"]["default"] = "budget"
        cfg["roles"]["executor"]["default_reasoning"] = "deep"
        self.config(cfg)

        w = self.window("telem", "--commander", "fast")
        w.send("delegate telemetry test")
        self.assertTrue(worker_started.wait(timeout=8.0))

        def got_live_unit():
            snap = self.rpc("telem")
            units = snap.get("active_units") or []
            if not units:
                return None
            u = units[0]
            if u.get("cache_pct") == 80 and u.get("phase") in ("thinking", "responding"):
                return u
            return None

        live_unit = self.wait(got_live_unit, timeout=8.0)
        self.assertEqual(live_unit["cache_pct"], 80)
        self.assertIn(live_unit["phase"], ("thinking", "responding"))
        self.assertGreaterEqual(live_unit.get("output_tokens", 0), 1)
        release_worker.set()
        w.expect("all telemetry done")
        w.exit()

    def test_interactive_halt_stays_alive_while_headless_exits_3(self):
        self.config({"retry": {"base_delay_ms": 1, "max_delay_ms": 5}})

        # 1. Non-interactive CLI preserves v1-fail-stop exit code 3.
        self.sequence(*([(429, {"error": "limit"})] * 5))
        res = self.cli("run", "--name", "hl_halt", "fail five", code=3)
        self.assertIn("HALTED", res.stderr)
        self.assertEqual(self.rows("hl_halt")[0]["status"], "halted")

        # 2. Interactive TUI stays alive after 5th-attempt halt and accepts a new turn.
        self.sequence(*([(429, {"error": "limit"})] * 5), answer(text="recovered in session"))
        w = self.window("tui_halt")
        w.send("trigger halt")
        self.wait(lambda: any(e["type"] == "corps_halted" for e in self.events("tui_halt")), timeout=8.0)
        self.assertIsNone(w.p.poll(), "interactive TUI must stay alive after 5-attempt halt")
        w.send("try again")
        w.expect("recovered in session")
        w.exit()


if __name__ == "__main__":
    unittest.main()
