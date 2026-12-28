"""Drive the welcome, local setup, live response and recovery as one PTY session."""
import os
import signal
import termios
import threading
import unittest

from support import CLI, KEY, Window, answer, call, completed


class TuiSession(CLI):
    def start(self, name, configured=False):
        env = dict(self.env, NO_COLOR="1")
        if not configured:
            env.pop("KILNCODE_API_KEY")
        w = Window(env, self.root, name)
        self.addCleanup(w.exit)
        return w

    @staticmethod
    def replace_key(w, key, missing=False):
        w.expect("选择 API 提供商")
        if missing:
            w.expect("› 更新 API 密钥", timeout=2)
        w.send("" if missing else "更新 API 密钥")
        w.expect("输入 API 密钥")
        w.send(key)
        output = w.expect("密钥保存方式")
        w.send("仅本次会话")
        return output + w.expect("本次会话已设置")

    def test_editor_keeps_job_control_without_delayed_suspend_stealing_ctrl_y(self):
        w = self.window("jobkeys")
        settings = termios.tcgetattr(w.master)
        self.assertTrue(settings[3] & termios.ISIG)
        self.assertFalse(settings[3] & termios.IEXTEN)
        if hasattr(termios, "VDSUSP"):
            self.assertNotEqual(settings[6][termios.VDSUSP], b"\031")
        os.write(w.master, b"one two\027\031")
        w.expect("jobkeys › one two")

    def test_auth_rejection_does_not_replay_the_failed_instruction(self):
        w = self.window("authretry")
        self.sequence((401, {"message": "key refused"}), answer(text="试用成功"),
                      answer(text="第二次指令已处理"))
        w.send("请检查日志")
        w.expect("HTTP 401")
        hint = w.expect("authretry ›")
        w.send("/provider")
        self.assertNotIn("mock-replacement", self.replace_key(w, "mock-replacement"))
        w.send("请检查日志")
        w.expect("试用成功")
        w.expect("authretry ›")
        expected = [{"role": "user", "content": "请检查日志"}]
        self.assertEqual(self.api.requests[1][2]["input"], expected)
        self.assertEqual(self.context("authretry", 1)["input"], expected)
        self.assertEqual(self.context("authretry", 2)["input"], expected)
        self.assertIn("/provider", hint)
        self.assertEqual(self.api.requests[1][1]["Authorization"], "Bearer mock-replacement")
        w.send("请检查日志")
        w.expect("第二次指令已处理")
        self.assertEqual(self.api.requests[2][2]["input"].count(expected[0]), 2)

    def test_repeated_rejections_do_not_inflate_context_or_discard_completed_work(self):
        w = self.window("rejects")
        self.sequence((401, {}), (401, {}), answer(call("shell", {"command": "echo done"})),
                      (403, {}), answer(text="继续成功"))
        usage = []
        for _ in range(2):
            w.send("请检查日志" * 40)
            w.expect("HTTP 401")
            w.expect("rejects ›")
            usage.append(self.rpc("rejects")["context"]["used"])
        self.assertEqual(usage[0], usage[1])
        w.send("执行命令")
        w.expect("HTTP 403")
        w.expect("rejects ›")
        w.send("报告结果")
        w.expect("继续成功")
        payload = self.api.requests[-1][2]["input"]
        self.assertEqual(payload[0], {"role": "user", "content": "执行命令"})
        self.assertTrue(any(i.get("type") == "function_call_output" for i in payload))

    def test_auth_rejection_is_excluded_after_compaction_and_resume(self):
        w = self.window("reject")
        self.sequence(answer(text="之前的答复"), (403, {}), answer(text="恢复成功"))
        w.send("保留先前任务")
        w.expect("之前的答复")
        w.expect("reject ›")
        w.send("不要重放的被拒绝任务")
        w.expect("HTTP 403")
        w.expect("reject ›")
        w.send("/compact")
        w.expect("reject › /compact")
        w.expect("reject ›")
        w.exit()
        self.cli("resume", "reject", "继续工作")
        payload = str(self.api.requests[-1][2]["input"])
        self.assertIn("保留先前任务", payload)
        self.assertNotIn("不要重放的被拒绝任务", payload)
        self.assertEqual(self.context("reject", 3)["input"], self.api.requests[-1][2]["input"])

    def test_resume_command_gets_a_separate_copyable_line(self):
        win = Window(self.env, self.root, "small", dimensions=(10, 36))
        self.addCleanup(win.exit)
        win.expect("small ›")
        win.send("exit")
        win.expect("\r\n  kilncode resume small\r\n", timeout=2)
        self.assertEqual(win.p.wait(timeout=2), 0)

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
        w.expect("› /provider", timeout=2)
        os.write(w.master, b"\r")
        self.assertNotIn(KEY, self.replace_key(w, KEY, missing=True))
        w.expect("launch ›")
        self.api.respond = lambda body: completed(text="收到指令")
        w.send("检查构建")
        w.expect("正在思考")
        w.expect("收到指令")
        self.assertNotIn("CTX:", w.expect("launch ›"))
        os.write(w.master, b"\003\003")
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
        w.expect("Ctrl+C 任务菜单")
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
