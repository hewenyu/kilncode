"""The CLI and interactive routing share a validated profile selection."""
import json
import os
import re
import unittest

from support import CLI, answer, profiles


class Routing(CLI):
    def setUp(self):
        super().setUp()
        self.env["NO_COLOR"] = "1"
        conf = profiles(self.env["KILNCODE_BASE_URL"])
        for key, provider in {"pair": "first", "locked": "first",
                              "fast": "second", "budget": "second"}.items():
            conf["profiles"][key]["provider"] = provider
        self.data = conf
        self.config(conf)

    def test_provider_model_and_effort_reach_wire_without_changing_defaults(self):
        for i, flags in enumerate([["--provider", "first", "-m", "two", "--effort", "max"],
                                   ["-p", "pair", "-c", 'model_reasoning_effort="max"'],
                                   ["-c", "model_provider=first", "-c", "model=pair", "--effort", "max"]]):
            self.cli("run", "--name", "route" + str(i), *flags, "demo")
            body = self.api.requests[-1][2]
            self.assertEqual((body["model"], body["reasoning"]["effort"]), ("two", "xhigh"))
        route = json.loads(self.cli("models").stdout)["routing"]["commander"]
        self.assertEqual((route["provider"], route["reasoning_level"]), ("first", "high"))
        by_provider = json.loads(self.cli("models", "--provider", "second").stdout)
        self.assertEqual(by_provider["routing"]["commander"]["profile"], "fast")
        self.assertEqual(by_provider["routing"]["auditor"]["profile"], "judge")
        self.cli("resume", "route0", "--provider", "second", "-m", "none", "continue")
        self.assertEqual(self.api.requests[-1][2]["model"], "none")

    def test_invalid_provider_and_ambiguous_model_fail_before_requests(self):
        self.data["profiles"]["fast"]["model"] = "two"
        self.config(self.data)
        for args, message in [
            (["-m", "two"], "ambiguous"), (["--provider", "missing"], "provider"),
            (["--provider", "second", "--profile", "pair"], "provider"),
            (["--provider", "second", "--model", "two", "--effort", "max"], "不支持"),
            (["-c", "bad_key=a"], "unsupported"),
        ]:
            with self.subTest(args=args):
                self.assertIn(message, self.cli("run", *args, "demo", code=1).stderr)
        self.assertEqual(self.api.requests, [])
        self.cli("run", "-m", "two", "--provider", "second", "demo")
        self.assertNotIn("reasoning", self.api.requests[-1][2])

    def test_exact_model_id_wins_over_a_preexisting_profile_alias(self):
        # A previously generated alias can become a real upstream ID on refresh.
        self.data["profiles"]["locked"]["model"] = "pair"
        self.config(self.data)
        for flags, expected in [(["--model", "pair"], "pair"),
                                (["--provider", "first", "-m", "pair"], "pair"),
                                (["--profile", "pair"], "two")]:
            with self.subTest(flags=flags):
                self.cli("run", *flags, "demo")
                self.assertEqual(self.api.requests[-1][2]["model"], expected)

    def test_duplicate_real_model_ids_require_explicit_selection_even_when_one_is_an_alias(self):
        self.data["profiles"]["pair"]["model"] = "pair"
        self.data["profiles"]["fast"]["model"] = "pair"
        self.config(self.data)
        self.assertIn("ambiguous", self.cli("run", "-m", "pair", "demo", code=1).stderr)
        self.assertEqual(self.api.requests, [])
        for flags, expected in [(["--profile", "pair"], "first"),
                                (["--provider", "second", "-m", "pair"], "second")]:
            route = json.loads(self.cli("models", *flags).stdout)["routing"]["commander"]
            self.assertEqual(route["provider"], expected)

    @staticmethod
    def model_menu(win, role="主力模型"):
        if role == "执行模型":
            win.send("/model executor")
            win.expect("选择模型 · 执行模型")
        else:
            win.send("/model")
            win.expect("选择模型 · 主力模型")

    @staticmethod
    def scope(win, default=False):
        win.expect("应用范围")
        win.expect("Enter 确认")
        win.send("设为默认" if default else "")

    def feedback(self, win, model, role="主力模型", default=False):
        message = win.expect("下次请求生效")
        scope = "已设为默认" if default else "仅本次会话"
        self.assertIn(f"{role} {model} · {scope}", message)
        self.assertNotIn("commander  ", message)
        self.assertNotIn("executor  ", message)

    @staticmethod
    def key_menu(win):
        win.send("/provider")
        win.expect("选择 API 提供商")
        win.send("更新 API 密钥")

    @staticmethod
    def key_scope(win):
        win.expect("密钥保存方式")
        win.send("仅本次会话")

    def test_picker_back_then_apply_once_and_resume(self):
        win = self.window("picker", "--model", "fast")
        win.send("/provider")
        win.expect("选择 API 提供商")
        win.send("first")
        win.expect("选择模型")
        win.send("pair")
        win.expect("选择推理强度")
        self.assertEqual(self.rpc("picker")["routing"]["commander"]["profile"], "fast")
        os.write(win.master, b"\033")
        win.expect("选择模型")
        win.expect("筛选  pair")
        win.send("")
        win.expect("选择推理强度")
        win.send("max")
        self.scope(win)
        self.feedback(win, "two · max")
        self.assertEqual(self.api.requests, [])
        win.send("first request")
        win.expect("成功")
        win.expect("picker ›")
        self.assertEqual(self.api.requests[-1][2]["reasoning"]["effort"], "xhigh")
        win.exit()
        events = self.events("picker")
        self.assertEqual(sum(e["type"] == "model_switch" for e in events), 1)
        self.cli("resume", "picker", "next request")
        self.assertEqual(self.api.requests[-1][2]["reasoning"]["effort"], "xhigh")

    def test_provider_key_is_masked_profile_scoped_and_not_saved(self):
        self.env.pop("KILNCODE_API_KEY")
        self.data["profiles"]["fast"]["base_url"] = self.env["KILNCODE_BASE_URL"] + "/other"
        self.config(self.data)
        win = self.window("signin")
        secret = "mock-temporary-session-key"
        self.key_menu(win)
        win.expect(self.env["KILNCODE_BASE_URL"] + "/v1", timeout=2)
        win.expect("KILNCODE_API_KEY")
        win.expect("输入 API 密钥")
        os.write(win.master, secret.encode() + b"\033")
        self.assertNotIn(secret, win.expect("signin ›"))
        win.send("cancelled key must not work")
        win.expect("尚未发送 · 未设置 KILNCODE_API_KEY")
        self.key_menu(win)
        win.expect("输入 API 密钥")
        os.write(win.master, b"\033[200~" + secret.encode() + b"\033[201~")
        self.assertNotIn(secret, win.expect("***"))
        win.send("")
        self.key_scope(win)
        self.assertNotIn(secret, win.expect("本次会话已设置"))
        self.assertEqual(self.api.requests, [])
        self.sequence(answer(text="reflected " + secret + " done"))
        win.send("hello")
        self.assertNotIn(secret, win.expect("done") + win.expect("signin ›"))
        path, headers, body = self.api.requests[0]
        self.assertEqual((path, headers["Authorization"], body["model"]),
                         ("/v1/responses", "Bearer " + secret, "two"))
        win.send("/model fast")
        win.expect("fast (-)")
        win.send("different route")
        win.expect("尚未发送 · 未设置 KILNCODE_API_KEY")
        self.assertEqual(len(self.api.requests), 1)
        win.exit()
        for path in self.home.rglob("*"):
            if path.is_file():
                self.assertNotIn(secret.encode(), path.read_bytes(), path)
        win = self.window("signin", resume=True)
        win.send("/model pair")
        win.expect("pair (high)")
        win.send("after restart")
        win.expect("尚未发送 · 未设置 KILNCODE_API_KEY")
        self.assertEqual(len(self.api.requests), 1)

    def test_provider_key_is_only_in_provider_and_can_upgrade_keyless_access(self):
        self.env.pop("KILNCODE_API_KEY")
        self.data["profiles"]["fast"]["auth"] = {"kind": "none"}
        self.config(self.data)
        win = self.window("nolook")
        win.send("/help")
        win.expect("nolook › /help")
        self.assertNotIn("/login", win.expect("nolook ›"))
        win.send("must stay local")
        win.expect("尚未发送 · 未设置 KILNCODE_API_KEY")
        win.send("/model fast")
        win.expect("fast (-)")
        self.key_menu(win)
        win.expect("输入 API 密钥")
        win.send("mock-upgrade")
        win.expect("密钥保存方式")
        win.send("保存到本机")
        win.expect("已保存")
        self.assertFalse(self.api.requests)
        self.cli("run", "--model", "fast", "new request")
        self.assertEqual(self.api.requests[0][1]["Authorization"], "Bearer mock-upgrade")

    def test_model_menu_explains_fixed_and_unavailable_effort(self):
        win = self.window("fixed")
        self.model_menu(win)
        win.expect("固定 high", timeout=2)
        win.expect("无推理档位", timeout=2)
        win.send("locked")
        self.scope(win)
        self.feedback(win, "one · high")
        self.assertFalse(self.api.requests)

    def test_replacing_key_uses_new_value_and_still_redacts_previous_one(self):
        win = self.window("replace")
        keys = ["mock-key-original", "mock-key-current"]
        for key in keys:
            self.key_menu(win)
            win.expect("输入 API 密钥")
            win.send(key)
            self.key_scope(win)
            win.expect("本次会话已设置")
        self.sequence(answer(text=" + ".join(keys) + " end"))
        win.send("check")
        output = win.expect(" end")
        self.assertEqual(self.api.requests[0][1]["Authorization"], "Bearer " + keys[1])
        for key in keys:
            self.assertNotIn(key, output)
            self.assertNotIn(key, json.dumps(self.events("replace")))

    def test_provider_key_previews_the_complete_destination_without_query_values(self):
        self.data["profiles"]["pair"]["auth"] = {
            "kind": "api_key", "scheme": "query", "query_param": "access_key",
            "endpoint_path": "gateway/" + "target" * 12 + "/respond"}
        self.config(self.data)
        win = self.window("endpoint")
        self.key_menu(win)
        output = win.expect("输入 API 密钥", timeout=2)
        path = "/v1/gateway/" + "target" * 12 + "/respond"
        # A long destination wraps inside the frame. Both segments must
        # remain visible in order before the password prompt.
        rendered = re.sub(r"\x1b\[[0-9;?]*[a-zA-Z]", "", output)
        rendered = re.sub(r"│?\r*\n(?:│ ?| )", "", rendered)
        self.assertIn(self.env["KILNCODE_BASE_URL"] + path, rendered)
        self.assertNotIn("access_key=", output)
        self.assertNotIn(self.env["KILNCODE_API_KEY"], output)
        self.assertFalse(self.api.requests)
        win.send("mock-query-value")
        self.key_scope(win)
        win.expect("本次会话已设置")
        win.send("first request")
        self.assertNotIn("mock-query-value", win.expect("成功"))
        self.assertEqual(self.api.requests[0][0], path + "?access_key=mock-query-value")

    def test_model_hints_use_the_configured_context_and_reasoning_budget(self):
        self.data["profiles"]["budget"]["context_limit"] = 123456
        self.config(self.data)
        win = self.window("hints")
        self.model_menu(win)
        self.assertIn("上下文 123456", win.expect("Enter 确认"))
        win.send("budget")
        win.expect("选择推理强度")
        self.assertIn("推理预算 8500", win.expect("Enter 确认"))
        win.send("deep")
        self.scope(win)
        self.feedback(win, "thinking · deep")
        win.send("/effort")
        win.expect("选择推理强度")
        win.send("off")
        self.scope(win)
        self.feedback(win, "thinking · off")
        self.assertFalse(self.api.requests)

    def test_provider_key_rechecks_selection_before_accepting_a_key(self):
        self.env.pop("KILNCODE_API_KEY")
        win = self.window("changed")
        self.key_menu(win)
        win.expect("输入 API 密钥", timeout=2)
        os.write(win.master, b"mock-")
        win.expect("*****")
        try:
            change = self.rpc("changed", "switch_model", role="commander", profile="fast")
        except AssertionError as exc:
            # A timed-out RPC may already have taken effect. Inspect local state
            # without replaying the change or printing the contents of the field.
            log = next(self.home.glob("workspaces/*/sessions/changed.jsonl"))
            meta = json.loads((log.parent.parent / "run/changed.meta.json").read_text())
            recorded = b'"model_switch"' in log.read_bytes()
            profile = meta["routing"]["commander"]["profile"]
            raise AssertionError(f"exit={win.p.poll()}, model_switch={recorded}, profile={profile}") from exc
        self.assertEqual(change["profile"], "fast")
        win.send("discard-me")
        self.assertNotIn("discard-me", win.expect("配置已变更"))
        win.send("hello")
        win.expect("尚未发送 · 未设置 KILNCODE_API_KEY")
        win.send("/model pair")
        win.expect("pair (high)")
        win.send("back on the original profile")
        win.expect("尚未发送 · 未设置 KILNCODE_API_KEY")
        self.assertFalse(self.api.requests)

    def test_executor_default_and_commander_scope_are_independent(self):
        win = self.window("roles")
        self.model_menu(win, "执行模型")
        win.send("pair")
        win.expect("选择推理强度")
        win.send("max")
        self.scope(win, default=True)
        self.feedback(win, "two · max", "执行模型", default=True)
        self.model_menu(win)
        win.send("fast")
        self.scope(win)
        self.feedback(win, "none")
        routes = self.rpc("roles")["routing"]
        self.assertEqual(routes["commander"]["profile"], "fast")
        self.assertEqual(routes["executor"]["reasoning_level"], "max")
        saved = json.loads(self.cli("models").stdout)["routing"]
        self.assertEqual((saved["executor"]["profile"], saved["executor"]["reasoning_level"]),
                         ("pair", "max"))
        self.assertEqual((saved["commander"]["profile"], saved["commander"]["reasoning_level"]),
                         ("pair", "high"))
        self.assertEqual(saved["auditor"]["profile"], "judge")
        self.assertFalse(self.api.requests)

    def test_role_startup_effort_is_distinct_from_the_model_preset_and_live_choice(self):
        self.data["roles"]["commander"]["default_reasoning"] = "max"
        self.config(self.data)
        win = self.window("defaults", "--model", "fast")
        self.model_menu(win)
        models = win.expect("Enter 确认")
        self.assertIn("启动默认", next(row for row in models.splitlines() if "pair" in row))
        self.assertIn("fast (当前)", models)
        win.send("pair")
        win.expect("选择推理强度")
        levels = win.expect("Enter 确认")
        self.assertIn("› 上限", levels)
        self.assertIn("启动默认", levels)
        self.assertIn("模型预设", levels)
        self.assertNotIn("(当前)", levels)
        win.send("")
        self.scope(win)
        self.feedback(win, "two · max")
        self.assertEqual(self.rpc("defaults")["routing"]["commander"]["reasoning_level"], "max")
        win.send("/model pair high")
        win.expect("pair (high)")
        win.send("/effort")
        win.expect("选择推理强度")
        levels = win.expect("Enter 确认")
        self.assertIn("› high (当前)", levels)
        self.assertIn("启动默认", next(row for row in levels.splitlines() if "上限" in row))
        os.write(win.master, b"\003")
        win.expect("defaults ›")
        self.assertFalse(self.api.requests)

    def test_back_to_model_keeps_focus_on_pending_choice_without_moving_current_marker(self):
        win = self.window("modelback")
        self.model_menu(win)
        os.write(win.master, b"\033[A\033[A\r")  # Unfiltered, keep both the pending and current rows visible.
        win.expect("选择推理强度")
        os.write(win.master, b"\033")
        win.expect("选择模型")
        rows = win.expect("Enter 确认")
        self.assertIn("› thinking · budget", rows)
        self.assertIn("pair (当前)", rows)
        win.send("")
        win.expect("选择推理强度 · thinking")
        os.write(win.master, b"\003")
        win.expect("modelback ›")
        self.assertEqual(self.rpc("modelback")["routing"]["commander"]["profile"], "pair")
        self.assertFalse(self.api.requests)

    def test_back_to_effort_keeps_pending_level_distinct_from_current(self):
        win = self.window("effortback")
        self.model_menu(win)
        win.send("pair")
        win.expect("选择推理强度")
        win.send("max")
        win.expect("应用范围")
        os.write(win.master, b"\033")
        win.expect("选择推理强度")
        rows = win.expect("Enter 确认")
        self.assertIn("› 上限", rows)
        self.assertIn("high (当前)", rows)
        self.assertEqual(self.rpc("effortback")["routing"]["commander"]["reasoning_level"], "high")
        win.send("")
        self.scope(win)
        self.feedback(win, "two · max")
        self.assertEqual(self.rpc("effortback")["routing"]["commander"]["reasoning_level"], "max")
        self.assertFalse(self.api.requests)

    def test_scope_allows_backtracking_before_persisting_main_selection(self):
        win = self.window("default")
        self.model_menu(win)
        win.send("pair")
        win.expect("选择推理强度")
        win.send("max")
        win.expect("应用范围")
        self.assertEqual(self.rpc("default")["routing"]["commander"]["reasoning_level"], "high")
        os.write(win.master, b"\033")
        win.expect("选择推理强度")
        win.send("max")
        self.scope(win, default=True)
        win.expect("已设为默认")
        self.assertEqual(json.loads(self.cli("models").stdout)["routing"]["commander"]["reasoning_level"],
                         "max")
        win.send("/model fast")
        win.expect("fast (-)")
        self.model_menu(win)
        win.send("pair")
        win.expect("选择推理强度")
        self.assertIn("› 上限", win.expect("Enter 确认"))
        os.write(win.master, b"\003")
        win.expect("default ›")
        self.assertFalse(self.api.requests)

    def test_human_context_units_are_consistent_in_menus_and_status(self):
        self.data["profiles"]["pair"]["context_limit"] = 1000000
        self.data["profiles"]["locked"]["context_limit"] = 128000
        self.config(self.data)
        win = self.window("units")
        self.model_menu(win)
        rows = win.expect("Enter 确认")
        self.assertIn("上下文 1M", rows)
        self.assertIn("上下文 128K", rows)
        self.assertNotIn("1000000", rows)
        os.write(win.master, b"\003")
        win.expect("units ›")
        win.send("/status")
        win.expect("/1M")
        self.assertIn("压缩阈值 80%（约 800K）", win.expect("units ›"))
        win.send("/window")
        win.expect("选择要调整的角色")
        win.send("")
        win.expect("上下文窗口 · 主力模型 · two")
        win.send("512K")
        win.expect("自动压缩比例 · 上下文 512K")
        self.assertIn("80%（约 409.6K）", win.expect("Enter 确认"))
        win.send("80%")
        preview = win.expect("应用范围")
        self.assertIn("512K", preview)
        self.assertIn("主力模型", win.expect("Enter 确认"))
        win.send("")
        win.expect("512K · 压缩阈值 80%（约 409.6K） · 仅本次会话")
        self.assertEqual(self.rpc("units")["context"]["limit"], 512000)

    def test_window_can_edit_an_inactive_model_without_switching(self):
        win = self.window("idlewindow")
        before = self.rpc("idlewindow")["routing"]
        win.send("/window")
        win.expect("选择要调整的角色")
        win.send("thinking")
        win.expect("上下文窗口 · second · thinking", 2)
        win.send("256K")
        win.expect("自动压缩比例")
        win.send("70%")
        self.scope(win, default=True)
        win.expect("已设为默认")
        self.assertEqual(self.rpc("idlewindow")["routing"], before)
        model = json.loads(self.cli("models", "-m", "thinking").stdout)["routing"]["commander"]
        self.assertEqual((model["context_limit"], model["compact_ratio"]), (256000, 0.7))
        self.assertFalse(self.api.requests)

    def test_executor_window_can_be_saved_independently_or_backed_out(self):
        win = self.window("execwin")
        win.send("/window")
        win.expect("选择要调整的角色", timeout=2)
        win.send("执行")
        win.expect("上下文窗口 · 执行模型")
        os.write(win.master, b"\033")
        win.expect("选择要调整的角色")
        self.assertIn("› 执行模型", win.expect("Esc 返回"))
        os.write(win.master, b"\003")
        win.expect("execwin ›")
        before = json.loads(self.cli("models").stdout)["routing"]
        win.send("/window executor")
        win.expect("上下文窗口 · 执行模型", timeout=2)
        win.send("1M")
        win.expect("自动压缩比例")
        win.send("90%")
        self.scope(win, default=True)
        win.expect("已设为默认")
        after = json.loads(self.cli("models").stdout)["routing"]
        self.assertEqual(before["commander"], after["commander"])
        self.assertEqual(after["executor"]["context_limit"], 1000000)
        self.assertEqual(after["executor"]["compact_ratio"], .9)
        self.assertFalse(self.api.requests)

    def test_window_confirmation_rejects_a_newly_shared_model(self):
        original = (self.home / "config.yaml").read_bytes()
        win = self.window("shared")
        win.send("/window commander")
        win.expect("上下文窗口")
        win.send("512K")
        win.expect("自动压缩比例")
        win.send("70%")
        win.expect("应用范围")
        self.rpc("shared", "switch_model", role="executor", profile="pair")
        win.send("设为默认")
        win.expect("共用状态已变更")
        self.assertEqual((self.home / "config.yaml").read_bytes(), original)
        self.assertEqual(self.rpc("shared")["context"]["limit"], 200000)
        self.assertFalse(self.api.requests)

    def test_backtracking_preserves_custom_live_window_and_pending_presets(self):
        self.data["profiles"]["pair"]["compact_ratio"] = .75
        self.config(self.data)
        win = self.window("windowback")
        win.send("/window commander")
        win.expect("上下文窗口")
        win.send("512K")
        win.expect("自动压缩比例")
        os.write(win.master, b"\033")
        win.expect("上下文窗口")
        sizes = win.expect("Enter 确认")
        self.assertIn("› 512K", sizes)
        self.assertIn("200K (当前)", sizes)
        win.send("")
        win.expect("自动压缩比例")
        win.send("90%")
        win.expect("应用范围")
        os.write(win.master, b"\033")
        win.expect("自动压缩比例")
        ratios = win.expect("Enter 确认")
        self.assertIn("› 90%（约 460.8K）", ratios)
        self.assertIn("75%（约 384K） (当前)", ratios)
        os.write(win.master, b"\003")
        win.expect("windowback ›")
        live = self.rpc("windowback")["context"]
        self.assertEqual((live["limit"], live["compact_ratio"]), (200000, .75))
        self.assertFalse(self.api.requests)

    def test_manual_context_accepts_displayed_units_and_fractional_ratios(self):
        self.data["roles"]["executor"]["default"] = "pair"
        self.config(self.data)
        win = self.window("manual")
        win.send("/window")
        win.expect("选择要调整的角色或模型")
        win.send("")
        win.expect("上下文窗口 · 主力与执行共用 · two")
        win.send("自定义")
        win.expect("输入上下文窗口")
        win.send("2M")
        win.expect("自动压缩比例 · 上下文 2M")
        win.send("自定义")
        win.expect("输入压缩比例")
        win.send("0.65")
        self.scope(win)
        win.expect("2M · 压缩阈值 65%（约 1.3M） · 仅本次会话")
        snapshot = self.rpc("manual")
        context = snapshot["context"]
        self.assertEqual((context["limit"], context["compact_ratio"]), (2000000, .65))
        self.assertEqual(snapshot["routing"]["executor"]["context_limit"], 2000000)

    def test_context_presets_and_custom_threshold_validate_and_persist(self):
        win = self.window("limits")
        win.send("/window commander")
        win.expect("上下文窗口")
        choices = win.expect("Enter 确认")
        for name in ["128K", "256K", "512K", "1M", "自定义"]:
            self.assertIn(name, choices)
        win.send("512K")
        win.expect("自动压缩比例")
        win.send("70%")
        self.scope(win)
        win.expect("压缩阈值 70%（约 358.4K） · 仅本次会话")
        self.assertEqual(self.rpc("limits")["routing"]["commander"]["context_limit"], 512000)
        self.assertEqual(json.loads(self.cli("models").stdout)["routing"]["commander"]["context_limit"],
                         200000)
        win.send("/context settings")
        win.expect("选择要调整的角色")
        win.send("主力")
        win.expect("上下文窗口")
        win.send("自定义")
        win.expect("输入上下文窗口")
        win.send("16000001")
        win.expect("请输入")
        win.send("123456")
        win.expect("自动压缩比例")
        win.send("自定义")
        win.expect("输入压缩比例")
        win.send("101%")
        win.expect("请输入")
        win.send("75%")
        self.scope(win, default=True)
        win.expect("已设为默认")
        self.assertEqual(json.loads(self.cli("models").stdout)["routing"]["commander"]["context_limit"],
                         123456)
        self.assertEqual(json.loads(self.cli("models").stdout)["routing"]["commander"]["compact_ratio"], .75)
        self.assertFalse(self.api.requests)

    def new_provider(self, win):
        win.send("/provider")
        win.expect("选择 API 提供商")
        win.send("新增")
        win.expect("选择服务预设")
        win.send("自定义服务 (OpenAI")
        win.expect("Base URL · 输入提供商地址")

    def provider_fields(self, win, secret="mock-team-secret"):
        win.send(self.env["KILNCODE_BASE_URL"] + "/team/v1")
        win.expect("输入 API 密钥")
        win.send(secret)
        output = win.expect("手动输入模型 ID")
        if secret:
            self.assertNotIn(secret, output)
        win.send("team-model")
        win.expect("选择推理强度")
        win.send("auto")
        win.expect("确认提供商")
        win.expect("Enter 确认")
        win.send("调整上下文窗口")
        self.provider_limits(win)

    def provider_limits(self, win, separate=False):
        win.expect("上下文窗口 · ")
        sizes = win.expect("Enter 确认")
        self.assertIn("主力模型 · left" if separate else "主力与执行共用", sizes)
        self.assertIn("› 200K", sizes)
        self.assertNotIn("(当前)", sizes)
        win.send("256K")
        win.expect("自动压缩比例")
        ratios = win.expect("Enter 确认")
        self.assertIn("› 80%（约 204.8K）", ratios)
        self.assertNotIn("(当前)", ratios)
        win.send("80%")
        if separate:
            win.expect("上下文窗口 · 执行模型 · right")
            os.write(win.master, b"\033")
            win.expect("自动压缩比例")
            win.send("")
            win.expect("上下文窗口 · 执行模型 · right")
            win.send("512K")
            win.expect("自动压缩比例")
            win.send("70%")
        return win.expect("确认提供商")

    def test_empty_routes_allow_offline_status_and_model_shortcuts_to_setup(self):
        (self.home / "config.yaml").write_text("{}")
        self.env.pop("KILNCODE_BASE_URL")
        self.env.pop("KILNCODE_API_KEY")
        win = self.window("empty")
        for command in ("/status", "/models", "/effort executor"):
            win.send(command)
            win.expect("empty › " + command)
            output = win.expect("empty ›")
            self.assertNotIn("kilncode:", output)
            self.assertIn("/provider", output)
        for command in ("/window", "/model", "/provider"):
            win.send(command)
            win.expect("选择服务预设")
            os.write(win.master, b"\003")
            win.expect("empty ›")
        self.assertEqual(self.rpc("empty")["routing"], {})
        self.assertFalse(self.api.requests)

    def test_provider_progress_follows_the_user_on_back_and_cancel(self):
        (self.home / "config.yaml").write_text("{}")
        win = self.window("guide")
        win.send("")
        win.expect("1/5 连接服务", timeout=2)
        win.expect("选择服务预设")
        win.send("自定义服务 (OpenAI")
        win.expect("Base URL")
        win.send(self.env["KILNCODE_BASE_URL"])
        win.expect("输入 API 密钥")
        os.write(win.master, b"\033")
        win.expect("Base URL")
        os.write(win.master, b"\033")
        win.expect("选择服务预设")
        os.write(win.master, b"\033")
        win.expect("guide ›")
        self.assertFalse(self.api.requests)
        self.assertEqual((self.home / "config.yaml").read_text(), "{}")

    def test_first_run_discovers_models_and_saves_two_independent_roles(self):
        url = self.env.pop("KILNCODE_BASE_URL") + "/v1"
        self.env.pop("KILNCODE_API_KEY")
        (self.home / "config.yaml").write_text("{}")
        self.api.get_respond = lambda *_: (200, {"data": [{"id": "left"}, {"id": "right"}]})
        win = self.window("fresh")
        win.send("")
        win.expect("选择服务预设")
        win.send("自定义服务 (OpenAI")
        win.expect("Base URL · 输入提供商地址")
        win.send(url)
        win.expect("输入 API 密钥")
        key = "mock-discovery-key"
        win.send(key)
        page = win.expect("选择模型")
        self.assertNotIn(key, page)
        self.assertIn("2/5 主力模型", page)
        self.assertEqual(len(self.api.requests), 1)
        path, headers, body = self.api.requests[0]
        self.assertEqual((path, headers.get("Authorization"), body), ("/v1/models", "Bearer " + key, None))
        self.assertIn("› left", win.expect("Enter 确认"))
        win.send("")
        win.expect("选择推理强度")
        win.send("high")
        win.expect("确认提供商")
        win.send("单独配置执行模型")
        win.expect("3/5 执行模型")
        win.expect("选择模型")
        self.assertIn("› left", win.expect("Enter 确认"))
        win.send("right")
        win.expect("选择推理强度")
        win.send("low")
        win.expect("确认提供商")
        win.send("调整上下文窗口")
        win.expect("4/5 上下文")
        summary = self.provider_limits(win, separate=True)
        self.assertIn("512K · 压缩阈值 70%（约 358.4K）", summary)
        self.assertIn("5/5 核对保存", summary)
        self.assertIn("256K · 压缩阈值 80%（约 204.8K）", summary)
        self.assertNotIn("256000", summary)
        file = self.home / "config.yaml"
        self.assertNotIn(key, file.read_text())
        win.send("")
        win.expect("已保存")
        outcome = win.expect("fresh ›")
        self.assertIn("主力 left · high", outcome)
        self.assertIn("执行 right · low", outcome)
        self.assertIn("已设为默认", outcome)
        self.assertEqual(file.stat().st_mode & 0o777, 0o600)
        self.assertIn(key, file.read_text())
        for routes in [self.rpc("fresh")["routing"], json.loads(self.cli("models").stdout)["routing"]]:
            for role, window, ratio in [("commander", 256000, 0.8), ("executor", 512000, 0.7)]:
                self.assertEqual((routes[role]["context_limit"], routes[role]["compact_ratio"]), (window, ratio))
            for role, model, level in [("commander", "left", "high"), ("executor", "right", "low")]:
                self.assertEqual((routes[role]["model"], routes[role]["reasoning_level"]), (model, level))
        win.send("first request")
        win.expect("成功")
        win.expect("fresh ›")
        self.assertEqual(len(self.api.requests), 2)
        self.assertEqual(self.api.requests[-1][2]["reasoning"]["effort"], "high")
        self.assertNotIn(key, json.dumps(self.events("fresh")))
        win.send("/provider")
        win.expect("选择 API 提供商")
        providers = win.expect("Enter 确认")
        self.assertIn(url, providers)
        self.assertNotIn(key, providers)
        win.send("")
        win.expect("选择模型")
        choices = win.expect("Enter 确认")
        self.assertIn("left", choices)
        self.assertIn("right", choices)
        win.send("right")
        win.expect("选择推理强度")
        win.send("medium")
        self.scope(win)
        self.feedback(win, "right · medium")
        win.expect("fresh ›")
        win.send("second request")
        win.expect("成功")
        self.assertEqual(self.api.requests[-1][2]["model"], "right")
        self.assertEqual(self.api.requests[-1][2]["reasoning"]["effort"], "medium")
        self.assertEqual(self.api.requests[-1][1]["Authorization"], "Bearer " + key)
        self.assertEqual(self.rpc("fresh")["routing"]["executor"]["reasoning_level"], "low")
        self.assertEqual(self.rpc("fresh")["routing"]["auditor"]["model"], "right")

    def test_invalid_provider_fields_can_be_corrected_without_an_early_request(self):
        win = self.window("badfields")
        self.new_provider(win)
        win.send(self.env["KILNCODE_BASE_URL"] + "/v1")
        win.expect("输入 API 密钥")
        win.send("abc")
        self.assertNotIn("abc", win.expect("API 密钥至少 4 位"))
        win.expect("输入 API 密钥")
        self.assertFalse(self.api.requests)
        win.send("mock-valid")
        win.expect("手动输入模型 ID")
        win.send("x" * 513)
        win.expect("无效的模型 ID")
        win.expect("手动输入模型 ID")
        win.send("manual")
        win.expect("选择推理强度")
        os.write(win.master, b"\003")
        win.expect("badfields ›")
        self.assertEqual(len(self.api.requests), 1)
        self.assertNotIn("mock-valid", (self.home / "config.yaml").read_text())

    def test_discovery_rejected_key_is_correctable_without_storing_or_printing_it(self):
        secret = "mock-wrong-key"
        self.api.get_respond = lambda *_: (401, {"error": secret})
        win = self.window("retry")
        self.new_provider(win)
        win.send(self.env["KILNCODE_BASE_URL"] + "/v1")
        win.expect("输入 API 密钥")
        win.send(secret)
        self.assertNotIn(secret, win.expect("重新输入密钥"))
        win.send("")
        win.expect("输入 API 密钥")
        self.api.get_respond = lambda *_: (200, {"data": [{"id": "recovered"}]})
        win.send("mock-correct-key")
        self.assertNotIn(secret, win.expect("recovered"))
        os.write(win.master, b"\003")
        win.expect("retry ›")
        self.assertEqual([r[1].get("Authorization") for r in self.api.requests],
                         ["Bearer " + secret, "Bearer mock-correct-key"])
        for path in self.home.rglob("*"):
            if path.is_file():
                self.assertNotIn(secret.encode(), path.read_bytes(), path)

    def test_discovery_fallback_switches_immediately_and_preserves_previous_defaults(self):
        win = self.window("install")
        self.new_provider(win)
        self.provider_fields(win)
        win.send("仅本次密钥")
        win.expect("已保存")
        self.assertEqual([r[0] for r in self.api.requests], ["/team/v1/models"])
        routes = self.rpc("install")["routing"]
        self.assertEqual([routes[r]["model"] for r in ("commander", "executor", "auditor")],
                         ["team-model", "team-model", "auditor"])
        self.assertEqual(routes["commander"]["context_limit"], 256000)
        win.send("hello")
        win.expect("成功")
        path, headers, body = self.api.requests[-1]
        self.assertEqual((path, headers["Authorization"], body["model"]),
                         ("/team/v1/responses", "Bearer mock-team-secret", "team-model"))
        self.assertNotIn("reasoning", body)
        self.assertNotIn("mock-team-secret", (self.home / "config.yaml").read_text())
        self.assertEqual(json.loads(self.cli("models").stdout)["routing"]["commander"]["profile"], "pair")

    def test_hot_add_respects_explicit_workspace_candidate_lists(self):
        self.config({"roles": {"commander": self.data["roles"]["commander"],
                               "executor": {"candidates": ["fast"]}}}, local=True)
        win = self.window("limited")
        self.new_provider(win)
        self.provider_fields(win)
        win.send("")
        win.expect("当前项目")
        snapshot = self.rpc("limited")
        self.assertEqual([snapshot["routing"][r]["profile"] for r in ("commander", "executor", "auditor")],
                         ["pair", "fast", "judge"])
        for role in ("commander", "executor"):
            self.assertNotIn("team-model", [entry["model"] for entry in snapshot["candidates"][role]])
        self.assertEqual([r[0] for r in self.api.requests], ["/team/v1/models"])

    def test_provider_retries_bad_url_and_tab_restores_previous_nonsecret_fields(self):
        win = self.window("tabs")
        self.new_provider(win)
        win.send("http://example.com")
        win.expect("请用 HTTPS")
        win.expect("Base URL · 输入提供商地址")
        url = self.env["KILNCODE_BASE_URL"]
        os.write(win.master, url.encode() + b"\t")
        win.expect("输入 API 密钥")
        os.write(win.master, b"\033[Z")
        win.expect("Base URL · 输入提供商地址")
        win.expect("› " + url)
        os.write(win.master, b"\t")
        win.expect("输入 API 密钥")
        os.write(win.master, b"\003")
        win.expect("tabs ›")
        self.assertFalse(self.api.requests)

    def test_provider_cancel_and_protocol_selection_with_optional_key(self):
        win = self.window("create")
        file = self.home / "config.yaml"
        original = file.read_bytes()
        self.new_provider(win)
        self.provider_fields(win, secret="")
        os.write(win.master, b"\033")
        win.expect("选择推理强度")
        os.write(win.master, b"\003")
        win.expect("create ›")
        self.assertEqual(file.read_bytes(), original)
        self.new_provider(win)
        self.provider_fields(win, secret="")
        win.send("切换协议")
        win.expect("选择 API 协议")
        win.send("messages")
        win.expect("确认提供商")
        self.assertEqual(file.read_bytes(), original)
        win.send("保存并使用")
        win.expect("已保存")
        self.sequence({"type": "message", "content": [{"type": "text", "text": "ok"}],
                       "stop_reason": "end_turn", "usage": {"input_tokens": 1, "output_tokens": 1}})
        win.send("anonymous")
        win.expect("ok")
        win.expect("create ›")
        path, headers, body = self.api.requests[-1]
        self.assertEqual((path, body["model"]), ("/team/v1/messages", "team-model"))
        self.assertNotIn("Authorization", headers)
        self.assertNotIn("x-api-key", headers)

    def test_picker_names_fit_an_80_column_terminal(self):
        win = self.window("column")
        self.model_menu(win)
        rows = win.expect("Enter 确认")
        self.assertIn("Responses", rows)
        self.assertIn("Messages", rows)
        self.assertNotIn("…", rows)

    def test_external_route_change_during_picker_cannot_be_overwritten(self):
        win = self.window("remotechange")
        self.model_menu(win)
        win.send("pair")
        win.expect("选择推理强度")
        self.rpc("remotechange", "switch_model", role="commander", profile="fast")
        win.send("max")
        before = win.expect("选择期间模型或推理强度已变更")
        self.assertNotIn("commander  fast", before)
        self.assertEqual(self.rpc("remotechange")["routing"]["commander"]["profile"], "fast")
        self.assertEqual(self.api.requests, [])

    def test_direct_commands_no_requests_and_fixed_or_empty_levels(self):
        win = self.window("menu")
        for cmd, expected in [("/use commander pair high", "pair (high)"),
                              ("/effort max", "pair (max)"), ("/model one", "locked (high)"),
                              ("/provider second", "fast (-)"), ("/model pair high", "pair (high)")]:
            win.send(cmd)
            win.expect(expected, timeout=2)
        win.send("/effort")
        win.expect("选择推理强度")
        win.send("\033[B")
        self.scope(win)
        self.feedback(win, "two · max")
        self.assertEqual(self.rpc("menu")["routing"]["executor"]["profile"], "fast")
        self.assertEqual(self.api.requests, [])


if __name__ == "__main__":
    unittest.main()
