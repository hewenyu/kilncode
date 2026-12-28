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

from support import BIN, CLI, Handler, answer, stream


class TerminalExit(CLI):
    def setUp(self):
        # Keep the active test and traceback visible if a native PTY operation
        # stalls, well before CTest terminates the entire suite.
        faulthandler.dump_traceback_later(30, exit=True)
        self.addCleanup(faulthandler.cancel_dump_traceback_later)
        super().setUp()
        self.env["NO_COLOR"] = "1"

    def test_empty_ctrl_c_and_ctrl_d_without_foreground_group(self):
        for name, key in (("interrupt", b"\003"), ("eof", b"\004")):
            with self.subTest(name=name):
                w = self.window(name)
                os.write(w.master, key)
                self.assertEqual(w.p.wait(timeout=2), 0)
        self.assertEqual(self.api.requests, [])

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
        self.cli("--name", "literal", "exit")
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

    def check_detached_cancel(self, key):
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
        drain_until("prompt after cancellation", lambda: prompt in output.partition("已中止".encode())[2], 6)
        release.set()
        os.write(master, b"\003")
        drain_until("exit", lambda: p.poll() is not None, 2)
        self.assertEqual(p.returncode, 0, output[-512:].decode(errors="replace"))
        self.assertTrue(any(e["type"] == "turn_error" and e["payload"]["cancelled"]
                            for e in self.events("foreground")))


if __name__ == "__main__":
    unittest.main(verbosity=2)
