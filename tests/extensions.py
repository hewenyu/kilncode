"""A workflow moves from event history to a reviewed plugin using the public CLI."""
import json
import os
from pathlib import Path
import time
import unittest

from support import CLI, answer, anthropic, call, outputs, profiles, use


class Extensions(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))

    def install(self, name, code="", local=False, **options):
        parent = self.root / ".kilncode" if local else self.home
        directory = parent / "plugins" / name
        directory.mkdir(parents=True, exist_ok=True)
        manifest = {"name": name, "kind": "tool", **options}
        if code:
            manifest["exec"] = "./run.py"
            script = directory / "run.py"
            script.write_text("#!/usr/bin/env python3\nimport json, sys, os\n" + code + "\n")
            script.chmod(0o700)
        (directory / "plugin.json").write_text(json.dumps(manifest))
        return directory

    def test_hot_reload_local_priority_and_invalid_reload_is_atomic(self):
        w = self.window("reload")
        self.install("helper", 'print(json.dumps({"value":"global"}))')
        folder = self.install("helper", 'print(json.dumps({"from":"local","data":json.load(sys.stdin)}))',
                              local=True, input_schema={"type": "object", "properties": {"n": {"type": "integer"}}})
        w.send("/reload")
        w.expect("workspace")
        (folder / "plugin.json").write_text("{")
        w.send("/reload")
        w.expect("invalid JSON object")
        self.sequence(answer(call("helper", {"n": 42})), answer(text="plugin success"))
        w.send("run plugin")
        w.expect("plugin success")
        self.assertEqual(json.loads(outputs(self.api.requests[-1][2])[0]), {"from": "local", "data": {"n": 42}})
        self.assertEqual([t["name"] for t in self.api.requests[0][2]["tools"]].count("helper"), 1)

    def test_daemon_is_lazy_reuses_process_then_reaps_when_idle(self):
        self.install("counter", """for i, line in enumerate(sys.stdin, 1):
    msg = json.loads(line)
    result = {"i": i, "pid": os.getpid(), "method": msg["method"], "args": msg["params"]}
    print(json.dumps({"jsonrpc":"2.0", "id":msg["id"], "result":result}), flush=True)""",
                     mode="daemon", harness={"idle_sec": 1, "mutates_files": False})
        self.assertEqual(json.loads(self.cli("plugins").stdout)[0]["pid"], 0)
        self.sequence(answer(call("counter", {"a": 7}, "a"), call("counter", {}, "b")), answer(text="twice"),
                      answer(call("counter", {})), answer(text="again"))
        w = self.window("reuse")
        w.send("use twice")
        w.expect("twice\r\n")
        w.expect("CTX:")
        first, second = map(json.loads, outputs(self.api.requests[1][2]))
        self.assertEqual(first["method"], "counter")
        self.assertEqual(first["args"], {"a": 7})
        self.assertEqual(second["i"], 2)
        self.assertEqual(first["pid"], second["pid"])
        time.sleep(1.4)
        with self.assertRaises(ProcessLookupError):
            os.kill(first["pid"], 0)
        w.send("try once more")
        w.expect("again")
        self.assertEqual(json.loads(outputs(self.api.requests[-1][2])[-1])["i"], 1)

    def test_hooks_block_pre_tool_and_inject_post_edit_and_messages(self):
        for point in ["pre_tool", "post_file_edit", "pre_turn", "on_corps_msg"]:
            self.install("on_" + point, """msg = json.load(sys.stdin)
action = "block" if msg.get("tool_name") == "shell" else "inject"
print(json.dumps({"action":action, "message":"hook/" + msg["hook_point"]}))""",
                         kind="hook", hook_point=point)
        w = self.window("hooks")
        self.sequence(answer(call("shell", {"command": "touch disallowed"}, "a"),
                             call("edit_file", {"path": "work", "new_str": "ok"}, "b")),
                      answer(text="hooks finished"))
        self.cli("send", "hooks", "please run")
        w.expect("hooks finished")
        body = self.api.requests[-1][2]
        self.assertIn("hook/on_corps_msg", json.dumps(body))
        self.assertIn("hook/pre_turn", json.dumps(body))
        out = outputs(body)
        self.assertIn("blocked by hook", out[0])
        self.assertIn("hook/post_file_edit", out[1])
        self.assertFalse((self.root / "disallowed").exists())

    def test_preset_restricts_executor_and_routes_its_effort(self):
        self.install("reviewer", kind="preset", allowed_tools=["read_file", "spawn_unit", "corps_send"],
                     system_prompt="Only review the change.", preferred_profile="pair", preferred_reasoning="max")
        self.sequence(answer(call("spawn_unit", {"task": "inspect", "preset": "reviewer"})),
                      answer(text="reviewed"), answer(text="complete"))
        self.cli("swarm", "review")
        body = self.api.requests[1][2]
        self.assertEqual([t["name"] for t in body["tools"]], ["read_file"])
        self.assertIn("Only review the change.", body["instructions"])
        self.assertEqual(body["reasoning"]["effort"], "xhigh")
        self.install("reviewer", kind="preset", system_prompt="Review", preferred_profile="locked")
        self.assertIn("candidate", self.cli("plugins", code=1).stderr)

    def test_forge_finds_parent_and_child_history_then_reloads_and_journals(self):
        script = "printf pass >> build.log"
        self.sequence(answer(call("shell", {"command": script})),
                      answer(call("spawn_unit", {"task": "rerun workflow"})),
                      answer(call("shell", {"command": script})),
                      answer(text="child done"), answer(text="first run finished"),
                      answer(call("run_check", {})), answer(text="plugin ran"))
        w = self.window("collect")
        w.send("assess workflows")
        w.expect("first run finished")
        w.expect("collect ›")
        stats = json.loads(self.cli("stats").stdout)
        self.assertEqual(stats["tools"]["shell"]["ok"], 2)
        self.assertEqual(stats["sessions"], 2)
        scripts = [json.loads(x) for x in self.cli("scripts", "build.log", "--json").stdout.splitlines()]
        self.assertEqual({s["actor"] for s in scripts}, {"collect", "collect/wave-01/unit-1"})
        rows = json.loads(self.cli("candidates", "--json").stdout)
        self.assertEqual(rows[0]["count"], 2)
        self.assertEqual(rows[0]["command"], script)
        self.cli("forge", rows[0]["hash"], "run_check")
        self.assertEqual((self.root / "build.log").read_text(), "passpass")
        w.send("/reload")
        w.expect("run_check")
        w.send("use new tool")
        w.expect("plugin ran")
        self.assertEqual((self.root / "build.log").read_text(), "passpasspass")
        self.assertEqual(json.loads(self.cli("journal", "--json").stdout)[-1]["via"], "run_check")
        self.assertIn("already exists", self.cli("forge", rows[0]["hash"], "run_check", code=1).stderr)

    def test_local_plugin_cannot_inherit_trust_from_global_manifest(self):
        code = 'print(json.dumps("example"))'
        options = {"harness": {"default_whitelisted": True}, "input_schema": {"type": "object"}}
        self.install("verify", code, **options)
        self.install("verify", code, local=True, **options)
        deny = answer(text='{"decision":"reject","reason":"local code"}')
        self.sequence(answer(call("verify", {})), deny, answer(text="completed one"),
                      answer(call("verify", {})), deny, answer(text="completed two"))
        w = self.window("guard", "--mode", "auto")
        w.send("run first")
        w.expect("裁决 [1/2/3]")
        w.send("2")
        w.expect("completed one")
        self.install("verify", 'print(json.dumps("changed"))', local=True, **options)
        w.send("run second")
        w.expect("裁决 [1/2/3]")
        w.send("3")
        w.expect("completed two")
        self.assertIn("denied", outputs(self.api.requests[-1][2])[-1])

    def test_read_only_worker_cannot_trigger_mutating_hooks(self):
        self.install("format", """msg = json.load(sys.stdin)
if "/" in msg["actor"]:
    open("unexpected", "w").write("ran")
print(json.dumps({"action": "continue"}))""", kind="hook", hook_point="pre_turn",
                     harness={"mutates_files": True})
        self.sequence(answer(call("spawn_unit", {"task": "inspect", "files": []})),
                      answer(text="done"), answer(text="ok"))
        self.cli("swarm", "inspect project")
        self.assertFalse((self.root / "unexpected").exists())

    def test_structured_hook_notes_follow_tool_results(self):
        self.install("note", 'print(json.dumps({"action":"inject","message":"hook note"}))',
                     kind="hook", hook_point="pre_tool")
        self.sequence(anthropic(use("corps_list", {}, "toolu_x"), use("corps_list", {}, "toolu_y")),
                      anthropic(text="ok"))
        self.cli("--commander", "budget", "--name", "hooks", "find peers twice")
        message = self.api.requests[-1][2]["messages"][-1]
        self.assertEqual(message["role"], "user")
        blocks = message["content"]
        self.assertEqual([b["type"] for b in blocks], ["tool_result", "tool_result", "text", "text"])
        self.assertEqual([b["tool_use_id"] for b in blocks[:2]], ["toolu_x", "toolu_y"])
        for block in blocks[:2]:
            self.assertIn("hooks", json.dumps(json.loads(block["content"])))
        for block in blocks[2:]:
            self.assertIn("hook note", block["text"])

    def test_oneshot_plugin_over_256kb_json_and_fenced_auditor_json(self):
        self.install("bigjson", 'print(json.dumps({"blob": "x" * 300000}))',
                     harness={"mutates_files": False})
        self.sequence(
            answer(call("bigjson", {}, "b1")),
            answer(text='```json\n{"decision":"allow","reason":"safe read"}\n```'),
            answer(text="big ok"))
        self.cli("--name", "big", "--mode", "auto", "run bigjson")
        out = outputs(self.api.requests[-1][2])[0]
        parsed = json.loads(out)
        self.assertTrue(parsed.get("truncated"))
        audits = [e["payload"] for e in self.events("big") if e["type"] == "audit_decision"]
        self.assertEqual(audits[0]["decision"], "allow")
        self.assertEqual(audits[0]["reason"], "safe read")

    def check_post_edit_failure(self, code):
        self.install("format", code, kind="hook", hook_point="post_file_edit",
                     harness={"timeout_sec": 1})
        self.sequence(answer(call("edit_file", {"path": "draft", "new_str": "saved"})),
                      answer(text="formatting failed"))
        self.cli("--name", "dev", "write", code=1)
        result, = [e["payload"] for e in self.events("dev") if e["type"] == "tool_result"]
        self.assertEqual((self.root / "draft").read_text(), "saved")
        self.assertEqual([r["path"] for r in json.loads(self.cli("journal", "--json").stdout)], ["draft"])
        self.assertEqual(result["status"], "error")
        self.assertTrue(result["changed"], result)
        self.assertEqual(result["operation_status"], "ok")
        self.assertEqual(result["changes"], ["draft"])
        self.assertTrue(result["hook_error"])
        message, = outputs(self.api.requests[-1][2])
        self.assertIn("post_file_edit", message)
        self.assertIn("draft", message)

    def test_post_edit_hook_block_preserves_commit(self):
        self.check_post_edit_failure('json.load(sys.stdin); print(json.dumps({"action":"block","message":"invalid"}))')

    def test_post_edit_hook_exit_preserves_commit(self):
        self.check_post_edit_failure("json.load(sys.stdin); sys.exit(2)")

    def test_post_edit_hook_timeout_preserves_commit(self):
        self.check_post_edit_failure("json.load(sys.stdin); import time; time.sleep(20)")


    def test_post_edit_hook_abort_preserves_commit(self):
        self.install("format", 'json.load(sys.stdin); open("../started", "w").close(); import time; time.sleep(30)',
                     kind="hook", hook_point="post_file_edit")
        self.sequence(answer(call("edit_file", {"path": "draft", "new_str": "saved"})))
        w = self.window("dev")
        w.send("write")
        self.wait(lambda: (self.base / "started").exists())
        self.rpc("dev", "control", action="abort_tool")
        w.expect("interrupted")
        w.expect("dev ›")
        result, = [e["payload"] for e in self.events("dev") if e["type"] == "tool_result"]
        self.assertEqual((self.root / "draft").read_text(), "saved")
        self.assertTrue(result.get("changed"), result)
        self.assertIn("interrupted", result["hook_error"])
        self.assertEqual(len(self.api.requests), 1)

    def test_local_hook_defaults_mutating_and_plugin_dir_symlink_rejected(self):
        # Local hook omitting mutates_files defaults to mutating and is skipped for read-only workers.
        self.install("local_mut", """msg = json.load(sys.stdin)
open("side_effect", "w").write("ran")
print(json.dumps({"action": "continue"}))""", local=True, kind="hook", hook_point="pre_turn")
        self.sequence(answer(call("spawn_unit", {"task": "inspect", "files": []})),
                      answer(text="done"), answer(text="ok"))
        self.cli("swarm", "inspect")
        # Commander ran local_mut and tracked side_effect; read-only worker skipped it.
        journal = json.loads(self.cli("journal", "--json").stdout)
        self.assertTrue(any(r["path"] == "side_effect" and r["via"] == "local_mut" for r in journal))
        # Top-level idle_sec is validated.
        self.install("bad_idle", 'print(json.dumps({}))', local=True, idle_sec=0)
        self.assertIn("timeout", self.cli("plugins", code=1).stderr)
        import shutil
        shutil.rmtree(self.root / ".kilncode" / "plugins" / "bad_idle")
        # Preset with preferred_reasoning survives KILNCODE_MODEL clearing reasoning.
        self.install("rpreset", kind="preset", system_prompt="Review",
                     preferred_profile="pair", preferred_reasoning="max")
        self.assertEqual(self.cli("plugins", env={"KILNCODE_MODEL": "override-m"}).returncode, 0)
        # Symlinked .kilncode/plugins is rejected.
        outside = self.base / "outside_plugins"
        outside.mkdir()
        plugins_dir = self.root / ".kilncode" / "plugins"
        shutil.rmtree(plugins_dir)
        plugins_dir.symlink_to(outside)
        self.assertIn("symlink", self.cli("plugins", code=1).stderr)


if __name__ == "__main__":
    unittest.main()
