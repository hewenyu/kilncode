"""Verify the flow-state cockpit: borderless transcript, live telemetry pulse,
multi-agent fleet dock, ergonomic keybindings, docked approvals, and steering."""
import json
import os
import threading
import time
import unittest

from support import CLI, Handler, Window, answer, call, profiles, wire_conv, wire_user_prompts


def anthropic_sse(event, payload):
    return f"event: {event}\ndata: {json.dumps(payload)}\n\n".encode()


class Cockpit(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.env["NO_COLOR"] = "1"

    def open_win(self, name, *extra, dims=(28, 110)):
        w = Window(self.env, self.root, name, *extra, dimensions=dims)
        self.addCleanup(w.exit)
        w.expect(name + " ›", timeout=4)
        return w

    def send_cr(self, w, text):
        os.write(w.master, (text + "\r").encode())

    def test_borderless_transcript_has_no_vertical_walls(self):
        self.sequence(answer(text="line alpha\nline beta"))
        w = self.open_win("clean")
        self.send_cr(w, "say hi")
        out = w.expect("line beta", timeout=4)
        self.assertIn("─", out)
        for ch in ("╭", "╰", "╯"):
            self.assertNotIn(ch, out)
        for row in out.splitlines():
            clean_row = row.strip()
            self.assertFalse(clean_row.startswith("│"), row)
            self.assertFalse(clean_row.endswith("│"), row)

    def test_always_on_live_pulse_shows_retry_countdown_cache_tokens_and_thinking(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["pair"]["protocol"] = "anthropic_messages"
        self.config(cfg)
        attempt_lock = threading.Lock()
        attempts = [0]
        release = threading.Event()
        self.addCleanup(release.set)

        class TelemetryHandler(Handler):
            def do_POST(self):
                self.rfile.read(int(self.headers["Content-Length"]))
                with attempt_lock:
                    attempts[0] += 1
                    n = attempts[0]
                if n == 1:
                    self.send_response(429)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Retry-After", "2")
                    self.end_headers()
                    self.wfile.write(b'{"error":{"type":"rate_limit_error","message":"slow down"}}')
                    return
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                self.wfile.write(anthropic_sse("message_start", {
                    "type": "message_start",
                    "message": {
                        "id": "msg_1", "type": "message", "role": "assistant", "content": [],
                        "usage": {"input_tokens": 200, "cache_read_input_tokens": 800,
                                  "cache_creation_input_tokens": 0, "output_tokens": 1}
                    }
                }))
                self.wfile.write(anthropic_sse("content_block_start", {
                    "type": "content_block_start", "index": 0,
                    "content_block": {"type": "thinking", "thinking": ""}
                }))
                self.wfile.write(anthropic_sse("content_block_delta", {
                    "type": "content_block_delta", "index": 0,
                    "delta": {"type": "thinking_delta", "thinking": "internal thought " * 20}
                }))
                self.wfile.flush()
                time.sleep(0.25)
                self.wfile.write(anthropic_sse("content_block_stop", {"type": "content_block_stop", "index": 0}))
                self.wfile.write(anthropic_sse("content_block_start", {
                    "type": "content_block_start", "index": 1,
                    "content_block": {"type": "text", "text": ""}
                }))
                for chunk in ("hello ", "streamed ", "world " * 25):
                    self.wfile.write(anthropic_sse("content_block_delta", {
                        "type": "content_block_delta", "index": 1,
                        "delta": {"type": "text_delta", "text": chunk}
                    }))
                    self.wfile.flush()
                    time.sleep(0.08)
                release.wait(4)
                self.wfile.write(anthropic_sse("content_block_stop", {"type": "content_block_stop", "index": 1}))
                self.wfile.write(anthropic_sse("message_delta", {
                    "type": "message_delta",
                    "delta": {"stop_reason": "end_turn"},
                    "usage": {"output_tokens": 120}
                }))
                self.wfile.write(anthropic_sse("message_stop", {"type": "message_stop"}))
                self.wfile.flush()

        self.api.RequestHandlerClass = TelemetryHandler
        w = self.open_win("pulse")
        self.send_cr(w, "stream telemetry")
        retry_frame = w.expect("限流重试", timeout=5)
        self.assertIn("缓存", retry_frame)
        live_frame = w.expect("缓存 80%", timeout=6)
        self.assertIn("上下文", live_frame)
        self.assertIn("↓ ", live_frame)
        release.set()
        done_frame = w.expect("pulse ›", timeout=5)
        self.assertIn("思考", live_frame + done_frame)
        self.assertIn("ctrl+o", live_frame + done_frame)

    def test_tool_three_line_preview_and_ctrl_o_expand(self):
        cmd = "printf 'out-1\\nout-2\\nout-3\\nout-4\\nout-5\\nout-6\\n'"
        self.sequence(answer(call("shell", {"command": cmd})), answer(text="done preview"))
        w = self.open_win("prev")
        self.send_cr(w, "run cmd")
        out = w.expect("done preview", timeout=4)
        self.assertIn("└ out-1", out)
        self.assertIn("out-3", out)
        self.assertIn("+3 行 (ctrl+o 展开)", out)
        os.write(w.master, b"\017")  # Ctrl+O
        w.expect("执行详情", timeout=3)
        w.expect("out-6", timeout=2)
        os.write(w.master, b"\017")  # Ctrl+O closes
        w.expect("prev ›", timeout=2)

    def test_fleet_dock_shows_main_worker_missions_tokens_overflow_and_down_manage(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["swarm"] = {"max_concurrent_units": 6}
        self.config(cfg)
        tasks = [
            dict(name="alpha", task="audit auth flow", files=["a.txt"]),
            dict(name="beta", task="check cache layer", files=["b.txt"]),
            dict(name="gamma", task="verify parser rules", files=["c.txt"]),
            dict(name="delta", task="scan error paths", files=["d.txt"]),
            dict(name="epsilon", task="review dock layout", files=["e.txt"]),
        ]
        for t in tasks:
            (self.root / t["files"][0]).write_text("ok")
        release = threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            prompt = wire_user_prompts(body)[0]
            if prompt == "fleet":
                if len(wire_conv(body)) == 1:
                    return answer(call("spawn_unit", {"units": tasks}))
                return answer(text="fleet complete")
            if prompt == "audit auth flow":
                release.wait(6)
            return answer(text="worker done " + prompt)

        self.api.respond = respond
        w = self.open_win("dock", dims=(22, 110))
        self.send_cr(w, "/swarm fleet")
        try:
            w.expect("● main", timeout=6)
            frame = w.expect("audit auth flow", timeout=6)
            self.assertNotIn("负责 a.txt", frame)
        finally:
            release.set()
        done = w.expect("fleet complete", timeout=8)
        idle = w.expect("dock ›", timeout=4)
        # Persistent dock remains visible post-wave; ↓ focuses worker, Enter opens details.
        self.assertIn("more", done + idle)
        self.assertIn("● main", done + idle)
        os.write(w.master, b"\033[B")  # Down enters Fleet Dock
        w.expect("› ", timeout=2)
        os.write(w.master, b"\r")  # Enter opens focused worker details
        w.expect("执行详情", timeout=2)
        os.write(w.master, b"\033")

    def test_alt_b_alt_f_word_nav_does_not_abort_running_turn(self):
        waiting, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            if len(self.api.requests) == 1:
                waiting.set()
                release.wait(8)
            return answer(text="finished-" + str(len(self.api.requests)))

        self.api.respond = respond
        w = self.open_win("meta")
        self.send_cr(w, "slow")
        self.assertTrue(waiting.wait(4))
        os.write(w.master, b"hello world\033bmy \033f!")
        w.expect("hello my world!", timeout=3)
        self.assertEqual(self.rpc("meta")["status"], "thinking")
        release.set()
        w.expect("finished-1", timeout=4)
        w.expect("meta › hello my world!", timeout=3)
        os.write(w.master, b"\r")
        w.expect("finished-2", timeout=4)
        tasks = [e["payload"]["text"] for e in self.events("meta") if e["type"] == "user_input"]
        self.assertEqual(tasks, ["slow", "hello my world!"])

    def test_ctrl_j_inserts_newline_and_ctrl_c_draft_recovers_with_ctrl_y(self):
        w = self.open_win("keys")
        os.write(w.master, b"recoverable draft")
        w.expect("recoverable draft", timeout=2)
        os.write(w.master, b"\003")  # Ctrl+C clears into cut_
        w.expect("keys ›", timeout=2)
        os.write(w.master, b"\031")  # Ctrl+Y restores
        w.expect("recoverable draft", timeout=2)
        os.write(w.master, b"\025line one\nline two\r")  # Ctrl+U, Ctrl+J newline, Enter
        w.expect("成功", timeout=4)
        tasks = [e["payload"]["text"] for e in self.events("keys") if e["type"] == "user_input"]
        self.assertEqual(tasks, ["line one\nline two"])

    def test_at_mention_arrows_move_cursor_and_shift_tab_cycles_category(self):
        (self.root / "alpha.txt").write_text("hi")
        w = self.open_win("ment")
        os.write(w.master, b"@alp")
        w.expect("alpha.txt", timeout=2)
        # Left arrow moves cursor inside @alp without cycling category tab!
        os.write(w.master, b"\033[DX")
        w.expect("@alXp", timeout=2)
        os.write(w.master, b"\177\033[C\033[Z")  # Backspace, Right, Shift+Tab cycles category
        w.expect("[文件]", timeout=2)
        os.write(w.master, b"\t")
        w.expect("ment › alpha.txt ", timeout=2)
        os.write(w.master, b"\025")

    def test_context_preserving_approval_keeps_recent_transcript_visible(self):
        self.sequence(
            answer(text="CONTEXT-MARKER-42"),
            answer(call("shell", {"command": "echo hi"})),
            answer(text='{"decision":"reject","reason":"need review"}'),
            answer(text="after decision"),
        )
        w = self.open_win("appr", "--mode", "auto")
        self.send_cr(w, "first")
        w.expect("CONTEXT-MARKER-42", timeout=4)
        w.expect("appr ›", timeout=2)
        self.send_cr(w, "run shell")
        pane = w.expect("裁决 [1/2/3]", timeout=4)
        self.assertIn("CONTEXT-MARKER-42", pane)
        self.assertIn("需要裁决", pane)
        self.send_cr(w, "3 no")
        w.expect("after decision", timeout=4)

    def test_delivery_recognizes_compound_and_env_checks_and_rejects_or_masking(self):
        self.sequence(
            answer(
                call("edit_file", {"path": "checked.txt", "new_str": "ok"}, "e1"),
                call("shell", {"command": "cd . && CTEST_OUTPUT_ON_FAILURE=1 test -f checked.txt"}, "c1"),
            ),
            answer(text="all verified"),
            answer(
                call("edit_file", {"path": "checked.txt", "old_str": "ok", "new_str": "v2"}, "e2"),
                call("shell", {"command": "test -f nonexistent || true"}, "c2"),
            ),
            answer(text="masked check"),
        )
        w = self.open_win("dlv")
        self.send_cr(w, "edit and test")
        w.expect("all verified", timeout=4)
        first = w.expect("dlv ›", timeout=3).rsplit("本轮交付", 1)[1]
        self.assertIn("test 成功", first)
        self.assertNotIn("未验证", first)

        self.send_cr(w, "edit and mask")
        w.expect("masked check", timeout=4)
        second = w.expect("dlv ›", timeout=3).rsplit("本轮交付", 1)[1]
        self.assertIn("未验证", second)

    def test_between_step_steering_injects_queued_message_mid_turn(self):
        waiting, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            if len(self.api.requests) == 1:
                waiting.set()
                release.wait(8)
                return answer(call("shell", {"command": "echo step1-done"}))
            return answer(text="steered final reply")

        self.api.respond = respond
        w = self.open_win("steer")
        self.send_cr(w, "start work")
        self.assertTrue(waiting.wait(4))
        os.write(w.master, b"also check edge cases\t")
        w.expect("已排队 1 条", timeout=3)
        w.expect("当前步骤后注入", timeout=3)
        release.set()
        out = w.expect("steered final reply", timeout=6)
        self.assertIn("已注入补充指令", out)
        self.assertEqual(len(self.api.requests), 2)
        self.assertIn("also check edge cases", str(self.api.requests[1][2]["input"]))


if __name__ == "__main__":
    unittest.main()
