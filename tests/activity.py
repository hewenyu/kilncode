"""Visible work must match real actions, across streaming and tool boundaries."""
import os
import threading
import unittest

from support import CLI, KEY, Window, answer, call, wire_conv, wire_user_prompts


class Activity(CLI):
    def panel(self, name):
        w = Window(dict(self.env, NO_COLOR="1"), self.root, name, dimensions=(30, 104))
        self.addCleanup(w.exit)
        w.expect(name + " ›")
        return w

    def test_group_only_successful_reads_and_show_first_error(self):
        for name in ["one.txt", "two.txt", "three.txt"]:
            (self.root / name).write_text("fixture")
        self.sequence(answer(call("read_file", {"path": "one.txt"}, "a"),
                             call("read_file", {"path": "two.txt"}, "b"),
                             call("shell", {"command": "printf 'boom\\nmore\\n' >&2; exit 7"}, "bad"),
                             call("read_file", {"path": "three.txt"}, "c")),
                      answer(text="final message"))
        w = self.panel("fold")
        w.send("check")
        history = w.expect("final message")
        self.assertIn("已读 2 项", history)
        self.assertNotIn("已读 3 项", history)
        self.assertIn("退出码 7", history)
        self.assertIn("boom", history)
        self.assertIn("ms", history)
        self.assertEqual(sum(e["type"] == "tool_result" for e in self.events("fold")), 4)

    def test_live_shell_clock_details_and_redaction(self):
        self.sequence(answer(call("shell", {"command": "echo " + KEY + "; sleep 2; echo success-marker"})),
                      answer(text="completed task"))
        w = self.panel("ticker")
        w.send("run a test")
        frames = w.expect("completed task")
        self.assertIn("正在执行", frames)
        self.assertIn("1s", frames)
        self.assertIn("Esc 中止", frames)
        self.assertIn("退出码 0", frames)
        self.assertNotIn(KEY, frames)
        os.write(w.master, b"\024")
        w.expect("执行详情", 2)
        self.assertNotIn(KEY, w.expect("success-marker"))
        os.write(w.master, b"\033")

    def test_fixed_members_and_tool_history_survive_completion(self):
        tasks = [dict(name="docs", task="check docs", files=["guide.md"]),
                 dict(name="tests", task="check tests " + "case " * 24 + "verify-tail", files=["cases.py"])]
        barrier = threading.Barrier(2, timeout=5)
        release = threading.Event()
        (self.root / "guide.md").write_text("guide")

        def respond(body):
            prompt = wire_user_prompts(body)[0]
            conv = wire_conv(body)
            if prompt == "project":
                return answer(call("spawn_unit", {"units": tasks})) if len(conv) == 1 else answer(text="finished wave")
            if len(conv) == 1:
                barrier.wait()
            if prompt == "check docs" and len(conv) == 1:
                return answer(call("read_file", {"path": "guide.md"}))
            if prompt.startswith("check tests"):
                release.wait(8)
            return answer(text="checked")

        self.api.respond = respond
        w = self.panel("crew")
        w.send("/swarm project")
        try:
            self.wait(lambda: len(self.api.requests) >= 4)
            frames = w.expect("等待 1 人", 3)
            self.assertIn("● main", frames)
            self.assertIn("check tests", frames)
            self.assertNotIn("执行模型  ", frames)

            os.write(w.master, b"\024")
            w.expect("执行详情")
            w.expect("check docs")
            w.expect("read_file")
            os.write(w.master, b"\033")
        finally:
            release.set()
        w.expect("finished wave")
        os.write(w.master, b"\024")
        w.expect("执行详情")
        w.expect("guide.md")
        w.expect("cases.py")
        w.expect("verify-tail", 1)
        os.write(w.master, b"\033")


if __name__ == "__main__":
    unittest.main()
