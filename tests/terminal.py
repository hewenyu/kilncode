"""Exercise the terminal composer and pickers through a real terminal."""
import fcntl
import os
import re
import signal
import struct
import termios
import threading
import time
import unittest

from support import CLI, Window, answer, call, profiles
from terminal_extra import TerminalExtraMixin


class Terminal(TerminalExtraMixin, CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.env["NO_COLOR"] = "1"
        self.w = self.window("term")

    def type(self, text):
        os.write(self.w.master, text.encode())

    def tasks(self):
        return [e["payload"]["text"] for e in self.events("term") if e["type"] == "user_input"]

    def test_workspace_frames_the_session_and_keeps_drafts_across_scrollback(self):
        w = Window(self.env, self.root, "pages", dimensions=(24, 80))
        self.addCleanup(w.exit)
        header = w.expect("pages ›")
        self.assertIn("─", header)
        self.assertNotIn("│", header)
        self.assertIn("KilnCode", header)
        self.assertIn("无系统沙箱", header)
        self.assertIn("主力模型", header)
        self.assertIn("执行模型", header)
        rows = ["记录-%03d" % n for n in range(70)]
        self.sequence(answer(text="\n".join(rows)))
        w.send("list")
        w.expect(rows[-1])
        w.expect("Ctrl+C ×2 退出")
        os.write(w.master, "草稿".encode())
        w.expect("Ctrl+C 清空")
        os.write(w.master, b"\033[5~")
        older = w.expect("pages › 草稿", timeout=2)
        self.assertIn("回看", older)
        self.assertRegex(older, r"记录-0[34]\d")
        self.assertNotIn(rows[-1], older)
        os.write(w.master, b"\033[6~")
        w.expect(rows[-1], timeout=2)
        os.write(w.master, b"\033[5~")
        w.expect("回看")
        os.write(w.master, b"\033[F")
        w.expect(rows[-1], timeout=2)
        w.expect("pages › 草稿")
        self.assertEqual(len(self.api.requests), 1)
        os.write(w.master, b"\025")

    def test_mouse_wheel_scrolls_three_rows_without_recalling_or_editing_the_prompt(self):
        rows = ["row-%03d" % n for n in range(70)]
        self.sequence(answer(text="\n".join(rows)), answer(text="draft received"))
        self.w.send("list")
        self.w.expect(rows[-1])
        self.w.expect("Ctrl+C ×2 退出")
        self.type("草稿\033[D")
        self.w.expect("Ctrl+C 清空")
        self.type("\033[<64;12;5M")
        older = self.w.expect("term › 草稿", timeout=2)
        self.assertIn("回看 ↑3", older)
        self.assertIn(rows[-4], older)
        self.assertNotIn(rows[-1], older)
        # SGR release, clicks and horizontal scrolling are not key presses.
        self.type("\033[<64;12;5m\033[<0;1;1M\033[<0;1;1m\033[<66;12;5M")
        self.type("\033[M" + chr(32 + 64) + ",%")  # X10 fallback
        self.w.expect("回看 ↑6", timeout=2)
        self.type("\033[<65;12;5M\033[<65;12;5M")
        self.w.expect(rows[-1], timeout=2)
        self.type("原\r")
        self.w.expect("draft received")
        self.assertEqual(self.tasks(), ["list", "草原稿"])

    def test_split_mouse_report_and_trackpad_burst_keep_the_draft_intact(self):
        rows = ["batch-%02d" % n for n in range(60)]
        self.sequence(answer(text="\n".join(rows)), answer(text="draft received"))
        self.w.send("list")
        self.w.expect(rows[-1])
        self.w.expect("Ctrl+C ×2 退出")
        self.type("draft\033[<64;10;")
        time.sleep(.12)  # longer than the lone-Escape timeout on a slow connection
        self.type("9M")
        self.w.expect("回看 ↑3", timeout=2)
        self.w.expect("term › draft")
        self.type("\033[<64;10;9M" * 8)
        output = self.w.expect("回看 ↑27", timeout=2)
        self.assertLess(output.count("回看 ↑"), 7)
        self.type("\r")
        self.w.expect("draft received")
        self.assertEqual(self.tasks(), ["list", "draft"])

    def test_wheel_targets_the_list_under_the_pointer_and_does_not_confirm(self):
        self.type("/")
        self.w.expect("› /model")
        self.type("\033[<65;12;20M")
        self.w.expect("› /provider", timeout=2)
        self.type("\025/model\r")
        self.w.expect("› two · pair (当前)")
        self.type("\033[<65;12;22M")
        self.w.expect("› one · locked", timeout=2)
        self.type("\033[<64;12;4M\r")
        self.w.expect("应用范围 · 主力模型 · high", timeout=2)
        self.type("\003")
        self.w.expect("term ›")
        self.assertFalse(self.api.requests)

    def test_three_line_picker_keeps_wheel_focus_visible_across_resize(self):
        self.w.expect("Ctrl+C ×2 退出")
        fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", 3, 8, 0, 0))
        self.w.send("/model")
        self.w.expect("› ", timeout=2)
        self.type("\033[<65;4;3M")
        self.w.expect("› one", timeout=2)
        fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", 24, 80, 0, 0))
        self.w.p.send_signal(signal.SIGWINCH)
        self.w.expect("› one · locked", timeout=2)
        self.type("\003")
        self.w.expect("term ›")
        self.assertFalse(self.api.requests)

    def test_tool_wait_scrolls_without_echo_or_discarding_typeahead(self):
        release = self.root / "done"
        self.sequence(answer(text="\n".join("item-%02d" % n for n in range(60))),
                      answer(call("shell", {"command": "touch ready; while [ ! -f done ]; do sleep .05; done"})),
                      answer(text="tool finished"))
        self.w.send("list")
        self.w.expect("item-59")
        self.w.expect("Ctrl+C ×2 退出")
        self.w.send("run")
        try:
            self.wait((self.root / "ready").exists)
            self.type("draft\033[<64;12;5M")
            frame = self.w.expect("回看 ↑3", timeout=2)
            self.assertNotIn("^[[<", frame)
        finally:
            release.touch()
        self.w.expect("term › draft", timeout=3)
        self.type("\033[F")
        self.w.expect("tool finished")
        self.type("\025")
        self.assertEqual(self.tasks(), ["list", "run"])

    def test_details_preserve_slash_selection_and_ignore_pasted_keys(self):
        self.type("/\033[B")
        self.w.expect("› /provider")
        self.type("\024")
        self.w.expect("执行详情", timeout=2)
        # The paste and navigation belong to the reader, never the hidden menu.
        self.type("\033[200~\024\033ignored\r\033[201~\033[B\033[<65;12;20M\r\024")
        self.w.expect("› /provider", timeout=2)
        self.type("\t")
        self.w.expect("term › /provider ")
        self.type("\025")
        self.assertFalse(self.api.requests)

    def test_escape_closes_details_then_interrupts_model_with_draft_intact(self):
        release = self.begin_busy()
        block = "\n".join("第%d行" % n for n in range(8))
        self.type("\033[200~" + block + "\033[201~草稿\033[D")
        self.w.expect("› [粘贴 8 行]草稿")
        self.type("\024")
        self.w.expect("执行详情", timeout=2)
        self.type("hidden\t\r\033[A\033[5~\033")
        self.w.expect("› [粘贴 8 行]草稿", timeout=2)
        self.assertEqual(self.rpc("term")["status"], "thinking")
        self.type("\033")
        self.w.expect("已中止", timeout=4)
        self.w.expect("term › [粘贴 8 行]草稿")
        release.set()
        self.w.send("原")
        self.w.expect("reply-2")
        self.assertEqual(self.tasks(), ["first", block + "草原稿"])

    def test_escape_interrupts_shell_before_next_request_and_keeps_typeahead(self):
        command = "touch ready; while [ ! -f done ]; do sleep .05; done"
        self.sequence(answer(call("shell", {"command": command})), answer(text="draft received"))
        self.w.send("run")
        try:
            self.wait((self.root / "ready").exists)
            # Exceed the read-ahead key count. Only the final Esc outside the
            # split paste should cancel the tool.
            self.type("草稿\033[D\033[200~原")
            time.sleep(.12)
            self.type("\024\033文\r\n" + "line\r\n" * 1200 + "\033[201~\033[<64;12;5M")
            self.type("\033")
            self.w.expect("已中止", timeout=4)
        finally:
            (self.root / "done").touch()
        self.w.expect("term › 草[粘贴 1202 行]稿")
        self.assertEqual(len(self.api.requests), 1)
        self.w.send("件")
        self.w.expect("draft received")
        self.assertEqual(self.tasks(), ["run", "草原文\n" + "line\n" * 1200 + "件稿"])

    def test_ctrl_c_closes_tool_details_before_the_editor_returns(self):
        # Keep the tool active so a prompt cannot silently re-enable editor keys.
        self.sequence(answer(call("shell", {"command":
                          "touch ready; until test -e release; do sleep .05; done"})),
                      answer(text="completed normally"))
        self.w.send("run")
        try:
            self.wait((self.root / "ready").exists)
            interrupt = termios.tcgetattr(self.w.master)[6][termios.VINTR]
            self.type("draft\024")
            self.w.expect("执行详情", timeout=2)
            self.type("ignored\003")
            self.w.expect("Esc 中止", timeout=2)
            # Closing the reader restores normal signal handling during tools.
            self.assertEqual(termios.tcgetattr(self.w.master)[6][termios.VINTR], interrupt)
        finally:
            (self.root / "release").touch()
        self.w.expect("completed normally")
        self.w.expect("term › draft")
        self.type("\025")
        self.assertEqual(self.tasks(), ["run"])

    def test_shell_details_scroll_during_next_tool_without_editing_typeahead(self):
        listing = "i=1; while [ $i -le 70 ]; do printf 'row-%03d\\n' $i; i=$((i+1)); done"
        blocking = "touch ready; while [ ! -f done ]; do sleep .05; done"
        self.sequence(answer(call("shell", {"command": listing})),
                      answer(call("shell", {"command": blocking}, "call_2")),
                      answer(text="tool finished"))
        self.w.send("run")
        try:
            self.wait((self.root / "ready").exists)
            self.type("draft\024")
            self.w.expect("执行详情", timeout=2)
            self.w.expect("row-001")
            self.type("\033[B")
            self.w.expect("2 / ", timeout=2)
            self.type("\033OA")
            self.w.expect("1 / ", timeout=2)
            self.type("\033[6~")
            self.w.expect("row-028", timeout=2)
            self.type("\033[5~")
            self.w.expect("row-001", timeout=2)
            self.type("\033[F")
            self.w.expect("row-070", timeout=2)
            self.type("\033[<64;12;5M" * 25)
            self.w.expect("row-001", timeout=2)
            self.type("\033")
            self.w.expect("Esc 中止", timeout=2)
            self.type("\024")
            self.w.expect("执行详情", timeout=2)
        finally:
            (self.root / "done").touch()
        # The reader stays open across the final exchange. Earlier input still
        # belongs to the composer, and Ctrl+C closes only the reader.
        self.wait(lambda: self.rpc("term")["status"] == "idle")
        self.type("ignored\003")
        self.w.expect("tool finished")
        self.w.expect("term › draft")
        self.type("\025")
        self.assertEqual(self.tasks(), ["run"])

    def test_ctrl_l_only_clears_view_without_losing_prompt_or_context(self):
        self.sequence(answer(text="先前的答复"), answer(text="后续答复"))
        self.w.send("先前的任务")
        self.w.expect("先前的答复")
        self.w.expect("Ctrl+C ×2 退出")
        self.type("未发草稿\014")
        before = self.w.expect("已清屏", timeout=2)
        self.assertNotIn("先前的任务", before)
        self.w.expect("term › 未发草稿")
        self.type("\033[5~")
        self.assertNotIn("先前的答复", self.w.expect("term › 未发草稿"))
        self.assertEqual(len(self.api.requests), 1)
        self.type("\r")
        self.w.expect("后续答复")
        self.assertIn("先前的答复", str(self.api.requests[-1][2]["input"]))
        self.assertEqual(self.tasks(), ["先前的任务", "未发草稿"])

    def test_file_mentions_filter_insert_only_the_path_and_keep_folded_pastes(self):
        (self.root / "src").mkdir()
        (self.root / "src/app.cpp").write_text("file contents stay local")
        (self.root / "src/中文 说明.md").write_text("private body")
        block = "\n".join(str(i) for i in range(9))
        self.type("读 \033[200~" + block + "\033[201~ @app")
        self.w.expect("› src/app.cpp", timeout=2)
        self.type("\t")
        self.w.expect("[粘贴 9 行] src/app.cpp ")
        self.type("@中文\r")
        self.w.expect('src/app.cpp "src/中文 说明.md" ')
        self.assertFalse(self.api.requests)
        self.w.send("并比较")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ['读 ' + block + ' src/app.cpp "src/中文 说明.md" 并比较'])

    def test_file_completion_preserves_suffix_after_deleting_a_wide_character(self):
        (self.root / "main.cpp").touch()
        self.type("甲 保留\001@main")
        self.w.expect("› main.cpp", timeout=2)
        self.type("\033[3~\t")
        self.w.expect("term › main.cpp 保留", timeout=2)
        self.type("\r")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["main.cpp 保留"])

    def test_mention_filters_do_not_change_peer_commands_or_expose_hidden_paths(self):
        self.window("peer")
        (self.root / "peer.txt").touch()
        (self.root / ".peer-secret").touch()
        (self.root / "peer-link").symlink_to(self.home)
        (self.home / "peer-secret").touch()
        self.type("@peer")
        self.w.expect("› @peer", timeout=2)
        first = self.w.expect("Enter/Tab 插入")
        self.assertIn("peer.txt", first)
        self.assertNotIn("peer-secret", first)
        self.assertNotIn("peer-link", first)
        self.type("\033[Z")
        self.w.expect("› peer.txt")
        self.type("\033[Z")
        self.w.expect("› @peer")
        self.type("\t")
        self.w.expect("term › @peer ")
        self.assertFalse(self.api.requests)
        self.type("\025保留 @peer")
        self.w.expect("Enter/Tab 插入")
        self.type("\033")
        self.w.expect("term › 保留 @peer")
        self.type("\025")
        self.w.send("mail@example.test")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["mail@example.test"])

    def test_file_completion_at_start_cannot_become_a_peer_command_or_exit(self):
        for name in ("@danger", "exit"):
            (self.root / name).touch()
            self.type("@" + name.strip("@") + "\t")
            self.w.expect("term › ./" + name + " ", timeout=2)
            self.type("\r")
            self.w.expect("成功")
            self.w.expect("term ›")
        self.assertEqual(self.tasks(), ["./@danger", "./exit"])

    def begin_busy(self, failure=False):
        waiting, release = threading.Event(), threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            n = len(self.api.requests)
            if n == 1:
                waiting.set()
                release.wait(12)
                if failure:
                    return 400, {"error": {"message": "mock refusal"}}
            return answer(text="reply-" + str(n))

        self.api.respond = respond
        self.w.send("first")
        self.assertTrue(waiting.wait(4))
        return release

    def test_task_digits_select_but_only_enter_confirms(self):
        release = self.begin_busy()
        self.type("\003")
        self.w.expect("› 1. 取消任务")
        self.type("2")
        self.w.expect("› 2. 后台运行", timeout=2)
        self.type("3")
        self.w.expect("› 3. 退出")
        self.type("\033[200~1\r\033[201~0")
        self.w.expect("› 3. 退出")
        self.assertEqual(self.rpc("term")["status"], "thinking")
        self.type("1")
        self.w.expect("› 1. 取消任务")
        self.type("\r")
        self.w.expect("已中止")
        self.w.expect("term ›")
        release.set()
        self.assertIsNone(self.w.p.poll())

    def test_queue_task_digits_and_exit_warning_follow_visible_choices(self):
        release = self.begin_busy()
        self.type("待发\t")
        self.w.expect("已排队 1 条")
        self.type("\003")
        self.w.expect("任务仍在运行")
        menu = self.w.expect("Esc 返回")
        self.assertNotIn("后台运行", menu)
        self.assertIn("2. 退出并丢弃未发消息", menu)
        self.type("3")
        self.w.expect("› 1. 取消任务")
        self.type("2")
        self.w.expect("› 2. 退出并丢弃未发消息")
        self.type("\033")
        self.w.expect("已排队 1 条")
        release.set()
        self.w.expect("reply-2")
        self.assertEqual(self.tasks(), ["first", "待发"])

    def test_hidden_draft_prevents_background_and_is_recoverable(self):
        release = self.begin_busy()
        self.type("待发\t原草稿\033[D\033[1;2D")
        self.w.expect("› 待发")
        self.type("\025")
        self.w.expect("原草稿已保留")
        self.type("\003")
        self.w.expect("任务仍在运行")
        menu = self.w.expect("Esc 返回")
        self.assertNotIn("后台运行", menu)
        self.assertIn("退出并丢弃未发消息", menu)
        self.type("\033")
        self.w.expect("原草稿已保留")
        release.set()
        self.w.expect("reply-1")
        self.w.expect("term ›")
        self.type("\004")
        self.w.expect("term › 原草稿", timeout=2)
        self.w.send("有")
        self.w.expect("reply-2")
        self.assertEqual(self.tasks(), ["first", "原草有稿"])

    def test_history_draft_prevents_background_until_restored(self):
        release = self.begin_busy()
        self.type("临时草稿\033[A")
        self.w.expect("› first")
        self.type("\025\003")
        self.w.expect("任务仍在运行")
        menu = self.w.expect("Esc 返回")
        self.assertNotIn("后台运行", menu)
        self.assertIn("退出并丢弃未发消息", menu)
        self.type("\033")
        self.w.expect("Ctrl+C 任务菜单")
        self.type("\033[B")
        self.w.expect("› 临时草稿")
        self.type("\033[A\025\004")
        self.w.expect("› 临时草稿")
        release.set()
        self.w.expect("reply-1")
        self.w.expect("term › 临时草稿")
        self.assertEqual(self.tasks(), ["first"])
        self.type("\025")

    def test_model_picker_keeps_digit_leading_search(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["pair"]["model"] = "123"
        self.config(cfg)
        win = self.window("digits")
        win.send("/model")
        win.expect("选择模型")
        os.write(win.master, b"123")
        win.expect("筛选  123")
        win.expect("› 123")
        win.send("")
        win.expect("选择推理强度 · 123")
        os.write(win.master, b"\003")
        win.expect("digits ›")
        self.assertFalse(self.api.requests)

    def test_first_run_hint_stays_in_the_transient_prompt(self):
        self.config({})
        win = Window(self.env, self.root, "fresh", dimensions=(24, 80))
        self.addCleanup(win.exit)
        # Text written above the editor stays in the scrollback after setup.
        header = win.expect("fresh ›")
        self.assertNotIn("尚未配置", header)
        self.assertNotIn("按 Enter 开始", header)
        self.assertIn("连接模型服务", win.expect("Enter 开始配置"))
        os.write(win.master, b"\033")
        win.expect("fresh › 输入任务")
        self.assertFalse(self.api.requests)

    def test_narrow_key_prompt_shows_both_back_and_cancel(self):
        self.config({})
        win = Window(self.env, self.root, "key", dimensions=(8, 36))
        self.addCleanup(win.exit)
        win.expect("配置自定义提供商")
        win.send("")
        win.expect("选择服务预设")
        win.send("自定义服务 (OpenAI")
        win.expect("Base URL")
        win.send(self.env["KILNCODE_BASE_URL"])
        win.expect("输入 API 密钥")
        self.assertIn("Esc 返回", win.expect("Ctrl+C 取消", timeout=2))
        os.write(win.master, b"\003")
        win.expect("key ›")
        self.assertFalse(self.api.requests)

    def test_tab_queues_once_in_order_and_recall_restores_the_displaced_draft(self):
        release = self.begin_busy()
        self.type("第二条\t")
        self.w.expect("已排队 1 条", timeout=2)
        self.type("第三条\t")
        self.w.expect("已排队 2 条")
        self.type("草稿\033[D\033[1;2D")
        self.w.expect("› 第三条")
        self.type("补充\t")
        self.w.expect("› 草稿")
        self.type("原")
        self.w.expect("› 草原稿")
        self.assertEqual(self.tasks(), ["first"])
        self.assertEqual(len(self.api.requests), 1)
        release.set()
        self.w.expect("reply-3")
        self.w.expect("term › 草原稿")
        self.assertEqual(self.tasks(), ["first", "第二条", "第三条补充"])
        self.assertEqual(len(self.api.requests), 3)
        self.type("\025")

    def test_running_mention_tab_completes_before_queue_and_preserves_paste_on_recall(self):
        (self.root / "main.cpp").touch()
        release = self.begin_busy()
        self.type("看 @main\t")
        self.w.expect("› 看 main.cpp ", timeout=2)
        block = "\n".join(str(i) for i in range(7))
        self.type("\033[200~" + block + "\033[201~\t")
        self.w.expect("已排队 1 条")
        self.type("\033[1;3A")
        self.w.expect("› 看 main.cpp [粘贴 7 行]")
        release.set()
        self.w.expect("reply-1")
        self.w.expect("term › 看 main.cpp [粘贴 7 行]")
        self.assertEqual(len(self.api.requests), 1)
        self.w.send("再查")
        self.w.expect("reply-2")
        self.assertEqual(self.tasks(), ["first", "看 main.cpp " + block + "再查"])

    def test_queue_limit_keeps_current_draft_and_all_previously_queued_messages(self):
        release = self.begin_busy()
        self.type("".join("next-" + str(i) + "\t" for i in range(8)))
        self.w.expect("已排队 8 条", timeout=2)
        self.type("暂不发送\t")
        self.w.expect("队列已满，已保留草稿", timeout=2)
        self.type("\033[1;3A")
        self.w.expect("› next-7")
        self.type("\t")
        self.w.expect("› 暂不发送")
        release.set()
        self.w.expect("reply-9")
        self.w.expect("term › 暂不发送")
        self.assertEqual(self.tasks(), ["first"] + ["next-" + str(i) for i in range(8)])
        self.type("\025")

    def test_live_paste_shows_a_bounded_preview_before_the_terminator(self):
        release = self.begin_busy()
        block = "line\n" * 1600
        self.type("\033[200~" + block)
        self.w.expect("[粘贴中…]", timeout=3)
        self.type("\033[201~")
        self.w.expect("[粘贴 1601 行]")
        release.set()
        self.w.expect("reply-1")
        self.w.expect("term › [粘贴 1601 行]")
        self.assertEqual(self.tasks(), ["first"])
        self.type("\025")

    def test_rejected_paste_cannot_queue_a_partial_draft(self):
        release = self.begin_busy()
        self.type("仅草稿\033[200~" + "x" * (128 * 1024) + "\033[201~\t")
        self.w.expect("128 KiB", timeout=8)
        release.set()
        self.w.expect("reply-1")
        self.w.expect("term › 仅草稿", timeout=2)
        self.assertEqual(self.tasks(), ["first"])
        self.type("\025")

    def test_queue_rejects_local_and_peer_commands_without_discarding_input(self):
        release = self.begin_busy()
        for command in ("/exit", "@peer test", "exit()", "clear", "/clear"):
            self.type(command + "\t")
            self.w.expect("不能排队", timeout=2)
            self.type("\025")
        release.set()
        self.w.expect("reply-1")
        self.w.expect("term ›")
        self.assertEqual(self.tasks(), ["first"])

    def check_queue_paused(self, reason):
        release = self.begin_busy(failure=reason == "error")
        self.type("不能误投\t")
        self.w.expect("已排队 1 条", timeout=2)
        if reason == "route":
            self.rpc("term", "switch_model", role="commander", profile="fast")
        if reason == "cancel":
            self.type("\033")
            self.w.expect("已中止")
        release.set()
        self.w.expect("队列已暂停")
        self.w.expect("退出会丢弃", timeout=2)
        self.type("\033[1;3A")
        self.w.expect("term › 不能误投")
        self.assertEqual(len(self.api.requests), 1)
        self.assertEqual(self.tasks(), ["first"])
        self.type("\025")

    def test_route_change_pauses_queue(self):
        self.check_queue_paused("route")

    def test_error_pauses_queue(self):
        self.check_queue_paused("error")

    def test_cancel_pauses_queue(self):
        self.check_queue_paused("cancel")


if __name__ == "__main__":
    unittest.main()
