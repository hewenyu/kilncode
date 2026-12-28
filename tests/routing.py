"""The CLI and interactive routing share a validated profile selection."""
import json
import os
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
            self.cli("--name", "route" + str(i), *flags, "demo")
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
                self.assertIn(message, self.cli(*args, "demo", code=1).stderr)
        self.assertEqual(self.api.requests, [])
        self.cli("-m", "two", "--provider", "second", "demo")
        self.assertNotIn("reasoning", self.api.requests[-1][2])

    @staticmethod
    def model_menu(win, role="主力模型"):
        win.send("/model")
        win.expect("选择角色")
        win.send(role)
        win.expect("选择模型")

    @staticmethod
    def scope(win, default=False):
        win.expect("应用范围")
        win.expect("Enter 确认")
        win.send("设为默认" if default else "")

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
        win.send("pair")
        win.expect("选择推理强度")
        win.send("max")
        self.scope(win)
        win.expect("pair (max)")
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
        self.cli("--model", "fast", "new request")
        self.assertEqual(self.api.requests[0][1]["Authorization"], "Bearer mock-upgrade")

    def test_model_menu_explains_fixed_and_unavailable_effort(self):
        win = self.window("fixed")
        self.model_menu(win)
        win.expect("固定 high", timeout=2)
        win.expect("无推理档位", timeout=2)
        win.send("locked")
        self.scope(win)
        win.expect("locked (high)")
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
        self.assertIn(self.env["KILNCODE_BASE_URL"] + path, output)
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
        win.expect("budget (deep)")
        win.expect("仅本次会话")
        win.send("/effort")
        win.expect("选择推理强度")
        win.send("off")
        self.scope(win)
        win.expect("budget (off)")
        win.expect("仅本次会话")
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
        win.expect("已设为默认")
        self.model_menu(win)
        win.send("fast")
        self.scope(win)
        win.expect("fast (-)")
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
        win.expect("units ›")
        win.send("/window")
        win.expect("上下文窗口")
        win.send("512K")
        win.expect("自动压缩比例 · 上下文 512K")
        win.send("80%")
        win.expect("应用范围")
        self.assertIn("512K", win.expect("Enter 确认"))
        win.send("")
        win.expect("512K · 压缩 80% · 仅本次会话")
        self.assertEqual(self.rpc("units")["context"]["limit"], 512000)

    def test_manual_context_accepts_displayed_units_and_fractional_ratios(self):
        win = self.window("manual")
        win.send("/window")
        win.expect("上下文窗口")
        win.send("自定义")
        win.expect("输入上下文窗口")
        win.send("2M")
        win.expect("自动压缩比例 · 上下文 2M")
        win.send("自定义")
        win.expect("输入压缩比例")
        win.send("0.65")
        self.scope(win)
        win.expect("2M · 压缩 65% · 仅本次会话")
        context = self.rpc("manual")["context"]
        self.assertEqual((context["limit"], context["compact_ratio"]), (2000000, .65))

    def test_context_presets_and_custom_threshold_validate_and_persist(self):
        win = self.window("limits")
        win.send("/window")
        win.expect("上下文窗口")
        choices = win.expect("Enter 确认")
        for name in ["128K", "256K", "512K", "1M", "自定义"]:
            self.assertIn(name, choices)
        win.send("512K")
        win.expect("自动压缩比例")
        win.send("70%")
        self.scope(win)
        win.expect("压缩 70% · 仅本次会话")
        self.assertEqual(self.rpc("limits")["routing"]["commander"]["context_limit"], 512000)
        self.assertEqual(json.loads(self.cli("models").stdout)["routing"]["commander"]["context_limit"],
                         200000)
        win.send("/context settings")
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
        win.expect("执行模型")
        win.send("")
        self.provider_limits(win)

    @staticmethod
    def provider_limits(win):
        win.expect("上下文窗口")
        win.send("256K")
        win.expect("自动压缩比例")
        win.send("80%")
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
            win.expect("Base URL · 输入提供商地址")
            os.write(win.master, b"\003")
            win.expect("empty ›")
        self.assertEqual(self.rpc("empty")["routing"], {})
        self.assertFalse(self.api.requests)

    def test_first_run_discovers_models_and_saves_two_independent_roles(self):
        url = self.env.pop("KILNCODE_BASE_URL") + "/v1"
        self.env.pop("KILNCODE_API_KEY")
        (self.home / "config.yaml").write_text("{}")
        self.api.get_respond = lambda *_: (200, {"data": [{"id": "left"}, {"id": "right"}]})
        win = self.window("fresh")
        win.send("")
        win.expect("Base URL · 输入提供商地址")
        win.send(url)
        win.expect("输入 API 密钥")
        key = "mock-discovery-key"
        win.send(key)
        self.assertNotIn(key, win.expect("选择模型"))
        self.assertEqual(len(self.api.requests), 1)
        path, headers, body = self.api.requests[0]
        self.assertEqual((path, headers.get("Authorization"), body), ("/v1/models", "Bearer " + key, None))
        self.assertIn("› left", win.expect("Enter 确认"))
        win.send("")
        win.expect("选择推理强度")
        win.send("high")
        win.expect("执行模型")
        win.send("单独选择")
        win.expect("选择模型")
        self.assertIn("› left", win.expect("Enter 确认"))
        win.send("right")
        win.expect("选择推理强度")
        win.send("low")
        summary = self.provider_limits(win)
        self.assertIn("256K", summary)
        self.assertNotIn("256000", summary)
        file = self.home / "config.yaml"
        self.assertNotIn(key, file.read_text())
        win.send("")
        win.expect("已保存")
        self.assertEqual(file.stat().st_mode & 0o777, 0o600)
        self.assertIn(key, file.read_text())
        for routes in [self.rpc("fresh")["routing"], json.loads(self.cli("models").stdout)["routing"]]:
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
        win.expect("仅本次会话")
        win.expect("fresh ›")
        win.send("second request")
        win.expect("成功")
        self.assertEqual(self.api.requests[-1][2]["model"], "right")
        self.assertEqual(self.api.requests[-1][2]["reasoning"]["effort"], "medium")
        self.assertEqual(self.api.requests[-1][1]["Authorization"], "Bearer " + key)
        self.assertEqual(self.rpc("fresh")["routing"]["executor"]["reasoning_level"], "low")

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
        win.expect("自动压缩比例")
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
        for cmd, expected in [("/effort max", "pair (max)"), ("/model one", "locked (high)"),
                              ("/provider second", "fast (-)"), ("/model pair high", "pair (high)")]:
            win.send(cmd)
            win.expect(expected, timeout=2)
        win.send("/effort")
        win.expect("选择推理强度")
        win.send("\033[B")
        self.scope(win)
        win.expect("pair (max)")
        self.assertEqual(self.rpc("menu")["routing"]["executor"]["profile"], "fast")
        self.assertEqual(self.api.requests, [])


if __name__ == "__main__":
    unittest.main()
