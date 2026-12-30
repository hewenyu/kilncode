"""Add missing models without rebuilding a connection or changing either role."""
import json
import os
import unittest
from support import CLI, KEY, Window, answer, call


def new_model_limits(win, window="", ratio=""):
    frame = win.expect("确认添加") + win.expect("Esc 返回")
    if not window and not ratio:
        return frame
    win.send("调整上下文窗口")
    win.expect("上下文窗口")
    win.send(window)
    win.expect("自动压缩比例")
    win.expect("Esc 返回")
    win.send(ratio)
    return win.expect("确认添加") + win.expect("Esc 返回")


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

    def test_custom_provider_name_and_threshold_recap_fit_a_narrow_window(self):
        self.file.write_text('providers: {custom: {base_url: "https://example.com"}}')
        win = Window(self.env, self.root, "first", dimensions=(10, 36))
        self.addCleanup(win.exit)
        for prompt, value in [("Enter 开始配置", ""), ("选择服务预设", "自定义服务 (OpenAI"),
                              ("Base URL", self.env["KILNCODE_BASE_URL"]),
                              ("输入 API 密钥", KEY), ("选择模型", "model-1"), ("选择推理强度", "high"),
                              ("确认提供商", "调整上下文窗口"), ("上下文窗口", "256K"),
                              ("自动压缩比例", "80%")]:
            win.expect(prompt)
            win.send(value)
        self.assertIn("256K · 压缩阈值 80%（约 204.8K）", win.expect("确认提供商"))
        win.send("")
        win.expect("已保存并使用 custom-2")
        self.assertIn("https://example.com", self.file.read_text())

    def models(self):
        win = self.window("library")
        win.send("/provider")
        win.expect("选择 API 提供商")
        win.send("lab")
        win.expect("选择模型")
        win.expect("刷新模型列表", timeout=1)
        self.assertEqual(self.api.requests, [])
        self.addCleanup(lambda: os.write(win.master, b"\003") if win.p.poll() is None else None)
        return win

    def add_model(self, win, model, window="", ratio=""):
        before = self.file.read_bytes()
        win.send(model)
        new_model_limits(win, window, ratio)
        self.assertEqual(before, self.file.read_bytes())
        win.send("")
        win.expect("已添加 1 个模型")
        win.expect("选择模型")

    def test_refresh_adds_only_the_selected_model_with_independent_limits_and_keeps_role_defaults(self):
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
        win.send("model-2")
        new_model_limits(win, "1M", "90%")
        os.write(win.master, b"\033")
        win.expect("发现 2 个新模型")
        self.assertEqual(before, self.file.read_bytes())
        win.expect("筛选  model-2")
        os.write(win.master, b"\025")
        self.add_model(win, "model-3")
        self.assertNotIn("model-2", self.file.read_text())
        saved = json.loads(self.cli("models", "--model", "model-3").stdout)["routing"]["commander"]
        self.assertEqual((saved["context_limit"], saved["compact_ratio"]), (200000, 0.8))
        win.send("刷新")
        win.expect("发现 1 个新模型")
        self.add_model(win, "model-2", "512K", "90%")
        saved = json.loads(self.cli("models", "--model", "model-2").stdout)["routing"]["commander"]
        self.assertEqual((saved["context_limit"], saved["compact_ratio"]), (512000, 0.9))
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

    def test_generated_names_are_readable_and_never_hide_a_real_catalog_id(self):
        names = ["lab-coder-v2", "lab/coder.v2", "lab/coder-v2", "lab/tiny.1"]
        self.api.get_respond = lambda *_: (200, {"data": [{"id": m} for m in names]})
        win = self.models()
        for count, model in enumerate(names):
            win.send("刷新")
            win.expect(f"发现 {len(names) - count} 个新模型")
            self.add_model(win, model)
        frame = win.expect("Esc 返回")
        self.assertIn("lab/tiny.1", frame)
        self.assertIn("lab-tiny-1:", self.file.read_text())
        self.assertNotIn("lab/tiny.1 · ", frame)
        pool = json.loads(self.cli("models").stdout)["candidates"]["commander"]
        aliases = {m["model"]: m["profile"] for m in pool}
        self.assertEqual(aliases["lab-coder-v2"], "lab-coder-v2")
        self.assertEqual(aliases["lab/tiny.1"], "lab-tiny-1")
        self.assertEqual(len(set(aliases.values())), 5)
        for model in names:
            self.cli("run", "--model", model, "by id")
            self.assertEqual(self.api.requests[-1][2]["model"], model)
            self.cli("run", "--model", aliases[model], "by name")
            self.assertEqual(self.api.requests[-1][2]["model"], model)

    def test_refresh_real_id_beats_previous_alias_in_picker_and_on_the_wire(self):
        name = "lab-coder-v2"
        win = self.models()
        for model in ["lab/coder.v2", name]:
            self.api.get_respond = lambda *_, m=model: (200, {"data": [{"id": m}]})
            win.send("刷新")
            win.expect("发现 1 个新模型")
            self.add_model(win, model)
        win.send(name)
        win.expect("选择推理强度")
        win.send("low")
        win.expect("应用范围")
        win.send("")
        win.expect("下次请求生效")
        win.send("verify")
        win.expect("成功")
        self.assertEqual(self.api.requests[-1][2]["model"], name)
        self.cli("run", "--model", name, "by id")
        self.assertEqual(self.api.requests[-1][2]["model"], name)
        self.cli("run", "--profile", name, "by alias")
        self.assertEqual(self.api.requests[-1][2]["model"], "lab/coder.v2")

    def test_manual_model_does_not_require_catalog_access_or_create_duplicate(self):
        win = self.models()
        win.send("手动")
        win.expect("手动添加模型 ID")
        self.add_model(win, "private/new", "1M", "70%")
        saved = json.loads(self.cli("models", "--model", "private/new").stdout)["routing"]["commander"]
        self.assertEqual((saved["context_limit"], saved["compact_ratio"]), (1000000, 0.7))
        previous = self.file.read_bytes()
        win.send("手动")
        win.expect("手动添加模型 ID")
        win.send("private/new")
        win.expect("已在列表中")
        self.assertEqual(previous, self.file.read_bytes())
        self.assertEqual(self.api.requests, [])
        self.cli("run", "--model", "private/new", "try")
        self.assertEqual(self.api.requests[0][2]["model"], "private/new")
        self.assertEqual(self.api.requests[0][1]["Authorization"], "Bearer " + KEY)

    def test_session_key_follows_new_models_but_never_replaces_saved_key(self):
        win = self.window("temp")
        temporary = "mock-session-catalog"
        win.send("/provider")
        for prompt, value in [("选择 API 提供商", "更新"),
                              ("输入 API 密钥", temporary), ("密钥保存方式", "仅本次"),
                              ("本次会话已设置", "/provider"), ("选择 API 提供商", "lab"),
                              ("选择模型", "刷新"), ("发现 2 个新模型", "model-2"),
                              ("确认添加", ""),
                              ("已添加 1 个模型", "model-2"), ("选择推理强度", "low"),
                              ("仅本次会话", ""), ("temp ›", "hello")]:
            self.assertNotIn(temporary, win.expect(prompt))
            win.send(value)
        win.expect("成功")
        self.assertEqual([r[1]["Authorization"] for r in self.api.requests],
                         ["Bearer " + temporary] * 2)
        self.assertEqual(self.api.requests[-1][2]["model"], "model-2")
        self.assertEqual(self.file.read_text().count(KEY), 1)
        self.assertNotIn(temporary, self.file.read_text())
        self.cli("run", "--model", "model-2", "next")
        self.assertEqual(self.api.requests[-1][1]["Authorization"], "Bearer " + KEY)

    def session_worker(self, name):
        win = self.window(name)
        win.send("/provider")
        for prompt, value in [("选择 API 提供商", "更新"), ("输入 API 密钥", "mock-worker-session"),
                              ("密钥保存方式", "仅本次"), ("本次会话已设置", "/window commander"),
                              ("上下文窗口", "512K"), ("自动压缩比例", "80%"),
                              ("应用范围", "仅本次")]:
            win.expect(prompt)
            win.send(value)
        win.expect("仅本次会话")
        win.expect(name + " ›")
        return win

    def run_worker(self, win):
        self.api.requests.clear()
        done = answer(text="worker checked")
        self.sequence(answer(call("spawn_unit", {"task": "check worker settings"})), done, done)
        win.send("/swarm check")
        win.expect("spawn_unit")
        win.expect(win.name + " ›")
        win.exit()
        return next(e["payload"] for e in self.events(win.name) if e["type"] == "subagent_result")

    def test_executor_window_applies_to_the_worker_and_does_not_change_the_commander(self):
        config = self.file.read_text().replace("roles:", "  small: {provider: lab, model: model-2}\nroles:")
        config = config.replace("executor: {default: lead", "executor: {default: small")
        self.file.write_text(config)
        win = self.window("limits")
        win.send("/window")
        for prompt, value in [("选择要调整的角色", "执行"), ("上下文窗口 · 执行模型 · model-2", "512K"),
                              ("自动压缩比例", "70%"), ("应用范围", "仅本次会话")]:
            win.expect(prompt, timeout=2)
            win.send(value)
        win.expect("压缩阈值 70%（约 358.4K） · 仅本次会话")
        self.assertEqual(self.file.read_text(), config)
        self.assertEqual(self.rpc("limits")["context"]["limit"], 256000)
        self.assertTrue(self.run_worker(win)["ok"])
        requests = [e["payload"] for e in self.events("limits/wave-01/unit-1")
                    if e["type"] == "model_request"]
        self.assertEqual([(r["context_limit"], r["compact_ratio"]) for r in requests], [(512000, .7)])
        self.assertEqual([r[2]["model"] for r in self.api.requests], ["model-1", "model-2", "model-1"])

    def test_worker_inherits_session_provider_key_and_profile_window(self):
        original = self.file.read_text()
        for name, source, separate in [("env", "api_key_env: KILNCODE_API_KEY", False),
                                       ("missing", "api_key_env: KILNCODE_TEST_MISSING", False),
                                       ("anonymous", "", True), ("saved", f'api_key: "{KEY}"', False)]:
            with self.subTest(name=name):
                config = original.replace(f'api_key: "{KEY}"', source)
                if separate:
                    other = "  other: {model: model-2, provider: lab, compact_ratio: 0.65}"
                    config = config.replace("roles:", other + "\nroles:")
                    config = config.replace("executor: {default: lead", "executor: {default: other")
                self.file.write_text(config)
                report = self.run_worker(self.session_worker(name))
                self.assertTrue(report["ok"], report)
                self.assertEqual(self.file.read_text(), config)
                self.assertEqual([h.get("Authorization") for _, h, _ in self.api.requests],
                                 ["Bearer mock-worker-session"] * 3)
                requests = [e["payload"] for e in self.events(name + "/wave-01/unit-1")
                            if e["type"] == "model_request"]
                self.assertEqual([(r["context_limit"], r["compact_ratio"]) for r in requests],
                                 [(128000, 0.65) if separate else (512000, 0.8)])
        for path in self.home.rglob("*"):
            if path.is_file():
                self.assertNotIn(b"mock-worker-session", path.read_bytes(), path)

    def test_worker_rejects_changed_provider_target_before_request(self):
        original = self.file.read_text()
        messages = original.replace("responses", "messages").replace(", default_reasoning: high", "")
        for name, changed in [("url", original.replace("/gateway/", "/changed/")),
                              ("endpoint", original.replace("model: ", "endpoint_path: /other, model: ")),
                              ("model", original.replace("model-1", "model-2")),
                              ("profile", original.replace("lead", "other")),
                              ("protocol", messages.replace(", default_reasoning: low", "")),
                              ("provider", original.replace("lab", "other"))]:
            with self.subTest(name=name):
                self.file.write_text(original)
                win = self.session_worker(name)
                self.file.write_text(changed)
                report = self.run_worker(win)
                self.assertFalse(report["ok"], report)
                self.assertIn("配置已变更", report["summary"])
                # Only the commander can dispatch and read the failed worker report.
                self.assertEqual([path for path, _, _ in self.api.requests], ["/gateway/v1/responses"] * 2)
                for _, _, body in self.api.requests:
                    self.assertIn("spawn_unit", {tool["name"] for tool in body["tools"]})
                self.assertEqual(self.file.read_text(), changed)

    def test_changed_connection_rejects_a_pending_addition(self):
        win = self.models()
        win.send("刷新")
        win.expect("发现 2 个新模型")
        win.send("model-3")
        new_model_limits(win)
        changed = self.file.read_text().replace("/gateway/v1", "/replacement/v1")
        self.file.write_text(changed)
        win.send("")
        win.expect("全局配置与当前模型不同")
        self.assertEqual(self.file.read_text(), changed)
        self.assertEqual(len(self.api.requests), 1)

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
        self.add_model(win, "model-2")
        self.assertEqual(len(self.rpc("library")["candidates"]["executor"]), 1)
        self.assertEqual(len(json.loads(self.cli("models", cwd=self.base).stdout)
                             ["candidates"]["executor"]), 2)

    def test_add_and_switch_immediately_applies_new_model(self):
        win = self.models()
        win.send("刷新")
        win.expect("发现 2 个新模型")
        win.send("model-2")
        frame = win.expect("确认添加") + win.expect("Esc 返回")
        self.assertIn("200K · 压缩阈值 80%", frame)
        win.send("添加并立即切换")
        win.expect("已添加并切换 主力模型 model-2")
        win.expect("library ›")
        self.assertEqual(self.rpc("library")["routing"]["commander"]["model"], "model-2")
        self.assertEqual(self.rpc("library")["routing"]["commander"]["context_limit"], 200000)


class LargeCatalog(CLI):
    def large_catalog(self, cols, command="/model"):
        family = "企业/region-us-east-1/工程部/accelerator-code-instruct-2026-10-14/"
        ids = [family + f"deployment-{n:02}" for n in range(64)]
        profiles = "".join(f'  p{i:02}: {{provider: atlas, model: "{m}"}}\n' for i, m in enumerate(ids))
        (self.home / "config.yaml").write_text(f"""providers:
  atlas:
    base_url: "{self.env['KILNCODE_BASE_URL']}/v1"
    api_key_env: KILNCODE_API_KEY
    protocol: responses
profiles:
{profiles}roles:
  commander: {{default: p31, default_reasoning: high}}
  executor: {{default: p02, default_reasoning: low}}
""")
        win = Window(self.env, self.root, "long" + str(cols), dimensions=(10, cols))
        self.addCleanup(win.exit)
        self.addCleanup(lambda: os.write(win.master, b"\003") if win.p.poll() is None else None)
        win.expect("输入任务")
        win.send(command)
        if command != "/model":
            win.expect("选择 API 提供商")
            win.expect("Esc 返回")
            win.send("")
        first = win.expect("Esc 返回")
        self.assertIn("选择模型", first)
        return win, ids, first

    def test_catalog_actions_discoverable_and_empty_filter_recovers(self):
        for cols in (36, 60, 80):
            with self.subTest(cols=cols):
                win, _, first = self.large_catalog(cols, "/provider")
                with self.subTest(view="actions"):
                    self.assertIn("刷新", first)
                    self.assertIn("手动", first)
                    self.assertIn("32/66", first)
                os.write(win.master, b"missing")
                win.expect("没有匹配项")
                hints = win.expect("Esc 返回")
                self.assertIn("Ctrl+U", hints)
                self.assertNotIn("Enter 确认", hints)
                os.write(win.master, b"\033[D\025")
                self.assertIn("32/66", win.expect("Esc 返回"))
                win.send("手动")
                win.expect("手动添加模型 ID")
                os.write(win.master, b"\033")
                win.expect("选择模型")
                win.expect("Esc 返回")
                self.assertFalse(self.api.requests)
                self.api.get_respond = lambda *_: (200, {"data": [{"id": "new-deployment"}]})
                win.send("刷新")
                win.expect("发现 1 个新模型")
                self.assertEqual(self.api.requests.pop()[0], "/v1/models")

    def test_catalog_manual_addition_identifies_long_model_before_save(self):
        win, _, _ = self.large_catalog(36, "/provider")
        win.send("手动")
        win.expect("手动添加模型 ID")
        win.expect("Esc 取消")
        candidate = "企业/工程部/" + "shared-release-" * 6 + "private-fast"
        win.send(candidate)
        frame = new_model_limits(win, "512K", "90%")
        self.assertIn("private-fast", frame)
        self.assertIn("512K", frame)
        self.assertIn("90%", frame)
        os.write(win.master, b"\033")
        win.expect("选择模型")
        self.assertNotIn(candidate, (self.home / "config.yaml").read_text())
        self.assertFalse(self.api.requests)

    def test_long_model_rows_show_distinct_suffixes_and_preserve_active_label(self):
        for cols in (36, 60, 80):
            with self.subTest(cols=cols):
                win, _, first = self.large_catalog(cols)
                self.assertIn("deployment-31", first)
                self.assertIn("(当前)", first)
                os.write(win.master, "工程部/".encode())
                win.expect("筛选  工程部/")
                rows = win.expect("Esc 返回")
                self.assertNotIn("�", rows)
                self.assertIn("deployment-00", rows)
                self.assertIn("deployment-01", rows)
                self.assertFalse(self.api.requests)

    def test_long_model_confirmation_shows_role_suffix_and_effort_before_apply(self):
        for cols in (36, 60, 80):
            with self.subTest(cols=cols):
                win, ids, _ = self.large_catalog(cols)
                win.send("/deployment-45")
                win.expect("选择推理强度")
                with self.subTest(view="effort"):
                    self.assertIn("deployment-45", win.expect("Esc 返回"))
                win.send("medium")
                frame = win.expect("Esc 返回")
                for term in ("应用范围", "主力模型", "deployment-45", "medium"):
                    self.assertIn(term, frame)
                self.assertLess(frame.count("\n"), 10)
                self.assertFalse(self.api.requests)
                win.send("")
                win.expect("下次请求生效")
                win.send("验证")
                win.expect("成功")
                body = self.api.requests.pop()[2]
                self.assertEqual(body["model"], ids[45])
                self.assertEqual(body["reasoning"]["effort"], "medium")


if __name__ == "__main__":
    unittest.main()
