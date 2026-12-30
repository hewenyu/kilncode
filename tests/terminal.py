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

    def test_workspace_frames_the_session_and_keeps_drafts_across_scrollback(self):
        w = Window(self.env, self.root, "pages", dimensions=(24, 80))
        self.addCleanup(w.exit)
        header = w.expect("pages ›")
        self.assertIn("╭", header)
        self.assertIn("KilnCode", header)
        self.assertIn("无系统沙箱", header)
        self.assertIn("主力模型", header)
        self.assertIn("执行模型", header)
        w.expect("╯", timeout=2)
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
        self.w.expect("› 主力模型")
        self.type("\033[<65;12;22M")
        self.w.expect("› 执行模型", timeout=2)
        self.type("\033[<64;12;4M\r")
        self.w.expect("选择模型 · 执行模型", timeout=2)
        self.type("\003")
        self.w.expect("term ›")
        self.assertFalse(self.api.requests)

    def test_three_line_picker_keeps_wheel_focus_visible_across_resize(self):
        self.w.expect("Ctrl+C ×2 退出")
        fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", 3, 8, 0, 0))
        self.w.send("/model")
        self.w.expect("› 主", timeout=2)
        self.type("\033[<65;4;3M")
        self.w.expect("› 执", timeout=2)
        fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", 24, 80, 0, 0))
        self.w.p.send_signal(signal.SIGWINCH)
        self.w.expect("› 执行模型", timeout=2)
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
        self.type("\033[C")
        self.w.expect("› peer.txt")
        self.type("\033[C")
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
        win.expect("选择角色")
        win.send("")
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

    def test_three_row_input_has_contrasting_light_and_dark_styles(self):
        colors = []
        for name, palette in (("light", "0;15"), ("dark", "15;0")):
            with self.subTest(palette=palette):
                env = dict(self.env, COLORFGBG=palette, TERM="xterm-256color")
                env.pop("NO_COLOR")
                win = Window(env, self.root, name)
                self.addCleanup(win.exit)
                win.expect("\033[?2004h", timeout=2)
                frame = win.expect("上下文剩余", timeout=2)
                rows = frame.splitlines()
                pos = next(i for i, row in enumerate(rows) if name + " ›" in row)
                self.assertGreater(pos, 0)
                self.assertIn("输入任务，或按 / 查看命令", rows[pos])
                for i in range(pos - 1, pos + 2):
                    self.assertRegex(rows[i], r"\033\[[\d;]*48;5;\d+")
                    if i != pos:
                        self.assertNotIn("输入任务", rows[i])
                colors.append(re.search(r"48;5;(\d+)", rows[pos])[1])
        self.assertEqual(len(set(colors)), 2)

    def test_composer_shows_placeholder_exit_and_menu_below_input_without_color(self):
        self.w.expect("输入任务，或按 / 查看命令", timeout=2)
        footer = self.w.expect("Ctrl+C ×2 退出")
        self.assertIn("上下文剩余", footer)
        self.assertNotRegex(footer, r"\033\[[\d;]*m")
        self.type("/mo")
        self.w.expect("term › /mo")
        menu = self.w.expect("› /model", timeout=2)
        self.assertGreaterEqual(menu.count("\n"), 2)
        self.assertNotRegex(menu, r"\033\[[\d;]*m")
        self.type("\025")

    def test_colored_resize_erases_reflowed_draft_without_padding_spaces(self):
        env = dict(self.env, COLORFGBG="0;15", TERM="xterm-256color")
        env.pop("NO_COLOR")
        win = Window(env, self.root, "reflow", dimensions=(24, 88))
        self.addCleanup(win.exit)
        win.expect("Ctrl+C ×2 退出")
        draft = "请找出最长的那一行，重新计算风险并按严重性排序。"
        os.write(win.master, draft.encode())
        frame = win.expect("Ctrl+C 清空")
        self.assertIn("reflow › " + draft, frame)
        fcntl.ioctl(win.master, termios.TIOCSWINSZ, struct.pack("hhhh", 24, 36, 0, 0))
        win.p.send_signal(signal.SIGWINCH)
        before = win.expect("reflow ›")
        # Repaint from the new origin. Relative erasure is unsafe after a resize.
        self.assertIn("\033[2J", before)
        self.assertIn("╭", before)
        self.assertNotIn(" " * 87, frame)
        self.assertIn("\033[K", frame)
        win.expect("排序。")
        os.write(win.master, b"\003\003")
        self.assertEqual(win.p.wait(timeout=3), 0)

    def test_focus_reports_keep_help_open_and_do_not_touch_draft(self):
        self.type("草稿\007\033[O\033[I")
        self.w.expect("Ctrl+C 收起", timeout=2)
        self.type("\033")
        self.w.expect("term › 草稿")
        self.w.send("继续")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["草稿继续"])

    def test_application_cursor_keys_navigate_and_complete_slash_options(self):
        self.type("/mo\033OB\t")
        self.w.expect("term › /models ", timeout=2)
        self.type("\025")

    def test_shrinking_both_dimensions_preserves_the_last_reply(self):
        for _ in range(2):
            self.w.send("short task")
            self.w.expect("成功")
            self.w.expect("Ctrl+C ×2 退出")
        self.type("当前草稿")
        self.w.expect("Ctrl+C 清空")
        fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", 8, 36, 0, 0))
        self.w.p.send_signal(signal.SIGWINCH)
        frame = self.w.expect("term › 当前草稿")
        self.assertIn("成功", frame)
        self.assertNotIn("\033[?1049l", frame)
        self.type("\025")

    def test_resizing_preserves_cache_percentage_model_and_exit_action(self):
        reply = answer(text="measured")
        reply["usage"] = {"input_tokens": 100, "input_tokens_details": {"cached_tokens": 70}}
        self.sequence(reply)
        self.w.send("measure")
        self.w.expect("measured")
        self.w.expect("Ctrl+C ×2 退出")
        for rows, cols in ((8, 36), (16, 56), (24, 80)):
            with self.subTest(rows=rows, cols=cols):
                fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", rows, cols, 0, 0))
                self.w.p.send_signal(signal.SIGWINCH)
                self.w.expect("term ›")
                frame = self.w.expect("Ctrl+C ×2 退出")
                self.assertLess(frame.count("\n"), rows)
                self.assertIn("two", frame)
                self.assertIn("缓存 70%", frame)
                if cols >= 56:
                    self.assertIn("上下文剩余", frame)
                if cols >= 80:
                    self.assertIn(self.root.name, frame)

    def test_narrow_placeholder_still_explains_slash_commands(self):
        self.w.expect("Ctrl+C ×2 退出")
        fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", 7, 24, 0, 0))
        self.w.p.send_signal(signal.SIGWINCH)
        self.w.expect("term › / 查看命令", timeout=2)
        self.w.expect("Ctrl+C ×2 退出")
        self.assertFalse(self.tasks())

    def test_soft_wrap_and_vertical_motion_share_chinese_display_columns(self):
        fcntl.ioctl(self.w.master, termios.TIOCSWINSZ, struct.pack("hhhh", 10, 24, 0, 0))
        self.type("甲乙丙丁戊己庚辛壬癸")
        self.w.expect("term › 甲乙丙丁戊己庚辛", timeout=2)
        self.w.expect("       壬癸", timeout=2)
        self.type("\033[A中\033[B!\r")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["甲乙中丙丁戊己庚辛壬癸!"])

    def test_history_search_escape_keeps_cursor_enter_restores_for_editing(self):
        self.w.send("earlier task")
        self.w.expect("成功")
        self.w.expect("term ›")
        self.type("草稿\033[D\022")
        self.w.expect("搜索历史", timeout=2)
        self.type("\033")
        self.w.expect("term › 草稿")
        self.w.send("原")
        self.w.expect("成功")
        self.w.expect("term ›")
        self.type("\022earl")
        self.w.expect("筛选  earl")
        self.w.expect("› earlier task")
        self.type("\r")
        self.w.expect("term › earlier task")
        self.assertEqual(self.tasks(), ["earlier task", "草原稿"])
        self.w.send(" edited")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["earlier task", "草原稿", "earlier task edited"])

    def test_invalid_login_argument_is_hidden_and_never_saved_to_history(self):
        self.w.send("before")
        self.w.expect("成功")
        self.w.expect("term ›")
        self.type("\033[200~/login invalid-local-fixture\033[201~")
        output = self.w.expect("/login ***", timeout=2)
        self.type("\r")
        output += self.w.expect("/login ***")
        output += self.w.expect("term ›")
        self.type("\033[A")
        output += self.w.expect("term › before")
        self.assertNotIn("invalid-local-fixture", output)
        self.assertEqual(self.tasks(), ["before"])
        self.type("\025")

    def test_yank_restores_cut_word_line_and_folded_paste(self):
        lines = "\n".join("第%d行" % n for n in range(8))
        self.type("hello there\027\031")  # Ctrl+W, Ctrl+Y
        self.w.expect("term › hello there", timeout=2)
        self.type("\033[200~" + lines + "\033[201~\025\031")  # Ctrl+U, Ctrl+Y
        self.w.expect("hello there[粘贴 8 行]")
        self.type("\033[D\013\031\r")  # Ctrl+K, Ctrl+Y
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["hello there" + lines])

    def test_footer_describes_actual_interrupt_action(self):
        self.w.expect("Ctrl+C ×2 退出")
        self.type("草稿")
        self.w.expect("Ctrl+C 清空", timeout=2)
        self.type("\007")
        self.w.expect("Ctrl+C 收起", timeout=2)
        self.type("\003")
        self.w.expect("term › 草稿")
        self.type("\003")
        self.w.expect("再按 Ctrl+C 退出")
        self.assertFalse(self.tasks())

    def test_history_search_keeps_draft_when_incoming_mail_is_delivered(self):
        self.w.send("previous")
        self.w.expect("成功")
        self.w.expect("term ›")
        self.type("草稿\033[D\022")
        self.w.expect("搜索历史")
        self.rpc("term", "send_msg", **{"from": "operator", "kind": "note", "content": "hello"})
        self.w.expect("✉ @operator", timeout=2)
        self.w.expect("term › 草稿")
        self.w.send("原")
        self.w.expect("成功")
        self.assertEqual(self.tasks(), ["previous", "草原稿"])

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
        self.w.expect("PgDn")
        self.assertEqual(self.api.requests, [])

    def test_prefix_enter_cannot_issue_destructive_commands(self):
        for prefix, command in (("/cle", "/clear"), ("/cle\033[B", "/clean"),
                                ("/roll", "/rollback"), ("/ex", "/exit")):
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
                self.w.expect("term › /mo", timeout=2)
                self.w.expect("› /models", timeout=2)
                self.type("\t")
                self.w.expect("term › /models ")
        self.type("\025")

    def test_picker_navigation_and_cancel_leave_current_model_unchanged(self):
        self.w.send("/model")
        self.w.expect("选择角色")
        self.w.send("")
        self.w.expect("选择模型", timeout=2)
        self.w.expect("(当前)")
        self.type("\033[B")
        self.w.expect("Enter 确认")
        self.type("locked")
        self.w.expect("筛选")
        self.type("\033")
        self.w.expect("选择角色")
        self.type("\033")
        self.w.expect("term ›")
        self.assertEqual(self.rpc("term")["routing"]["commander"]["profile"], "pair")
        self.assertEqual(self.api.requests, [])

    def test_unfinished_picker_paste_keeps_serving_control_requests(self):
        self.w.send("/model")
        self.w.expect("选择角色")
        self.w.send("")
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
        self.w.expect("选择角色")
        self.w.send("")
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
        self.w.expect("Base URL")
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
        self.w.expect("选择角色")
        self.w.send("")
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

    def test_over_512k_utf8_partial_line_truncates_on_char_boundary(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["pair"]["context_limit"] = 2000000
        self.config(cfg)
        self.w.exit()
        # Use a wide/tall PTY so all ~176 wrapped rows of the 512 KiB line fit on one screen,
        # exposing byte 0 of the truncated line immediately.
        w = Window(self.env, self.root, "utf8", dimensions=(200, 2000))
        self.addCleanup(w.exit)
        self.w = w
        w.expect("Ctrl+C ×2 退出", timeout=4)
        # 174763 * 3 + 4 = 524293 bytes -> drop = 5 (5 % 3 == 2), landing on UTF-8 continuation 0xAD.
        self.sequence(answer(text="中" * 174763 + "DONE"))
        w.send("one")
        frame = w.expect("DONE", timeout=8)
        self.assertIn("│ 中中中", frame)
        self.assertNotIn("│ ?中", frame)
        self.assertNotIn("?中", frame)


if __name__ == "__main__":
    unittest.main()
