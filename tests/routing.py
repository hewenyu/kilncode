"""The CLI and interactive routing share a validated profile selection."""
import json
import os
import unittest

from support import CLI, profiles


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
            win.expect("保存到全局配置")
            self.assertEqual(file.read_bytes(), original)
            if not confirm:
                os.write(win.master, b"\033")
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
