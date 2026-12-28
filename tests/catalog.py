"""Add missing models without rebuilding a connection or changing either role."""
import json
import os
import unittest
from support import CLI, KEY


class Catalog(CLI):
    def setUp(self):
        super().setUp()
        self.file = self.home / "config.yaml"
        self.file.write_text(f"""providers:
  lab:
    base_url: "{self.env['KILNCODE_BASE_URL']}/gateway/v1"
    api_key: "{KEY}"
    protocol: responses
profiles:
  lead: {{model: "model-1", provider: lab, context_limit: 256000, compact_ratio: 0.7}}
roles:
  commander: {{default: lead, default_reasoning: high}}
  executor: {{default: lead, default_reasoning: low}}
""")
        self.api.get_respond = lambda *_: (200, {"data": [
            {"id": "model-1"}, {"id": "model-2"}, {"id": "model-2"}, {"id": "model-3"}]})

    def models(self):
        win = self.window("library")
        win.send("/provider")
        win.expect("选择 API 提供商")
        win.send("lab")
        win.expect("选择模型")
        win.expect("刷新模型列表", timeout=1)
        self.assertEqual(self.api.requests, [])
        return win

    def test_refresh_confirms_only_new_models_and_keeps_role_defaults(self):
        before = self.file.read_bytes()
        win = self.models()
        win.send("刷新")
        win.expect("发现 2 个新模型")
        self.assertEqual(len(self.api.requests), 1)
        self.assertEqual(self.api.requests[0][0], "/gateway/v1/models")
        self.assertEqual(self.api.requests[0][1]["Authorization"], "Bearer " + KEY)
        self.assertEqual(before, self.file.read_bytes())
        os.write(win.master, b"\033")
        win.expect("刷新模型列表")
        self.assertEqual(before, self.file.read_bytes())
        win.send("刷新")
        win.expect("发现 2 个新模型")
        win.send("添加")
        win.expect("已添加 2 个模型")
        win.expect("选择模型")
        self.assertEqual(self.file.read_text().count(KEY), 1)
        self.assertNotIn("custom-2", self.file.read_text())
        after = json.loads(self.cli("models").stdout)
        live = self.rpc("library")
        for role in ("commander", "executor"):
            self.assertEqual(after["routing"][role], live["routing"][role])
            self.assertEqual(live["routing"][role]["profile"], "lead")
            self.assertEqual({it["model"] for it in live["candidates"][role]},
                             {"model-1", "model-2", "model-3"})
        self.assertEqual(after["routing"]["commander"]["compact_ratio"], 0.7)
        win.send("刷新")
        win.expect("已是最新")
        win.expect("选择模型")
        self.assertTrue(all(request[2] is None for request in self.api.requests))

    def test_manual_model_does_not_require_catalog_access_or_create_duplicate(self):
        win = self.models()
        win.send("手动")
        win.expect("手动添加模型 ID")
        win.send("private/new")
        win.expect("确认添加")
        win.send("")
        win.expect("已添加 1 个模型")
        win.expect("选择模型")
        previous = self.file.read_bytes()
        win.send("手动")
        win.expect("手动添加模型 ID")
        win.send("private/new")
        win.expect("已在列表中")
        self.assertEqual(previous, self.file.read_bytes())
        self.assertEqual(self.api.requests, [])
        self.cli("--model", "private/new", "try")
        self.assertEqual(self.api.requests[0][2]["model"], "private/new")
        self.assertEqual(self.api.requests[0][1]["Authorization"], "Bearer " + KEY)

    def test_failed_refresh_preserves_catalog_with_manual_path(self):
        win = self.models()
        self.api.get_respond = lambda *_: (404, {"error": "unsupported"})
        old = self.file.read_bytes()
        win.send("刷新")
        win.expect("未获取到模型列表")
        win.expect("手动添加模型")
        self.assertEqual(old, self.file.read_bytes())

    def test_refresh_preserves_workspace_candidates(self):
        self.config({"roles": {"executor": {"candidates": ["lead"]}}}, local=True)
        win = self.models()
        win.send("刷新")
        win.expect("发现 2 个新模型")
        win.send("")
        win.expect("已添加 2 个模型")
        self.assertEqual(len(self.rpc("library")["candidates"]["executor"]), 1)
        self.assertEqual(len(json.loads(self.cli("models", cwd=self.base).stdout)
                             ["candidates"]["executor"]), 3)


if __name__ == "__main__":
    unittest.main()
