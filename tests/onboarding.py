"""Check first-launch state, user-edited YAML, terminal usage and detached turns."""
import json
import os
import threading
import unittest

from support import CLI, KEY, answer, anthropic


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
        self.assertIn("/provider", self.cli("hello", code=1).stderr)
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
        self.cli("hello")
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

    def test_model_catalog_duplicate_and_similar_ids_never_shadow_real_selection(self):
        self.api.get_respond = lambda *_: (200, {"data": [
            {"id": "vendor/a"}, {"id": "custom"}, {"id": "vendor/a"}, {"id": "model-3"}]})
        win = self.window("catalog")
        for label, value in [("Enter 开始配置", ""), ("Base URL", self.url), ("输入 API 密钥", KEY),
                             ("选择模型", "vendor/a"), ("选择推理强度", "auto"),
                             ("执行模型", "单独选择"), ("选择模型", "custom"),
                             ("选择推理强度", "low"), ("上下文窗口", "128K"),
                             ("自动压缩比例", "80%"), ("确认提供商", "")]:
            win.expect(label)
            win.send(value)
        win.expect("已保存")
        result = json.loads(self.cli("models", "--model", "custom").stdout)
        self.assertEqual(len(result["candidates"]["commander"]), 3)
        for role in ("commander", "executor"):
            self.assertEqual(result["routing"][role]["model"], "custom")
        self.assertEqual(len(self.api.requests), 1)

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


if __name__ == "__main__":
    unittest.main()
