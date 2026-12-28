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
        win.expect("pair (max)")
        self.assertEqual(self.api.requests, [])
        win.send("first request")
        win.expect("成功")
        self.assertEqual(self.api.requests[-1][2]["reasoning"]["effort"], "xhigh")
        win.exit()
        events = self.events("picker")
        self.assertEqual(sum(e["type"] == "model_switch" for e in events), 1)
        self.cli("resume", "picker", "next request")
        self.assertEqual(self.api.requests[-1][2]["reasoning"]["effort"], "xhigh")

    def test_login_is_masked_profile_scoped_and_not_saved(self):
        self.env.pop("KILNCODE_API_KEY")
        self.data["profiles"]["fast"]["base_url"] = self.env["KILNCODE_BASE_URL"] + "/other"
        self.config(self.data)
        win = self.window("signin")
        secret = "mock-temporary-session-key"
        win.send("/login")
        win.expect(self.env["KILNCODE_BASE_URL"] + "/v1", timeout=2)
        win.expect("KILNCODE_API_KEY")
        win.expect("输入 API 密钥")
        os.write(win.master, secret.encode() + b"\033")
        self.assertNotIn(secret, win.expect("signin ›"))
        win.send("cancelled key must not work")
        win.expect("尚未发送 · 未设置 KILNCODE_API_KEY")
        win.send("/login")
        win.expect("输入 API 密钥")
        os.write(win.master, b"\033[200~" + secret.encode() + b"\033[201~")
        self.assertNotIn(secret, win.expect("***"))
        win.send("")
        self.assertNotIn(secret, win.expect("本次会话已设置"))
        self.assertEqual(self.api.requests, [])
        self.sequence(answer(text="reflected " + secret + " done"))
        win.send("hello")
        self.assertNotIn(secret, win.expect("done"))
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

    def test_login_rejects_arguments_and_anonymous_routes(self):
        self.env.pop("KILNCODE_API_KEY")
        self.data["profiles"]["fast"]["auth"] = {"kind": "none"}
        self.config(self.data)
        win = self.window("nolook")
        win.send("/login mock-misplaced-credential")
        output = win.expect("请单独输入 /login", timeout=2)
        self.assertNotIn("mock-misplaced-credential", output)
        win.send("must stay local")
        win.expect("尚未发送 · 未设置 KILNCODE_API_KEY")
        win.send("/model fast")
        win.expect("fast (-)")
        win.send("/login")
        win.expect("不使用 API 密钥")
        self.assertFalse(self.api.requests)

    def test_model_menu_explains_fixed_and_unavailable_effort(self):
        win = self.window("fixed")
        win.send("/model")
        win.expect("选择模型")
        win.expect("固定 high", timeout=2)
        win.expect("无推理档位", timeout=2)
        win.send("locked")
        win.expect("locked (high)")
        self.assertFalse(self.api.requests)

    def test_replacing_key_uses_new_value_and_still_redacts_previous_one(self):
        win = self.window("replace")
        keys = ["mock-key-original", "mock-key-current"]
        for key in keys:
            win.send("/login")
            win.expect("输入 API 密钥")
            win.send(key)
            win.expect("本次会话已设置")
        self.sequence(answer(text=" + ".join(keys) + " end"))
        win.send("check")
        output = win.expect(" end")
        self.assertEqual(self.api.requests[0][1]["Authorization"], "Bearer " + keys[1])
        for key in keys:
            self.assertNotIn(key, output)
            self.assertNotIn(key, json.dumps(self.events("replace")))

    def test_login_previews_the_complete_destination_without_query_values(self):
        self.data["profiles"]["pair"]["auth"] = {
            "kind": "api_key", "scheme": "query", "query_param": "access_key",
            "endpoint_path": "gateway/" + "target" * 12 + "/respond"}
        self.config(self.data)
        win = self.window("endpoint")
        win.send("/login")
        output = win.expect("输入 API 密钥", timeout=2)
        path = "/v1/gateway/" + "target" * 12 + "/respond"
        self.assertIn(self.env["KILNCODE_BASE_URL"] + path, output)
        self.assertNotIn("access_key=", output)
        self.assertNotIn(self.env["KILNCODE_API_KEY"], output)
        self.assertFalse(self.api.requests)
        win.send("mock-query-value")
        win.expect("本次会话已设置")
        win.send("first request")
        self.assertNotIn("mock-query-value", win.expect("成功"))
        self.assertEqual(self.api.requests[0][0], path + "?access_key=mock-query-value")

    def test_builtin_picker_keeps_model_and_effort_labels_concise(self):
        self.config({})
        win = self.window("builtin")
        win.send("/model")
        win.expect("选择模型")
        rows = win.expect("Enter 确认")
        self.assertEqual(rows.count("flash-messages"), 1)
        self.assertIn("上下文 200000", rows)
        win.send("")
        win.expect("选择推理强度")
        rows = win.expect("Enter 确认")
        self.assertIn("深入推理", rows)
        self.assertNotIn("High · high", rows)
        win.send("max")
        win.expect("flash (max)")
        self.assertFalse(self.api.requests)

    def test_model_hints_use_the_configured_context_and_reasoning_budget(self):
        self.data["profiles"]["budget"]["context_limit"] = 123456
        self.config(self.data)
        win = self.window("hints")
        win.send("/model")
        win.expect("选择模型")
        self.assertIn("上下文 123456", win.expect("Enter 确认"))
        win.send("budget")
        win.expect("选择推理强度")
        self.assertIn("推理预算 8500", win.expect("Enter 确认"))
        win.send("deep")
        win.expect("budget (deep)")
        win.expect("仅本次会话")
        win.send("/effort")
        win.expect("选择推理强度")
        win.send("off")
        win.expect("budget (off)")
        win.expect("仅本次会话")
        self.assertFalse(self.api.requests)

    def test_wizard_applies_corrections_before_writing(self):
        win = self.window("review")
        self.wizard(win)
        win.send("返回修改")
        win.expect("1/6  提供商名称", timeout=2)
        win.send("")
        win.expect("2/6  API 地址")
        win.expect("Esc 返回")
        win.send("\025http://example.com")
        win.expect("请用 HTTPS")
        win.expect("2/6  API 地址")
        win.send("\025" + self.env["KILNCODE_BASE_URL"] + "/revised")
        win.expect("3/6  模型 ID")
        win.send("")
        win.expect("4/6  密钥环境变量名")
        win.send("")
        win.expect("5/6  选择 API 协议")
        win.send("")
        win.expect("6/6  保存到全局配置")
        win.send("保存")
        win.expect("--provider office")
        profile = json.loads((self.home / "config.json").read_text())["profiles"]["office"]
        self.assertEqual(profile["base_url"], self.env["KILNCODE_BASE_URL"] + "/revised")
        self.assertEqual(profile["model"], "team-model")
        self.assertFalse(self.api.requests)

    def test_login_rechecks_selection_before_accepting_a_key(self):
        self.env.pop("KILNCODE_API_KEY")
        win = self.window("changed")
        win.send("/login")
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

    def wizard(self, win, name="office"):
        win.send("/provider")
        win.expect("选择 API 提供商")
        win.send("新增")
        for prompt, value in [("提供商名称", name),
                              ("API 地址", self.env["KILNCODE_BASE_URL"] + "/team/v1"),
                              ("模型 ID", "team-model"),
                              ("密钥环境变量名", "MOCK_OFFICE_KEY")]:
            win.expect(prompt)
            win.send(value)
        win.expect("选择 API 协议")
        win.send("responses")
        win.expect("保存到全局配置")

    def test_save_and_use_provider_without_restarting_or_changing_defaults(self):
        self.env["MOCK_OFFICE_KEY"] = "mock-office-key"
        win = self.window("install")
        self.wizard(win)
        win.send("保存并使用")
        win.expect("office (-)", timeout=2)
        self.assertFalse(self.api.requests)
        routes = self.rpc("install")["routing"]
        self.assertEqual([routes[r]["profile"] for r in ("commander", "executor", "auditor")],
                         ["office", "fast", "judge"])
        win.send("hello")
        win.expect("成功")
        path, headers, body = self.api.requests[0]
        self.assertEqual((path, headers["Authorization"], body["model"]),
                         ("/team/v1/responses", "Bearer mock-office-key", "team-model"))
        config = (self.home / "config.json").read_text()
        self.assertNotIn("mock-office-key", config)
        self.assertEqual(json.loads(config)["roles"]["commander"]["default"], "pair")

    def test_save_only_makes_provider_selectable_and_missing_key_offers_login(self):
        self.env.pop("MOCK_OFFICE_KEY", None)
        win = self.window("optional")
        self.wizard(win)
        win.send("保存")
        win.expect("--provider office")
        snapshot = self.rpc("optional")
        self.assertEqual(snapshot["routing"]["commander"]["profile"], "pair")
        self.assertIn("office", [entry["profile"] for entry in snapshot["candidates"]["commander"]])
        win.send("/provider office")
        win.expect("office (-)", timeout=2)
        win.expect("/login")
        self.assertFalse(self.api.requests)
        win.send("/login")
        win.expect("输入 API 密钥")
        win.send("mock-new-key")
        win.expect("本次会话已设置")
        win.send("hello")
        win.expect("成功")
        self.assertEqual(self.api.requests[0][1]["Authorization"], "Bearer mock-new-key")

    def test_hot_add_respects_explicit_workspace_candidate_lists(self):
        # Even a project list identical to the initial global one must stay pinned.
        self.config({"roles": {"commander": self.data["roles"]["commander"],
                               "executor": {"candidates": ["fast"]}}}, local=True)
        win = self.window("limited")
        self.wizard(win)
        win.send("保存")
        win.expect("当前项目", timeout=2)
        win.send("/provider office")
        win.expect("no matching provider")
        win.send("/use executor office")
        win.expect("outside the executor")
        routes = self.rpc("limited")["routing"]
        self.assertEqual([routes[r]["profile"] for r in ("commander", "executor", "auditor")],
                         ["pair", "fast", "judge"])
        self.assertFalse(self.api.requests)

    def test_wizard_esc_returns_to_previous_field_with_value(self):
        win = self.window("correct")
        win.send("/provider")
        win.expect("选择 API 提供商")
        win.send("新增")
        win.expect("提供商名称")
        win.send("office")
        win.expect("API 地址")
        os.write(win.master, b"\033")
        win.expect("提供商名称", timeout=2)
        win.expect("office", timeout=2)
        os.write(win.master, b"\003")
        win.expect("correct ›")
        self.assertNotIn("office", (self.home / "config.json").read_text())
        self.assertFalse(self.api.requests)

    def test_empty_provider_field_keeps_form_and_previous_answers(self):
        win = self.window("required")
        win.send("/provider")
        win.expect("新增 API 提供商")
        win.send("新增")
        for title, value in [("提供商名称", "localteam"),
                             ("API 地址", self.env["KILNCODE_BASE_URL"]),
                             ("模型 ID", "localmodel")]:
            win.expect(title)
            win.send(value)
        win.expect("4/6  密钥环境变量名")
        win.send("   ")
        win.expect("此项必填", timeout=2)
        win.send("LOCALTEAM_KEY")
        preview = win.expect("5/6  选择 API 协议")
        self.assertIn("localteam", preview)
        self.assertIn("localmodel", preview)
        win.send("")
        win.expect("6/6  保存到全局配置")
        win.send("取消")
        win.expect("required ›")
        self.assertFalse(self.api.requests)
        self.assertNotIn("localteam", (self.home / "config.json").read_text())

    def test_provider_tab_advances_and_shift_tab_restores_fields(self):
        win = self.window("tabs")
        win.send("/provider")
        win.expect("新增 API 提供商")
        win.send("新增")
        win.expect("1/6  提供商名称")
        os.write(win.master, b"localteam\t")
        win.expect("2/6  API 地址", timeout=2)
        os.write(win.master, b"\033[Z")
        win.expect("1/6  提供商名称")
        win.expect("› localteam")
        os.write(win.master, b"\t")
        win.expect("2/6  API 地址")
        os.write(win.master, b"\003")
        win.expect("tabs ›")
        self.assertFalse(self.api.requests)

    def test_builtin_picker_names_fit_an_80_column_terminal(self):
        self.config({})
        win = self.window("column")
        for command, title in (("/model", "选择模型"), ("/provider", "选择 API 提供商")):
            win.send(command)
            win.expect(title)
            rows = win.expect("Enter 确认")
            self.assertIn("Responses", rows)
            self.assertIn("Messages", rows)
            self.assertNotIn("…", rows)
            os.write(win.master, b"\003")
            win.expect("column ›")

    def test_wizard_cancel_and_confirm_only_write_global_profile(self):
        win = self.window("create")
        file = self.home / "config.json"
        original = file.read_bytes()
        for confirm in (False, True):
            win.send("/provider")
            win.expect("选择 API 提供商")
            win.expect("新增 API 提供商", timeout=2)
            win.send("新增")
            for prompt, value in [("提供商名称", "inhouse"),
                                  ("API 地址", self.env["KILNCODE_BASE_URL"]),
                                  ("模型 ID", "team-model"),
                                  ("密钥环境变量名", "TEAM_KEY")]:
                win.expect(prompt)
                win.send(value)
            win.expect("选择 API 协议")
            win.send("messages")
            recap = win.expect("保存到全局配置")
            self.assertIn("变量  TEAM_KEY", recap)
            self.assertIn("模型  team-model", recap)
            self.assertEqual(file.read_bytes(), original)
            if not confirm:
                os.write(win.master, b"\033")
                win.expect("5/6  选择 API 协议", timeout=2)
                win.expect("› Anthropic Messages")
                os.write(win.master, b"\003")
                win.expect("create ›")
                self.assertEqual(file.read_bytes(), original)
        win.send("保存")
        win.expect("--provider inhouse")
        profile = json.loads(file.read_text())["profiles"]["inhouse"]
        self.assertEqual(profile["api_key_env"], "TEAM_KEY")
        self.assertEqual(profile["protocol"], "anthropic_messages")
        self.assertEqual(self.rpc("create")["routing"]["commander"]["profile"], "pair")
        self.assertEqual(self.api.requests, [])
        self.sequence({"type": "message", "content": [{"type": "text", "text": "ok"}],
                       "stop_reason": "end_turn", "usage": {"input_tokens": 1, "output_tokens": 1}})
        self.cli("--provider", "inhouse", "test", env={"TEAM_KEY": "mock-team-key"})
        self.assertEqual(self.api.requests[-1][2]["model"], "team-model")

    def test_external_route_change_during_picker_cannot_be_overwritten(self):
        win = self.window("remotechange")
        win.send("/model")
        win.expect("选择模型")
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
        win.expect("pair (max)")
        self.assertEqual(self.rpc("menu")["routing"]["executor"]["profile"], "fast")
        self.assertEqual(self.api.requests, [])


if __name__ == "__main__":
    unittest.main()
