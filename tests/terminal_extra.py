"""Additional terminal composer and picker tests (mixed into tests/terminal.py)."""
import fcntl
import os
import re
import signal
import struct
import termios

from support import Window, answer, profiles


class TerminalExtraMixin:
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
        self.assertIn("─", before)
        self.assertNotIn("│", before)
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
        self.assertIn("中中中", frame)
        self.assertNotIn("│", frame)
        self.assertNotIn("?中", frame)
