"""Drive the welcome, local setup, live response and recovery as one PTY session."""
import os
import signal
import threading
import unittest

from support import CLI, KEY, Window, answer, completed


class TuiSession(CLI):
    def start(self, name, configured=False):
        env = dict(self.env, NO_COLOR="1")
        if not configured:
            env.pop("KILNCODE_API_KEY")
        w = Window(env, self.root, name)
        self.addCleanup(w.exit)
        return w

    def test_narrow_welcome_preserves_model_and_full_access_warning(self):
        w = Window(dict(self.env, NO_COLOR="1"), self.root, "slim", dimensions=(20, 36))
        self.addCleanup(w.exit)
        header = w.expect("slim ›")
        self.assertIn("deepseek-v4.1-flash · high", header)
        self.assertIn("无系统沙箱", header)
        for line in header.split("\033[?2004h")[0].splitlines():
            cells = sum(2 if "\u3000" <= c <= "\uffef" else 1 for c in line)
            self.assertLess(cells, 36, line)

    def test_launch_and_connect_without_restart(self):
        w = self.start("launch")
        header = w.expect("launch ›", timeout=3)
        self.assertIn("KilnCode", header)
        self.assertIn("deepseek-v4.1-flash", header)
        self.assertIn("项目 with spaces", header)
        self.assertIn("自动运行命令与写入文件，无系统沙箱", header)
        self.assertNotIn("CTX:", header)
        self.assertNotIn("\033[2m", header)
        w.expect("› /login", timeout=2)
        os.write(w.master, b"\033[B")
        w.expect("› /provider")
        os.write(w.master, b"\033[A\r")
        w.expect("输入 API 密钥")
        w.send(KEY)
        self.assertNotIn(KEY, w.expect("本次会话已设置"))
        w.expect("launch ›")
        self.api.respond = lambda body: completed(text="收到指令")
        w.send("检查构建")
        w.expect("正在思考")
        w.expect("收到指令")
        self.assertNotIn("CTX:", w.expect("launch ›"))
        os.write(w.master, b"\003")
        w.expect("kilncode resume launch")
        self.assertEqual(w.p.wait(timeout=3), 0)
        self.assertEqual(len(self.api.requests), 1)
        self.assertEqual(self.api.requests[0][1]["Authorization"], "Bearer " + KEY)

    def test_missing_key_does_not_consume_a_turn(self):
        w = self.start("offline")
        w.expect("offline ›")
        w.send("请检查入口")
        w.expect("尚未发送", timeout=2)
        w.expect("offline ›")
        os.write(w.master, b"\033[A")
        w.expect("offline › 请检查入口")
        os.write(w.master, b"\003\003")
        self.assertEqual(w.p.wait(timeout=3), 0)
        self.assertFalse(self.api.requests)
        self.assertFalse({"user_input", "turn_error", "model_request"} &
                         {e["type"] for e in self.events("offline")})

    def test_interrupt_returns_to_editor_and_next_turn_works(self):
        waiting, release = threading.Event(), threading.Event()

        def delayed(body):
            waiting.set()
            release.wait(8)
            return answer(text="superseded")

        self.api.respond = delayed
        w = self.start("running", configured=True)
        self.addCleanup(release.set)
        w.expect("running ›")
        w.send("慢请求")
        self.assertTrue(waiting.wait(3))
        w.expect("正在思考", timeout=2)
        w.expect("Ctrl+C 中止")
        w.p.send_signal(signal.SIGINT)
        self.assertNotIn("kilncode: interrupted", w.expect("已中止"))
        self.assertNotIn("superseded", w.expect("running ›"))
        release.set()
        self.sequence(answer(text="完成第二轮"))
        w.send("新请求")
        w.expect("完成第二轮")
        w.expect("running ›")
        w.send("exit")
        self.assertEqual(w.p.wait(timeout=3), 0)
        self.assertEqual(len(self.api.requests), 2)

    def test_pipe_has_no_terminal_chrome(self):
        result = self.cli("普通命令")
        self.assertEqual(result.stdout, "成功\n")
        self.assertNotIn("正在思考", result.stderr)
        self.assertNotIn("\033[", result.stderr)


if __name__ == "__main__":
    unittest.main()
