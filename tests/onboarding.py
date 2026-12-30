"""Check first-launch state, user-edited YAML, terminal usage and detached turns."""
import json
import os
import threading
import unittest

from support import CLI, KEY, Window, answer, anthropic


class FirstRun(CLI):
    def setUp(self):
        super().setUp()
        self.file = self.home / "config.yaml"
        self.file.unlink(missing_ok=True)
        self.url = self.env.pop("KILNCODE_BASE_URL")
        self.env.pop("KILNCODE_API_KEY")

    def test_no_routes_even_with_an_old_config_and_environment(self):
        legacy = self.home / "config.json"
        legacy.write_text('{"profiles":{"bad":"legacy"}}')
        before = legacy.read_bytes()
        empty = json.loads(self.cli("models", env={"KILNCODE_API_KEY": KEY}).stdout)
        self.assertEqual(empty, {"routing": {}, "candidates": {"commander": [], "executor": []}})
        self.assertIn("/provider", self.cli("run", "hello", code=1).stderr)
        self.assertFalse(self.file.exists())
        self.assertEqual(legacy.read_bytes(), before)
        self.assertFalse(self.api.requests)

    def test_edit_yaml_without_repeating_credentials(self):
        self.file.write_text(f"""# a private gateway
providers:
  local:
    base_url: {self.url}/v1
    api_key: "{KEY}"
    protocol: responses
profiles:
  main:
    provider: local
    model: 'foo/base'
    context_limit: 512000
    compact_ratio: 0.7
  worker:
    provider: local
    model: "123"
roles:
  commander:
    default: main
    default_reasoning: high
  executor:
    default: worker
    default_reasoning: low
""")
        models = json.loads(self.cli("models").stdout)["routing"]
        self.assertEqual(models["executor"]["model"], "123")
        self.assertEqual(models["commander"]["context_limit"], 512000)
        self.assertEqual(models["commander"]["compact_ratio"], 0.7)
        self.cli("run", "hello")
        self.assertEqual(len(self.api.requests), 1)
        path, headers, body = self.api.requests[0]
        self.assertEqual(path, "/v1/responses")
        self.assertEqual(headers["Authorization"], "Bearer " + KEY)
        self.assertEqual(body["model"], "foo/base")
        self.assertEqual(body["reasoning"]["effort"], "high")
        self.assertNotIn(KEY, str(self.events()))

    def test_invalid_yaml_is_not_used_or_overwritten(self):
        for bad in ("profiles: [", "roles: {}\nroles: {}", "---\n{}\n---\n{}",
                    "a: &loop [*loop]", "providers: []"):
            with self.subTest(bad=bad):
                self.file.write_text(bad)
                self.cli("models", code=1)
                self.assertEqual(self.file.read_text(), bad)

    def test_project_cannot_retarget_a_saved_key_even_after_trust(self):
        self.file.write_text(f"""trusted_workspaces: [{json.dumps(str(self.root.resolve()))}]
providers:
  lab: {{base_url: "{self.url}/v1", api_key: "{KEY}"}}
profiles:
  lab: {{provider: lab, model: example}}
roles:
  commander: {{default: lab}}
  executor: {{default: lab}}
""")
        self.config({"profiles": {"lab": {"base_url": self.url + "/other"}}}, local=True)
        self.assertIn("base_url", self.cli("models", code=1).stderr)
        self.assertFalse(self.api.requests)

    def discover(self, models, preset="自定义服务 (OpenAI"):
        self.api.get_respond = lambda *_: (200, {"data": [{"id": m} for m in models]})
        win = self.window("catalog")
        for label, value in [("Enter 开始配置", ""), ("选择服务预设", preset),
                             ("Base URL", self.url), ("输入 API 密钥", KEY)]:
            win.expect(label)
            win.send(value)
        win.expect("选择模型")
        return win

    def save_shared(self, win):
        for label, value in [("选择推理强度", "high"), ("确认提供商", "")]:
            win.expect(label)
            win.send(value)
        win.expect("已保存")
        return self.rpc("catalog")

    def test_only_selected_model_is_saved_and_offered(self):
        win = self.discover(["other", "deepseek-v4.1-flash", "other-large"])
        win.send("deepseek-v4.1-flash")
        state = self.save_shared(win)
        for role in ("commander", "executor"):
            self.assertEqual([m["model"] for m in state["candidates"][role]], ["deepseek-v4.1-flash"])
        self.assertNotIn("other", self.file.read_text())
        self.assertEqual(self.file.read_text().count("context_limit:"), 1)
        self.assertEqual(len(self.api.requests), 1)

    def test_public_context_is_a_visible_suggestion_and_can_be_overridden(self):
        win = self.discover(["deepseek-v4.1-flash"])
        for value, label in [("", "选择推理强度"), ("high", "确认提供商")]:
            win.send(value)
            win.expect(label)
        win.expect("Enter 确认")
        win.send("调整上下文窗口")
        win.expect("上下文窗口 · ")
        frame = win.expect("Enter 确认")
        self.assertIn("› 1M", frame)
        self.assertIn("models.dev", frame)
        self.assertIn("有差异", frame)
        win.send("256K")
        win.expect("自动压缩比例")
        self.assertIn("› 80%（约 204.8K）", win.expect("Enter 确认"))
        win.send("70%")
        win.expect("确认提供商")
        win.send("")
        win.expect("已保存")
        r = json.loads(self.cli("models").stdout)["routing"]["commander"]
        self.assertEqual((r["context_limit"], r["compact_ratio"]), (256000, 0.7))

    def test_provider_limit_overrides_public_suggestion(self):
        self.api.get_respond = lambda *_: (200, {"data": [
            {"id": "deepseek-v4.1-flash", "context_length": 96000}]})
        win = self.window("local")
        for label, value in [("Enter 开始配置", ""), ("选择服务预设", "自定义服务 (OpenAI"),
                             ("Base URL", self.url), ("输入 API 密钥", KEY),
                             ("选择模型", ""), ("选择推理强度", "")]:
            win.expect(label)
            win.send(value)
        summary = win.expect("确认提供商")
        self.assertIn("96K · 压缩阈值 80%", summary)
        win.expect("Enter 确认")
        win.send("调整上下文窗口")
        win.expect("上下文窗口 · ")
        frame = win.expect("Enter 确认")
        self.assertIn("› 96K", frame)
        self.assertIn("提供商", frame)
        win.send("")
        win.expect("自动压缩比例")
        win.send("")
        win.expect("确认提供商")
        win.send("")
        win.expect("已保存")
        self.assertEqual(self.rpc("local")["routing"]["executor"]["context_limit"], 96000)

    def test_exact_id_beats_longer_prefix_in_discovery(self):
        win = self.discover(["deepseek-v4.1-flash-1214", "deepseek-v4.1-flash"])
        win.send("deepseek-v4.1-flash")
        state = self.save_shared(win)
        self.assertEqual(state["routing"]["commander"]["model"], "deepseek-v4.1-flash")

    def test_multiword_search_and_back_preserve_query_and_selection(self):
        win = self.discover(["other-flash", "deepseek-v4.1-flash-1214", "deepseek-v4.1-flash"])
        os.write(win.master, b"DeepSeek flash")
        win.expect("筛选  DeepSeek flash", 2)
        os.write(win.master, b"\033[B\r")
        win.expect("选择推理强度", 2)
        os.write(win.master, b"\033")
        win.expect("筛选  DeepSeek flash", 2)
        win.send("")
        state = self.save_shared(win)
        self.assertEqual(state["routing"]["commander"]["model"], "deepseek-v4.1-flash")
        win.send("/model")
        win.expect("选择模型")
        win.send("flash DeepSeek")
        win.expect("选择推理强度", 2)
        os.write(win.master, b"\033")
        win.expect("筛选  flash DeepSeek", 2)

    def test_model_catalog_duplicate_and_similar_ids_never_shadow_real_selection(self):
        self.api.get_respond = lambda *_: (200, {"data": [
            {"id": "vendor/a"}, {"id": "custom"}, {"id": "vendor/a"}, {"id": "model-3"}]})
        win = self.window("catalog")
        for label, value in [("Enter 开始配置", ""), ("选择服务预设", "自定义服务 (OpenAI"),
                             ("Base URL", self.url), ("输入 API 密钥", KEY),
                             ("选择模型", "vendor/a"), ("选择推理强度", "auto"),
                             ("确认提供商", "单独配置执行模型"), ("选择模型", "custom"),
                             ("选择推理强度", "low"), ("确认提供商", "调整上下文窗口"),
                             ("上下文窗口", "128K"), ("自动压缩比例", "80%"),
                             ("上下文窗口", "512K"), ("自动压缩比例", "70%"),
                             ("确认提供商", "")]:
            win.expect(label)
            win.send(value)
        win.expect("已保存")
        result = json.loads(self.cli("models", "--model", "custom").stdout)
        self.assertEqual(len(result["candidates"]["commander"]), 2)
        for role in ("commander", "executor"):
            self.assertEqual(result["routing"][role]["model"], "custom")
        self.assertEqual(len(self.api.requests), 1)

    def test_anthropic_preset_probes_with_messages_headers_and_skips_effort(self):
        self.api.get_respond = lambda *_: (200, {"data": [{"id": "claude-sonnet-4"}]})
        win = self.window("anth")
        for label, value in [("Enter 开始配置", ""), ("选择服务预设", "自定义服务 (Anthropic"),
                             ("Base URL", self.url), ("输入 API 密钥", KEY),
                             ("选择模型", "claude-sonnet-4")]:
            win.expect(label)
            win.send(value)
        # Skips Effort, Executor, and Limits straight to Confirm with 200K / 80% auto-default.
        summary = win.expect("确认提供商")
        self.assertIn("messages", summary)
        self.assertIn("跟随主力", summary)
        self.assertIn("200K · 压缩阈值 80%", summary)
        # Non-destructive address return preserves protocol & model when URL is unchanged.
        win.send("修改地址")
        win.expect("Base URL")
        win.send("")
        self.assertIn("messages", win.expect("确认提供商"))
        win.send("")
        win.expect("已保存")
        path, headers, body = self.api.requests[0]
        self.assertIsNone(body)
        self.assertEqual(path, "/v1/models")
        self.assertEqual(headers.get("x-api-key"), KEY)
        self.assertEqual(headers.get("anthropic-version"), "2023-06-01")
        self.assertNotIn("Authorization", headers)
        r = self.rpc("anth")["routing"]["commander"]
        self.assertEqual((r["model"], r["context_limit"], r["compact_ratio"]), ("claude-sonnet-4", 200000, 0.8))

    def test_builtin_anthropic_preset_skips_address_screen(self):
        win = self.window("preset")
        win.expect("Enter 开始配置")
        win.send("")
        presets = win.expect("选择服务预设") + win.expect("Enter 确认")
        self.assertIn("OpenAI", presets)
        self.assertIn("Anthropic", presets)
        win.send("Anthropic")
        prompt = win.expect("输入 API 密钥")
        self.assertIn("https://api.anthropic.com", prompt)
        self.assertIn("messages", prompt)
        os.write(win.master, b"\033")
        win.expect("选择服务预设")
        os.write(win.master, b"\003")
        win.expect("preset ›")
        self.assertFalse(self.api.requests)

    def test_workspace_cannot_override_provider(self):
        self.config({"providers": {"local": {"base_url": self.url}}}, local=True)
        self.assertIn("providers", self.cli("models", code=1).stderr)


class Runtime(CLI):
    def test_cache_uses_actual_provider_denominators(self):
        for n, profile in enumerate(("flash", "flash-messages")):
            with self.subTest(profile=profile):
                win = self.window(f"hits{n}", "--commander", profile)
                reply = (answer if not n else anthropic)(text="measured")
                reply["usage"] = ({"input_tokens": 100, "input_tokens_details": {"cached_tokens": 70}}
                                  if not n else {"input_tokens": 10, "cache_read_input_tokens": 70,
                                                 "cache_creation_input_tokens": 20})
                self.sequence(reply, (answer if not n else anthropic)(text="unknown"))
                win.send("first")
                win.expect("measured")
                win.expect("缓存 70%", 1)
                win.send("second")
                win.expect("unknown")
                win.expect("缓存 --", 1)
                win.exit()

    def test_background_continues_same_request_and_releases_session(self):
        gate = threading.Event()
        self.addCleanup(gate.set)
        self.api.respond = lambda body: (gate.wait(10), answer(text="background-result"))[1]
        win = self.window("detached")
        win.send("in flight")
        self.wait(lambda: self.api.requests)
        os.write(win.master, b"\x03")
        win.expect("任务仍在运行", 1)
        os.write(win.master, b"\x1b[B\r")
        win.expect("kilncode resume detached")
        self.assertEqual(win.p.wait(timeout=3), 0)
        win.exit()  # Close the terminal completely before allowing the HTTP response.
        state = self.rpc("detached")
        self.assertTrue(state["headless"])
        self.assertNotEqual(state["pid"], win.p.pid)
        self.assertEqual(os.getsid(state["pid"]), state["pid"])
        self.assertEqual(os.getpgid(state["pid"]), state["pid"])
        gate.set()
        self.wait(lambda: not self.rows("detached")[0]["online"])
        self.assertEqual([e["payload"]["text"] for e in self.events("detached")
                          if e["type"] == "assistant_output"], ["background-result"])
        self.assertEqual(len(self.api.requests), 1)
        self.window("detached", resume=True)

    def test_fast_path_model_executor_and_categorized_help(self):
        win = Window(self.env, self.root, "ux", dimensions=(60, 100))
        self.addCleanup(win.exit)
        win.expect("ux ›")
        win.send("/help")
        win.expect("ux › /help")
        out = win.expect("ux ›")
        for heading in ("日常与模型", "蜂群与协作", "上下文与检查", "文件与插件", "调度与退出"):
            self.assertIn(heading, out)
        # /model skips role picker and offers inline executor toggle.
        win.send("/model")
        menu = win.expect("选择模型 · 主力模型") + win.expect("Enter 确认")
        self.assertIn("切换执行模型", menu)
        win.send("切换执行模型")
        win.expect("选择模型 · 执行模型")
        os.write(win.master, b"\003")
        win.expect("ux ›")
        # Direct /model executor opens executor picker directly.
        win.send("/model executor")
        win.expect("选择模型 · 执行模型")
        win.send("flash-messages")
        win.expect("选择推理强度")
        win.send("low")
        win.expect("应用范围")
        win.send("")
        win.expect("执行模型 deepseek-v4.1-flash · low · 仅本次会话")
        self.assertEqual(self.rpc("ux")["routing"]["executor"]["profile"], "flash-messages")
        self.assertEqual(self.rpc("ux")["routing"]["executor"]["reasoning_level"], "low")
        self.assertFalse(self.api.requests)


if __name__ == "__main__":
    unittest.main()
