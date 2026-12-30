"""Configure a provider from the CLI, then select it in a fresh process."""
import fcntl
import json
import stat
import subprocess
import unittest

from support import BIN, CLI, answer, call, profiles


class Providers(CLI):
    def setUp(self):
        super().setUp()
        self.file = self.home / "config.yaml"
        self.url = self.env["KILNCODE_BASE_URL"] + "/gateway/v1"
        self.env["MOCK_PROVIDER_KEY"] = "temporary-mock-value"

    def add(self, name="custom", *, url=None, model="team-model", key="MOCK_PROVIDER_KEY", protocol=None):
        args = ["provider", "add", name, "--base-url", url or self.url,
                "--model", model, "--api-key-env", key]
        if protocol is not None:
            args.extend(["--protocol", protocol])
        return args

    def test_first_provider_uses_env_at_request_time_and_sets_both_roles(self):
        self.file.unlink()
        saved = self.cli(*self.add(), env={"MOCK_PROVIDER_KEY": None})
        self.assertFalse(self.api.requests)
        config = self.file.read_text()
        self.assertEqual(stat.S_IMODE(self.file.stat().st_mode), 0o600)
        self.assertIn('api_key_env: "MOCK_PROVIDER_KEY"', config)
        self.assertIn('base_url: "' + self.url + '"', config)
        self.assertIn('model: "team-model"', config)
        self.assertIn('protocol: "responses"', config)
        self.assertNotIn("temporary-mock-value", saved.stdout + saved.stderr + self.file.read_text())
        result = json.loads(self.cli("models").stdout)
        for role in ("commander", "executor"):
            self.assertEqual([m["profile"] for m in result["candidates"][role]], ["custom"])
            self.assertEqual(result["routing"][role]["profile"], "custom")
        self.assertEqual(result["routing"]["auditor"]["profile"], "custom")
        self.cli("run", "--commander", "custom", "hello")
        path, headers, body = self.api.requests[0]
        self.assertEqual((path, headers["Authorization"], body["model"]),
                         ("/gateway/v1/responses", "Bearer temporary-mock-value", "team-model"))

    def test_implicit_auditor_uses_chosen_commander_for_auto_review(self):
        self.file.unlink()
        self.cli(*self.add())
        self.cli(*self.add("second", model="chosen"))
        self.sequence(answer(call("shell", {"command": "printf hello"})),
                      answer(text='{"decision":"allow","reason":"ok"}'), answer(text="done"))
        self.cli("run", "--mode", "auto", "--commander", "second", "--executor", "second", "inspect")
        self.assertEqual([b["model"] for _, _, b in self.api.requests], ["chosen"] * 3)

    def test_executor_candidates_do_not_pin_the_implicit_auditor(self):
        self.file.unlink()
        self.cli(*self.add())
        self.cli(*self.add("second", model="chosen"))
        self.config({"roles": {"executor": {"candidates": ["custom"]}}}, local=True)
        state = json.loads(self.cli("models", "--model", "chosen", "--effort", "high").stdout)
        self.assertEqual(state["routing"]["auditor"], state["routing"]["commander"])
        self.config({"roles": {"commander": {"default": "second"}}}, local=True)
        routes = json.loads(self.cli("models").stdout)["routing"]
        self.assertEqual(routes["commander"]["model"], "chosen")
        self.assertEqual(routes["auditor"]["model"], "team-model")
        self.assertFalse(self.api.requests)

    def test_messages_preserves_global_settings_and_ignores_project_overrides(self):
        global_cfg = profiles(self.url)
        global_cfg["trusted_workspaces"] = [str(self.root.resolve())]
        self.config(global_cfg)
        self.config({"roles": {"commander": {"default": "fast", "candidates": ["fast"]}}}, local=True)
        result = self.cli(*self.add(protocol="messages"))
        self.assertNotIn("temporary-mock-value", result.stdout + result.stderr + self.file.read_text())
        saved = json.loads(self.cli("models", cwd=self.base).stdout)
        self.assertIn('protocol: "messages"', self.file.read_text())
        self.assertIn(str(self.root.resolve()), self.file.read_text())
        for role in ("commander", "executor"):
            self.assertEqual([m["profile"] for m in saved["candidates"][role]],
                             global_cfg["roles"][role]["candidates"] + ["custom"])
            self.assertEqual(saved["routing"][role]["profile"], global_cfg["roles"][role]["default"])
        self.sequence({"type": "message", "content": [{"type": "text", "text": "ok"}],
                       "stop_reason": "end_turn", "usage": {"input_tokens": 1, "output_tokens": 1}})
        self.cli("run", "--commander", "custom", "hello", cwd=self.base)
        path, headers, _ = self.api.requests[0]
        self.assertEqual((path, headers["x-api-key"]), ("/gateway/v1/messages", "temporary-mock-value"))

    def test_duplicate_or_invalid_input_leaves_config_unchanged(self):
        self.config({"profiles": {"flash": {"provider": "existing"}}})
        self.cli(*self.add(url="https://api.example.com/v1", protocol="responses"))
        before = self.file.read_bytes()
        for args in [self.add("flash"), self.add(), self.add("bad name"), self.add("existing"),
                     self.add("other", model="  "), self.add("other", key="1INVALID"),
                     self.add("other", key="fake-inline-value"), self.add("other", protocol="unsupported"),
                     *[self.add("other", url=url) for url in (
                         "http://example.com", "https://name:fake@example.com", "https://example.com?key=fake",
                         "https://example.com#fragment", "https://", "https://example.com:0")]]:
            with self.subTest(args=args):
                result = self.cli(*args, code=1)
                self.assertNotIn("fake", result.stdout + result.stderr)
                self.assertEqual(before, self.file.read_bytes())
        self.assertFalse(self.api.requests)

    def test_damaged_config_and_symlinks_are_never_replaced(self):
        for raw in ("{", "[]", '{"roles":{"executor":{"default":"missing"}}}'):
            self.file.write_text(raw)
            result = self.cli(*self.add(), code=1)
            self.assertNotIn("unknown option", result.stderr)
            self.assertEqual(self.file.read_text(), raw)
        self.file.unlink()
        target = self.base / "other.json"
        self.file.symlink_to(target)
        for exists in (False, True):
            if exists:
                target.write_text("{}")
            self.cli(*self.add(), code=1)
            self.assertTrue(self.file.is_symlink())
            self.assertEqual(target.exists(), exists)
            if exists:
                self.assertEqual(target.read_text(), "{}")

    def test_rejected_inline_key_is_not_echoed(self):
        before = self.file.read_bytes()
        result = self.cli("provider", "add", "custom", "--api-key=fake-inline-value", code=1)
        self.assertNotIn("fake-inline-value", result.stdout + result.stderr)
        self.assertEqual(self.file.read_bytes(), before)

    def test_refuses_to_write_past_the_configuration_read_limit(self):
        raw = b'{"notes":"' + b'x' * (8 * 1024 * 1024 - 64) + b'"}'
        self.file.write_bytes(raw)
        self.cli("models")
        self.cli(*self.add(), code=1)
        self.assertEqual(self.file.stat().st_size, len(raw))
        self.assertEqual(self.file.read_bytes(), raw)

    def test_waits_for_global_lock_before_read_modify_write(self):
        locks = self.home / "workspaces"
        locks.mkdir(mode=0o700)
        with (locks / ".names.lock").open("w") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            with subprocess.Popen([BIN, *self.add()], env=self.env, cwd=self.root,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
                try:
                    with self.assertRaises(subprocess.TimeoutExpired):
                        process.wait(timeout=0.15)
                    self.config({"swarm": {"max_concurrent_units": 3}})
                finally:
                    fcntl.flock(lock, fcntl.LOCK_UN)
                output = process.communicate(timeout=10)
                self.assertEqual(process.returncode, 0, output)
        self.assertIn("max_concurrent_units: 3", self.file.read_text())
        self.assertEqual(json.loads(self.cli("models", "--provider", "custom").stdout)
                         ["routing"]["commander"]["profile"], "custom")

    def test_anthropic_catalog_refresh_sends_x_api_key_and_version_header(self):
        # F-37: discover_models for protocol=messages sends x-api-key + anthropic-version.
        self.file.write_text(f"""providers:
  anth:
    base_url: "{self.url}"
    api_key: "mock-anth-key-1234"
    protocol: messages
profiles:
  lead: {{provider: anth, model: "claude-1"}}
roles:
  commander: {{default: lead}}
  executor: {{default: lead}}
""")
        self.api.get_respond = lambda *_: (200, {"data": [{"id": "claude-1"}, {"id": "claude-2"}]})
        win = self.window("anthcat")
        win.send("/provider")
        win.expect("选择 API 提供商")
        win.send("anth")
        win.expect("选择模型")
        win.send("刷新")
        win.expect("发现 1 个新模型")
        win.exit()
        self.assertEqual(len(self.api.requests), 1)
        path, headers, body = self.api.requests[0]
        self.assertIsNone(body)
        self.assertEqual(path, "/gateway/v1/models")
        self.assertEqual(headers.get("x-api-key"), "mock-anth-key-1234")
        self.assertEqual(headers.get("anthropic-version"), "2023-06-01")
        self.assertNotIn("Authorization", headers)

    def test_provider_expansion_rejects_unknown_keys_duplicate_fields_and_bad_types(self):
        # F-40 & F-43: unknown keys under providers.<name>, protocol/api_key_env on a profile
        # referencing a custom provider, and malformed field types all fail cleanly.
        cases = [
            ({"providers": {"lab": {"base_url": self.url, "auth": {"kind": "none"}}},
              "profiles": {"lead": {"provider": "lab", "model": "m"}},
              "roles": {"commander": {"default": "lead"}, "executor": {"default": "lead"}}},
             "unknown key"),
            ({"providers": {"lab": {"base_url": self.url, "endpoint_path": "/x"}},
              "profiles": {"lead": {"provider": "lab", "model": "m"}},
              "roles": {"commander": {"default": "lead"}, "executor": {"default": "lead"}}},
             "unknown key"),
            ({"providers": {"lab": {"base_url": self.url, "protocol": "responses"}},
              "profiles": {"lead": {"provider": "lab", "model": "m", "protocol": "anthropic_messages"}},
              "roles": {"commander": {"default": "lead"}, "executor": {"default": "lead"}}},
             "once under providers.lab"),
            ({"providers": {"lab": {"base_url": self.url, "protocol": "responses"}},
              "profiles": {"lead": {"provider": "lab", "model": "m", "api_key_env": "MOCK_PROVIDER_KEY"}},
              "roles": {"commander": {"default": "lead"}, "executor": {"default": "lead"}}},
             "once under providers.lab"),
            ({"providers": {"lab": {"base_url": 123}},
              "profiles": {"lead": {"provider": "lab", "model": "m"}},
              "roles": {"commander": {"default": "lead"}, "executor": {"default": "lead"}}},
             "must be a string"),
            ({"providers": {"lab": {"base_url": self.url, "protocol": 99}},
              "profiles": {"lead": {"provider": "lab", "model": "m"}},
              "roles": {"commander": {"default": "lead"}, "executor": {"default": "lead"}}},
             "must be a string"),
            ({"providers": {"lab": {"base_url": self.url, "require_key": "yes"}},
              "profiles": {"lead": {"provider": "lab", "model": "m"}},
              "roles": {"commander": {"default": "lead"}, "executor": {"default": "lead"}}},
             "must be a boolean"),
            ({"providers": {"lab": {"base_url": self.url}},
              "profiles": {"lead": {"provider": 42, "model": "m"}},
              "roles": {"commander": {"default": "lead"}, "executor": {"default": "lead"}}},
             "must be a string"),
        ]
        for cfg, expected in cases:
            with self.subTest(expected=expected, cfg=cfg):
                self.config(cfg)
                err = self.cli("models", code=1).stderr
                self.assertIn(expected, err)
                self.assertNotIn("json.exception", err)


if __name__ == "__main__":
    unittest.main()
