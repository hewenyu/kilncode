"""Exercise the inline composer and pickers through a real terminal."""
import fcntl
import os
import signal
import struct
import termios
import unittest

from support import CLI, profiles


class Terminal(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.env["NO_COLOR"] = "1"
        self.w = self.window("term")

    def type(self, text):
        os.write(self.w.master, text.encode())

    def tasks(self):
        return [e["payload"]["text"] for e in self.events("term") if e["type"] == "user_input"]

    def test_footer_follows_route_and_preserves_the_draft(self):
        self.w.expect("上下文剩余", timeout=2)
        self.type("草稿")
        self.w.expect("草稿")
        self.rpc("term", "set_reasoning", role="commander", reasoning_level="max")
        self.w.expect("two · max")
        self.w.send("继续")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["草稿继续"])

    def test_question_and_control_g_dismiss_without_submitting(self):
        self.type("?")
        self.w.expect("/provider", timeout=2)
        self.w.expect("/effort")
        self.type("\033")
        self.w.expect("term ›")
        self.type("这个问题?\007")
        self.w.expect("/provider")
        self.type("\007")
        self.w.expect("这个问题?")
        self.w.send(" 保留")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["这个问题? 保留"])
        self.assertEqual(len(self.api.requests), 1)

    def test_slash_filter_completion_and_escape_keep_the_command(self):
        self.type("/")
        self.w.expect("/model", timeout=2)
        self.type("prov")
        self.w.expect("› /provider")
        self.type("\t")
        self.w.expect("term › /provider ")
        self.type("\025/ms\r")
        self.w.expect("term › /msg ")
        self.type("\025/hel")
        self.w.expect("› /help")
        self.type("\033")
        self.w.expect("term › /hel")
        self.w.send("p")
        self.w.expect("/corps")
        self.assertEqual(self.api.requests, [])

    def test_prefix_enter_cannot_issue_destructive_commands(self):
        for prefix, command in (("/cle", "/clean"), ("/roll", "/rollback"), ("/ex", "/exit")):
            with self.subTest(prefix=prefix):
                self.type("\025" + prefix + "\r")
                self.w.expect("term › " + command + " ", timeout=2)
        self.type("\025")
        self.w.send("still here")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["still here"])

    def test_narrow_menu_keeps_second_choice_visible_and_selectable(self):
        for cols in (32, 33, 34):
            with self.subTest(cols=cols):
                fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", 7, cols, 0, 0))
                self.type("\025/mo\033[B")
                self.w.expect("› /models", timeout=2)
                self.w.expect("term › /mo")
                self.type("\t")
                self.w.expect("term › /models ")
        self.type("\025")

    def test_picker_navigation_and_cancel_leave_current_model_unchanged(self):
        self.w.send("/model")
        self.w.expect("选择模型", timeout=2)
        self.w.expect("(当前)")
        self.type("\033[B")
        self.w.expect("Enter 确认")
        self.type("locked")
        self.w.expect("筛选")
        self.type("\033")
        self.w.expect("term ›")
        self.assertEqual(self.rpc("term")["routing"]["commander"]["profile"], "pair")
        self.assertEqual(self.api.requests, [])

    def test_unfinished_picker_paste_keeps_serving_control_requests(self):
        self.w.send("/model")
        self.w.expect("Enter 确认")
        # Wait for the redraw after the start marker, then deliberately leave
        # the paste unfinished while a separate client asks for the snapshot.
        self.type("\033[200~")
        self.w.expect("筛选")
        self.type("pair")
        try:
            self.assertEqual(self.rpc("term")["routing"]["commander"]["profile"], "pair")
        finally:
            self.type("\033[201~")
            self.w.expect("筛选  pair")
            self.type("\003")
            self.w.expect("term ›")
        self.assertEqual(self.api.requests, [])

    def test_unconfirmed_profile_default_is_not_the_current_effort(self):
        self.rpc("term", "switch_model", role="commander", profile="fast")
        self.w.send("/model")
        self.w.expect("选择模型", timeout=2)
        self.w.send("pair")
        self.w.expect("选择推理强度")
        menu = self.w.expect("Enter 确认")
        self.assertIn("默认", menu)
        self.assertNotIn("(当前)", menu)
        self.type("\003")
        self.w.expect("term ›")
        self.assertEqual(self.rpc("term")["routing"]["commander"]["profile"], "fast")

    def test_cancelled_provider_field_paste_never_enters_history(self):
        self.w.send("/provider")
        self.w.expect("新增 API 提供商", timeout=2)
        self.w.send("新增")
        self.w.expect("提供商名称")
        self.type("\033[200~temporary-provider\033[201~")
        self.w.expect("temporary-provider")
        self.type("\033")
        self.w.expect("term ›")
        self.type("\033[A")
        self.w.expect("term › /provider")
        self.type("\025")
        self.assertEqual(self.api.requests, [])

    def test_multiline_cursor_moves_by_display_column_and_survives_resize(self):
        self.type("前甲\033[13;2u尾")
        self.w.expect("尾")
        fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", 10, 24, 0, 0))
        self.w.p.send_signal(signal.SIGWINCH)
        self.w.expect("尾")
        self.type("\033[A中\033[B!\r")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["前中甲\n尾!"])

    def test_long_paste_is_atomic_and_resubmits_exactly_from_history(self):
        text = "\n".join("第%d行" % n for n in range(12))
        self.type("前\033[200~" + text + "\033[201~")
        self.w.expect("[粘贴 12 行]", timeout=2)
        self.type("\033[200~" + "x" * 1200 + "\033[201~")
        self.w.expect("[粘贴 1 行]")
        self.type("\177后\r")
        self.w.expect("成功")
        self.w.expect("term ›")
        self.type("\033[A")
        self.w.expect("[粘贴 12 行]")
        self.type("\r")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["前" + text + "后"] * 2)

    def test_ctrl_c_cancels_picker_and_clears_a_draft_without_a_foreground_group(self):
        # The test PTY has no foreground process group to deliver SIGINT to.
        self.w.send("/model")
        self.w.expect("选择模型", timeout=2)
        self.type("\003")
        self.w.expect("term ›", timeout=2)
        self.type("cancel")
        self.w.expect("cancel")
        self.type("\003")
        self.w.expect("^C", timeout=2)
        self.w.send("resume")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["resume"])

    def test_down_from_multiline_history_restores_original_draft_cursor(self):
        self.type("history\033\rentry\r")
        self.w.expect("成功")
        self.w.expect("term ›")
        self.type("甲乙\033[D\033[A")
        self.w.expect("history")
        self.type("\033[B中\r")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["history\nentry", "甲中乙"])

    def test_over_limit_paste_cannot_silently_submit_a_prefix(self):
        self.type("draft\033[200~" + "x" * (128 * 1024) + "\033[201~\r")
        self.w.expect("128 KiB", timeout=4)
        self.w.send(" restored")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["draft restored"])


if __name__ == "__main__":
    unittest.main()
