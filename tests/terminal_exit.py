"""Exercise local exits and turn interruption through the real CLI and PTY."""
import faulthandler
import os
import pty
import select
import signal
import subprocess
import sys
import threading
import time
import unittest
from unittest.mock import patch

from support import BIN, CLI, Handler, Window, answer, call, stream


class TerminalExit(CLI):
    def setUp(self):
        # Keep the active test and traceback visible if a native PTY operation
        # stalls, well before CTest terminates the entire suite.
        faulthandler.dump_traceback_later(30, exit=True)
        self.addCleanup(faulthandler.cancel_dump_traceback_later)
        super().setUp()
        self.env["NO_COLOR"] = "1"

    def test_fullscreen_owns_the_terminal_until_exit_even_without_color(self):
        # NO_COLOR is a palette choice. It must not expose the shell scrollback.
        for name, keys in (("twice", b"\003\003"), ("local", b"exit\r"), ("term", None)):
            with self.subTest(name=name):
                w = Window(self.env, self.root, name, dimensions=(24, 80))
                self.addCleanup(w.exit)
                before = w.expect("KilnCode")
                start = w.expect(name + " ›")
                if keys is None:
                    w.p.terminate()
                else:
                    os.write(w.master, keys)
                self.assertEqual(w.p.wait(timeout=3), 0)
                end = w.expect("\033[?1049l", timeout=2)
                shell = w.expect("kilncode resume " + name, timeout=2) if keys else ""
                self.assertIn("\033[?1049h", before)
                self.assertEqual(before.count("\033[?1049"), 1)
                for mode in (1000, 1006, 2004):
                    self.assertIn(f"\033[?{mode}h", before)
                    self.assertIn(f"\033[?{mode}l", end)
                self.assertNotIn("\033[?1049", start + end + shell)
                self.assertNotIn("\033[3J", before + start + end + shell)
        self.assertFalse(self.api.requests)

    def test_mouse_cannot_answer_approval_or_corrupt_a_typed_decision(self):
        self.sequence(answer(call("shell", {"command": "touch approved"})),
                      answer(text='{"decision":"reject","reason":"review"}'),
                      answer(text="request finished"))
        win = self.window("guard", "--mode", "auto")
        win.send("request")
        win.expect("裁决 [1/2/3]")
        os.write(win.master, b"\033[<64;1;2M\033[<0;1;2M\033[<0;1;2m")
        self.assertEqual(self.rpc("guard")["status"], "awaiting_approval")
        win.send("3 \033[<65;3;4Mreject this")
        result = win.expect("request finished", timeout=3)
        self.assertNotIn("^[[<", result)
        self.assertFalse((self.root / "approved").exists())
        decisions = [e["payload"] for e in self.events("guard") if e["type"] == "approval_resolved"]
        self.assertEqual(decisions[-1]["decision"], "reject")
        self.assertEqual(decisions[-1]["note"], "reject this")

    def test_approval_ignores_bracketed_paste_until_a_typed_decision(self):
        self.sequence(answer(call("shell", {"command": "touch unexpected"})),
                      answer(text='{"decision":"reject","reason":"review"}'),
                      answer(text="request finished"))
        win = self.window("pasteguard", "--mode", "auto")
        win.send("request")
        win.expect("裁决 [1/2/3]")
        os.write(win.master, b"\033[200~" + b" " * 160 + b"1\r\033[201~3 typed\r")
        win.expect("request finished")
        self.assertFalse((self.root / "unexpected").exists())
        decisions = [e["payload"] for e in self.events("pasteguard") if e["type"] == "approval_resolved"]
        self.assertEqual(decisions[-1]["decision"], "reject")
        self.assertEqual(decisions[-1]["note"], "typed")

    def test_dumb_terminal_approval_stays_inline(self):
        self.sequence(answer(call("shell", {"command": "printf hello"})),
                      answer(text='{"decision":"reject","reason":"review"}'),
                      answer(text="request finished"))
        win = Window(dict(self.env, TERM="dumb"), self.root, "plain", "--mode", "auto")
        self.addCleanup(win.exit)
        output = win.expect("plain ›")
        win.send("request")
        output += win.expect("裁决 [1/2/3]")
        win.send("3")
        output += win.expect("request finished")
        output += win.expect("plain ›")
        win.send("exit")
        output += win.expect("kilncode resume plain")
        self.assertEqual(win.p.wait(timeout=3), 0)
        self.assertNotIn("\033[?1049", output)
        self.assertNotIn("\033[?100", output)

    def test_dumb_terminal_clear_does_not_erase_shell_output(self):
        win = Window(dict(self.env, TERM="dumb"), self.root, "plain")
        self.addCleanup(win.exit)
        output = win.expect("plain ›")
        os.write(win.master, b"\014")
        win.send("/clear")
        output += win.expect("已开始新对话")
        output += win.expect("plain ›")
        win.send("exit")
        output += win.expect("kilncode resume plain")
        self.assertEqual(win.p.wait(timeout=3), 0)
        self.assertNotIn("\033[?1049", output)
        self.assertNotIn("\033[?100", output)
        self.assertNotIn("\033[2J", output)

    def test_pipes_do_not_switch_screens(self):
        for term in ("xterm-256color", "dumb"):
            with self.subTest(term=term):
                result = self.cli("--name", term, env={"TERM": term}, input="hello\n")
                self.assertIn("成功", result.stdout)
                self.assertNotIn("\033[?1049", result.stdout + result.stderr)
                self.assertNotIn("\033[?100", result.stdout + result.stderr)

    def test_empty_ctrl_c_and_ctrl_d_without_foreground_group(self):
        for name, key in (("interrupt", b"\003"), ("eof", b"\004")):
            with self.subTest(name=name):
                w = self.window(name)
                if key == b"\003":
                    os.write(w.master, key)
                    w.expect("再按 Ctrl+C 退出", timeout=2)
                    self.assertIsNone(w.p.poll())
                os.write(w.master, key)
                self.assertEqual(w.p.wait(timeout=2), 0)
        self.assertEqual(self.api.requests, [])

    def test_exit_hint_expires_and_editing_disarms_it(self):
        w = self.window("arming")
        os.write(w.master, b"\003")
        w.expect("再按 Ctrl+C 退出", timeout=2)
        w.expect("Ctrl+C ×2 退出", timeout=3)
        os.write(w.master, b"\003")
        w.expect("再按 Ctrl+C 退出")
        os.write(w.master, b"x\177\003")
        w.expect("再按 Ctrl+C 退出")
        os.write(w.master, b"\003")
        self.assertEqual(w.p.wait(timeout=2), 0)
        self.assertFalse(self.api.requests)

    def test_external_sigint_is_not_a_second_keyboard_press(self):
        w = self.window("signal")
        os.killpg(w.p.pid, signal.SIGINT)
        self.assertEqual(w.p.wait(timeout=2), 0)
        self.assertFalse(self.api.requests)

    def test_exit_commands_never_start_a_turn_or_require_a_key(self):
        self.env.pop("KILNCODE_API_KEY")
        for n, command in enumerate(("exit", "exit()", "quit", "quit()", "/exit", "/quit")):
            with self.subTest(command=command):
                name = f"local{n}"
                w = self.window(name)
                w.send("  " + command + "  ")
                self.assertEqual(w.p.wait(timeout=2), 0)
                events = {e["type"] for e in self.events(name)}
                self.assertFalse(events.intersection({"user_input", "model_request", "turn_error"}))
        self.assertEqual(self.api.requests, [])

    def test_only_exact_interactive_lines_exit(self):
        w = self.window("words")
        w.send("exit code 42")
        w.expect("成功")
        self.cli("run", "--name", "literal", "exit")
        for name, task in (("words", "exit code 42"), ("literal", "exit")):
            self.assertEqual([e["payload"]["text"] for e in self.events(name)
                              if e["type"] == "user_input"], [task])

    def test_ctrl_c_cancels_the_active_input_before_exiting(self):
        for name, keys in (("draft", b"draft"), ("slash", b"/mo"),
                           ("paste", b"\033[200~unfinished")):
            with self.subTest(name=name):
                w = self.window(name)
                os.write(w.master, keys + b"\003")
                w.expect("^C")
                w.expect(name + " ›")
                w.expect("再按 Ctrl+C 退出", timeout=2)
                os.write(w.master, b"\003")
                self.assertEqual(w.p.wait(timeout=2), 0)
        self.assertEqual(self.api.requests, [])

    def test_help_dismissal_preserves_draft_and_cursor(self):
        for name, key in (("helpc", "\003"), ("helpd", "\004")):
            with self.subTest(name=name):
                w = self.window(name)
                os.write(w.master, "草稿\033[D\007".encode())
                w.expect("/provider")
                w.send(key + "继续")
                w.expect("成功")
                self.assertEqual([e["payload"]["text"] for e in self.events(name)
                                  if e["type"] == "user_input"], ["草继续稿"])

    def active_request(self):
        w = self.window("busy")
        waiting, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            waiting.set()
            release.wait(10)
            return answer(text="superseded")

        self.api.respond = respond
        w.send("first")
        self.assertTrue(waiting.wait(5))
        return w, release

    def test_task_menu_back_preserves_request_and_escape_interrupts(self):
        w, _ = self.active_request()
        os.write(w.master, b"\003")
        w.expect("任务仍在运行", timeout=2)
        w.expect("› 1. 取消任务")
        w.expect("2. 后台运行")
        w.expect("3. 退出")
        os.write(w.master, b"\033[B")
        w.expect("› 2. 后台运行")
        # A pasted newline cannot confirm a choice.
        os.write(w.master, b"\033[200~\r\033[201~")
        os.write(w.master, b"\033")
        w.expect("Ctrl+C 任务菜单")
        self.assertEqual(self.rpc("busy")["status"], "thinking")
        os.write(w.master, b"\033")
        w.expect("已中止", timeout=4)
        w.expect("busy ›")
        self.assertEqual(len(self.api.requests), 1)

    def test_second_ctrl_c_cancels_even_when_exit_is_highlighted(self):
        w, _ = self.active_request()
        os.write(w.master, b"\003\033[A")
        w.expect("› 3. 退出", timeout=2)
        os.write(w.master, b"\003")
        w.expect("已中止", timeout=4)
        w.expect("busy ›")
        self.assertIsNone(w.p.poll())
        self.assertEqual(len(self.api.requests), 1)

    def test_external_sigint_does_not_confirm_the_highlighted_action(self):
        w, _ = self.active_request()
        os.write(w.master, b"\003\033[B")
        w.expect("› 2. 后台运行", timeout=2)
        os.killpg(w.p.pid, signal.SIGINT)
        w.expect("已中止", timeout=4)
        w.expect("busy ›")
        self.assertIsNone(w.p.poll())
        self.assertEqual(len(self.api.requests), 1)

    def test_sigint_precedes_commit_even_when_the_waiter_is_descheduled(self):
        for status in (200, 503):
            with self.subTest(status=status):
                name = f"race{status}"
                w = self.window(name)
                release = threading.Event()
                self.addCleanup(release.set)
                self.api.respond = lambda body: (release.wait(5), (status, answer(text="late")))[1]
                before = len(self.api.requests)
                w.send("interrupt")
                self.wait(lambda: len(self.api.requests) > before)
                # Force the HTTP reply to race ahead of delivery to the worker.
                # Target only the public PID, as an embedding terminal would.
                os.kill(w.p.pid, signal.SIGSTOP)
                try:
                    os.kill(w.p.pid, signal.SIGINT)
                    release.set()
                    time.sleep(.2)
                finally:
                    os.kill(w.p.pid, signal.SIGCONT)
                w.expect("已中止", timeout=2)
                w.expect(name + " ›")
                w.exit()
                self.assertEqual(len(self.api.requests), before + 1)
                types = {e["type"] for e in self.events(name)}
                self.assertNotIn("upstream_retry", types)
                self.assertNotIn("assistant_output", types)

    def test_menu_cannot_detach_with_unsent_queued_messages(self):
        w, _ = self.active_request()
        os.write(w.master, "待确认\t".encode())
        w.expect("已排队 1 条", timeout=3)
        os.write(w.master, b"\003")
        w.expect("任务仍在运行")
        self.assertNotIn("后台运行", w.expect("2. 退出"))
        os.write(w.master, b"\r")
        w.expect("已中止")
        w.expect("busy ›")
        self.assertEqual(len(self.api.requests), 1)

    def test_enter_after_the_last_response_packet_belongs_to_the_next_prompt(self):
        w = self.window("reply")
        release = threading.Event()
        self.addCleanup(release.set)
        self.api.respond = lambda body: (release.wait(5), answer(text="reply-visible\nend"))[1]
        w.send("first")
        self.wait(lambda: self.api.requests)
        # Keep the final signal handshake pending while the completed HTTP
        # packet is visible. A last busy-editor poll would swallow Enter.
        os.kill(w.p.pid, signal.SIGSTOP)
        try:
            release.set()
            w.expect("reply-visible", timeout=3)
            w.send("exit")
        finally:
            os.kill(w.p.pid, signal.SIGCONT)
        self.assertEqual(w.p.wait(timeout=3), 0)
        self.assertEqual(len(self.api.requests), 1)
        self.assertEqual([e["payload"]["text"] for e in self.events("reply")
                          if e["type"] == "assistant_output"], ["reply-visible\nend"])

    def test_task_menu_exit_cancels_before_closing(self):
        w, _ = self.active_request()
        os.write(w.master, b"\003\033[A")
        w.expect("› 3. 退出", timeout=2)
        os.write(w.master, b"\r")
        self.assertEqual(w.p.wait(timeout=4), 0)
        self.assertTrue(any(e["type"] == "turn_error" and e["payload"]["cancelled"]
                            for e in self.events("busy")))
        self.assertEqual(len(self.api.requests), 1)

    def test_background_keeps_auto_approval_and_accepts_shutdown(self):
        release = threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            if len(self.api.requests) == 1:
                release.wait(10)
                return answer(call("shell", {"command": "touch should-not-run"}))
            return answer(text='{"decision":"reject","reason":"manual review"}')

        self.api.respond = respond
        w = self.window("gated", "--mode", "auto")
        w.send("request a change")
        self.wait(lambda: self.api.requests)
        os.write(w.master, b"\003\033[B\r")
        handoff = w.expect("kilncode resume gated", timeout=3)
        self.assertEqual(w.p.wait(timeout=3), 0)
        release.set()
        try:
            state = self.wait(lambda: self.rpc("gated").get("pending_approvals"))
            self.assertEqual(state[0]["tool_name"], "shell")
            self.assertEqual(self.rows("gated")[0]["permission_mode"], "auto")
            self.assertFalse((self.root / "should-not-run").exists())
        finally:
            self.rpc("gated", "control", action="shutdown")
            self.wait(lambda: not self.rows("gated")[0]["online"])
        self.assertFalse((self.root / "should-not-run").exists())
        self.assertEqual(len(self.api.requests), 2)
        self.assertIn("\033[?1049l", handoff.partition("后台运行中")[0])
        self.assertIn("\033[?1000l", handoff.partition("后台运行中")[0])

    def test_request_can_complete_with_its_menu_open(self):
        w, release = self.active_request()
        os.write(w.master, b"\003")
        w.expect("任务仍在运行", timeout=2)
        release.set()
        w.expect("superseded", timeout=4)
        w.expect("busy ›")
        w.send("exit")
        self.assertEqual(w.p.wait(timeout=2), 0)
        self.assertEqual(len(self.api.requests), 1)

    def check_detached_cancel(self, key):
        w, release = self.active_request()
        os.write(w.master, "下一项工作".encode())
        w.expect("下一项工作", timeout=3)
        if key == signal.SIGINT:
            # An external interrupt can bypass the editor's key handling.
            os.write(w.master, b"\033[200~unfinished")
            w.expect("unfinished", timeout=3)
            os.killpg(w.p.pid, key)
        else:
            os.write(w.master, key)
        w.expect("已中止", timeout=4)
        w.expect("busy ›")
        w.expect("下一项工作")
        self.assertEqual(len(self.api.requests), 1)
        release.set()
        self.sequence(answer(text="new turn done"))
        w.send("")
        w.expect("new turn done")
        self.assertEqual(len(self.api.requests), 2)
        self.assertEqual([e["payload"]["text"] for e in self.events("busy")
                          if e["type"] == "user_input"], ["first", "下一项工作"])

    def test_detached_ctrl_c_cancels_request_and_preserves_draft(self):
        self.check_detached_cancel(b"\003")

    def test_detached_escape_cancels_request_and_preserves_draft(self):
        self.check_detached_cancel(b"\033")

    def test_sigint_aborts_unfinished_paste_without_losing_the_prior_draft(self):
        self.check_detached_cancel(signal.SIGINT)

    def test_escape_during_partial_stream_keeps_the_next_draft(self):
        release = threading.Event()

        class PausedStream(Handler):
            def do_POST(self):
                self.rfile.read(int(self.headers["Content-Length"]))
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                # Leave the first line unfinished, with enough text to flush the
                # stream's redaction buffer before the user presses Escape.
                self.wfile.write(stream({"type": "response.output_text.delta",
                                         "delta": "可见首段" + "." * 200 + "末尾更新"}))
                self.wfile.flush()
                release.wait(10)

        self.api.RequestHandlerClass = PausedStream
        w = self.window("partial")
        self.addCleanup(release.set)
        w.send("work")
        w.expect("可见首段")
        w.expect("末尾更新", timeout=2)
        os.write(w.master, "再检查".encode())
        w.expect("再检查")
        os.write(w.master, b"\033")
        w.expect("已中止", timeout=4)
        w.expect("partial › 再检查")
        self.assertEqual([e["payload"]["text"] for e in self.events("partial")
                          if e["type"] == "user_input"], ["work"])
        os.write(w.master, b"\003\003")
        self.assertEqual(w.p.wait(timeout=2), 0)

    def test_two_buffered_interrupts_leave_without_a_busy_frame(self):
        # A small PTY can block again if clearing a draft first prints a
        # transcript entry and repaints the entire workspace before exit.
        w = self.window("shortexit")
        os.write(w.master, b"draft")
        w.expect("shortexit › draft")
        w.expect("\033[?25h")
        os.write(w.master, b"\003\003")
        frames = w.expect("\033[?1049l")
        self.assertNotIn("正在处理", frames)
        self.assertNotIn("输入任务", frames)
        self.assertEqual(w.p.wait(timeout=2), 0)
        self.assertFalse(self.api.requests)

    def test_resize_during_a_blocked_write_does_not_disable_future_redraws(self):
        master, slave = pty.openpty()
        self.addCleanup(os.close, slave)
        self.addCleanup(os.close, master)
        p = subprocess.Popen([BIN, "--name", "slow"], stdin=slave, stdout=slave, stderr=slave,
                             cwd=self.root, env=self.env, start_new_session=True)
        self.addCleanup(p.wait, timeout=2)
        self.addCleanup(p.kill)

        def expect(text):
            data = bytearray()
            deadline = time.monotonic() + 4
            while text.encode() not in data and time.monotonic() < deadline:
                if select.select([master], [], [], .1)[0]:
                    data.extend(os.read(master, 65536))
            self.assertIn(text.encode(), data[-1024:])

        expect("slow ›")
        os.write(master, b"test")
        expect("slow › test")
        # Use a separate file description to fill the PTY without changing
        # the CLI's normal blocking stderr. Resize before draining again.
        writer = os.open(os.ttyname(slave), os.O_WRONLY | os.O_NOCTTY | os.O_NONBLOCK)
        self.addCleanup(os.close, writer)
        for _ in range(256):
            try:
                if not os.write(writer, b"." * 4096):
                    break
            except BlockingIOError:
                break
        for _ in range(4):
            p.send_signal(signal.SIGWINCH)
            time.sleep(.06)
        os.write(master, b"y")
        expect("slow › testy")
        os.write(master, b"\003\003")
        self.assertEqual(p.wait(timeout=2), 0)

    def test_suspending_the_cli_pid_or_group_restores_tty_before_the_shell_runs(self):
        # A separate shell group keeps the CLI's job non-orphaned. Inspect
        # termios at WIFSTOPPED, before returning the foreground to the job.
        shell = self.base / "test-shell"
        shell.write_text("""#!/usr/bin/env python3
import fcntl, os, signal, sys, termios
fcntl.ioctl(0, termios.TIOCSCTTY, 0)
old = signal.signal(signal.SIGTTOU, signal.SIG_IGN)
os.tcsetpgrp(0, os.getpgrp())
saved = termios.tcgetattr(0)
pid = os.fork()
if not pid:
    os.setpgid(0, 0)
    os.tcsetpgrp(0, os.getpgrp())
    signal.signal(signal.SIGTTOU, old)
    os.execv(os.environ["TEST_CLI"], [os.environ["TEST_CLI"], *sys.argv[1:]])
_, status = os.waitpid(pid, os.WUNTRACED)
if not os.WIFSTOPPED(status):
    sys.exit("job did not stop")
os.tcsetpgrp(0, os.getpgrp())
if sys.platform == "darwin":
    fcntl.ioctl(0, termios.FIONREAD, bytes(4))
print("shell restored", termios.tcgetattr(0) == saved, flush=True)
os.tcsetpgrp(0, pid)
resume = os.kill if sys.argv[-1] == "jobpid" else os.killpg
resume(pid, signal.SIGCONT)
_, status = os.waitpid(pid, 0)
sys.exit(os.waitstatus_to_exitcode(status))
""")
        shell.chmod(0o700)
        self.env["TEST_CLI"] = BIN
        for name in ("jobpid", "jobgroup"):
            with self.subTest(name=name):
                with patch("support.BIN", str(shell)):
                    w = self.window(name)
                pid = self.rpc(name)["pid"]
                self.assertGreater(pid, 1)
                self.assertNotEqual(pid, w.p.pid)
                try:
                    os.write(w.master, b"draft")
                    w.expect(name + " › draft")
                    if name == "jobpid":
                        os.kill(pid, signal.SIGTSTP)
                    else:
                        os.write(w.master, b"\032")
                    before = w.expect("shell restored True", timeout=3)
                    after = w.expect(name + " › draft", timeout=3)
                    os.write(w.master, b"\003\003")
                    self.assertEqual(w.p.wait(timeout=3), 0)
                    self.assertIn("\033[?1049l", before)
                    self.assertIn("\033[?1049h", after)
                    for mode in (1000, 1006):
                        self.assertIn(f"\033[?{mode}l", before)
                        self.assertIn(f"\033[?{mode}h", after)
                finally:
                    if w.p.poll() is None:
                        try:
                            os.killpg(pid, signal.SIGKILL)
                        except ProcessLookupError:
                            pass

    def test_foreground_ctrl_c_interrupts_turn_then_exits_and_restores_tty(self):
        # Window uses a detached PTY. Also exercise a real foreground group with
        # the same terminal and job control as a CLI launched from a shell.
        master, slave = pty.openpty()
        p = None
        # Cleanup runs in reverse. Close the PTY before reaping a failed child
        # so a blocked terminal write cannot keep the suite alive.
        self.addCleanup(lambda: p and p.wait(timeout=2))
        self.addCleanup(os.close, slave)
        self.addCleanup(os.close, master)
        os.set_blocking(master, False)
        # Like a shell, the session leader must outlive the CLI. Darwin revokes
        # access to the slave when the controlling session leader exits, so
        # compare the complete attributes inside that still-live session.
        launch = ("import fcntl, os, signal, subprocess, sys, termios\n"
                  "fcntl.ioctl(0, termios.TIOCSCTTY, 0)\n"
                  "if os.tcgetpgrp(0) != os.getpgrp():\n"
                  "    old = signal.signal(signal.SIGTTOU, signal.SIG_IGN)\n"
                  "    os.tcsetpgrp(0, os.getpgrp())\n"
                  "    signal.signal(signal.SIGTTOU, old)\n"
                  "if os.tcgetpgrp(0) != os.getpgrp(): sys.exit('no foreground group')\n"
                  # Darwin sets PENDIN when ICANON returns. A read readiness
                  # query lets the line discipline finish that transition
                  # without consuming input. Compare every flag and control key.
                  "def settings():\n"
                  "    if sys.platform == 'darwin': fcntl.ioctl(0, termios.FIONREAD, bytes(4))\n"
                  "    return termios.tcgetattr(0)\n"
                  "saved = settings()\n"
                  "result = subprocess.run(sys.argv[1:], timeout=22)\n"
                  "restored = settings()\n"
                  "if restored != saved: sys.exit(f'tty changed: {saved!r} to {restored!r}')\n"
                  "sys.exit(result.returncode)")
        p = subprocess.Popen([sys.executable, "-c", launch, BIN, "--name", "foreground"],
                             stdin=slave, stdout=slave, stderr=slave, cwd=self.root,
                             env=self.env, start_new_session=True)
        def stop_group():
            if p.poll() is None:
                try:
                    os.killpg(p.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass

        self.addCleanup(stop_group)
        waiting, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            waiting.set()
            release.wait(10)
            return answer(text="finished")

        # Darwin can fill a PTY with a single panel. Keep draining while waiting
        # for the HTTP request and for process exit, not just at the prompts.
        output = bytearray()

        def drain_until(phase, ready, timeout):
            deadline = time.monotonic() + timeout
            while not ready():
                if time.monotonic() >= deadline:
                    tail = output[-512:].decode(errors="replace")
                    self.fail(f"foreground: timeout waiting for {phase}, exit={p.poll()}, output={tail!r}")
                if select.select([master], [], [], 0.03)[0]:
                    try:
                        output.extend(os.read(master, 65536))
                    except BlockingIOError:
                        continue

        self.api.respond = respond
        prompt = "foreground ›".encode()
        drain_until("initial prompt", lambda: prompt in output, 6)
        os.write(master, b"work\r")
        drain_until("model request", waiting.is_set, 5)
        os.write(master, b"\003")
        drain_until("task menu", lambda: "› 1. 取消任务".encode() in output, 3)
        os.write(master, b"\r")
        drain_until("prompt after cancellation", lambda: prompt in output.partition("已中止".encode())[2], 6)
        release.set()
        os.write(master, b"\003\003")
        drain_until("exit", lambda: p.poll() is not None, 2)
        self.assertEqual(p.returncode, 0, output[-512:].decode(errors="replace"))
        self.assertTrue(any(e["type"] == "turn_error" and e["payload"]["cancelled"]
                            for e in self.events("foreground")))


if __name__ == "__main__":
    unittest.main(verbosity=2)
