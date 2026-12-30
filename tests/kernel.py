"""The public executable, two upstream protocols, and resumable event history."""
import fcntl
import json
import os
from pathlib import Path
import signal
import subprocess
import unittest

from kernel_extra import KernelExtraTests
from support import BIN, CLI, KEY, answer, anthropic, call, completed, outputs, profiles, mock_routes, stream, use


class Kernel(CLI, KernelExtraTests):
    def setUp(self):
        super().setUp()
        self.data = profiles(self.env["KILNCODE_BASE_URL"])
        self.config(self.data)

    def test_collaboration_commands_preserve_multiline_paste(self):
        self.cli("run", "--name", "peer", "initial")
        win = self.window("author")
        space = next(p for p in (self.home / "workspaces").iterdir() if p.is_dir())
        for command in ("/msg peer", "/urgent peer", "@peer", "/post"):
            with self.subTest(command=command):
                body = command + " 标题\n\n第二行 完整约束"
                win.send("\033[200~" + command + " " + body + "\033[201~")
                win.expect("已排队" if command != "/post" else "已发送到战情板")
                path = ("blackboard.jsonl" if command == "/post" else "run/peer.inbox.jsonl")
                self.assertEqual(json.loads((space / path).read_text().splitlines()[-1])["content"],
                                 body)

    def test_role_pools_layering_and_invalid_defaults(self):
        self.assertIn("kilncode 1.", self.cli("--version").stdout)
        self.assertIn("unknown option", self.cli("--nonsense", code=1).stderr)
        self.config({"roles": {"commander": {"default_reasoning": "max"}}}, local=True)
        route = json.loads(self.cli("models").stdout)
        self.assertEqual(route["routing"]["commander"]["reasoning_level"], "max")
        self.assertIsNone(route["routing"]["executor"]["reasoning_level"])
        self.assertEqual(route["candidates"]["commander"][0]["levels"], ["high", "max"])
        self.assertIn("high, max", self.cli("run", "--commander-effort", "low", "stop", code=1).stderr)
        self.assertIn("candidate", self.cli("run", "--executor", "locked", "stop", code=1).stderr)
        self.assertIn("missing KILNCODE_API_KEY", self.cli("run", "no key", code=1,
                                                            env={"KILNCODE_API_KEY": ""}).stderr)
        for layer in [
            {"roles": {"commander": {"default_reasoning": "low"}}},
            {"roles": {"auditor": {"reasoning": "high"}}},
            {"roles": {"executor": {"default": "locked"}}},
            {"profiles": {"pair": {"reasoning": {"default": "max", "levels": []}}}},
            {"profiles": {"pair": {"reasoning": {"levels": [{"id": "a"}, {"id": "a"}]}}}},
            {"swarm": {"max_depth": 3}},
            {"retry": {"max_attempts": 9}},
        ]:
            self.config(layer, local=True)
            self.cli("models", code=1)
        # F-12: untrusted workspace config cannot mutate existing profile model.
        self.config({"profiles": {"pair": {"model": "new-service"}}}, local=True)
        self.assertIn("workspace config", self.cli("models", code=1).stderr)
        # Trusted workspace can still override model (which clears reasoning schema).
        trusted_cfg = dict(self.data, trusted_workspaces=[str(self.root)])
        self.config(trusted_cfg)
        self.assertIsNone(json.loads(self.cli("models").stdout)["routing"]["commander"]["reasoning_level"])
        self.assertEqual(self.api.requests, [])

    def test_live_selection_is_local_and_profile_driven(self):
        win = self.window("iron", "--commander-effort", "max", "--executor", "pair")
        win.send("/effort commander low")
        win.expect("high, max")
        self.assertEqual(self.rpc("iron")["routing"]["commander"]["reasoning_level"], "max")
        win.send("/use commander locked")
        win.expect("自动对齐")
        win.send("/effort commander")
        win.expect("锁定")
        r = self.rpc("iron", "switch_model", role="commander", profile="fast")
        self.assertIsNone(r["reasoning_level"])
        self.assertTrue(r["adjusted"])
        self.assertIn("不支持", self.cli("rpc", "iron", json.dumps(
            {"op": "set_reasoning", "role": "commander", "reasoning_level": "off"}), code=1).stderr)
        self.rpc("iron", "set_reasoning", role="executor", reasoning_level="max")
        self.assertFalse(self.api.requests)
        win.send("demo")
        win.expect("成功")
        win.exit()
        self.assertNotIn("reasoning", self.api.requests[0][2])
        self.cli("resume", "iron", "continue")
        self.assertEqual(self.api.requests[1][2]["model"], "none")
        self.assertEqual(self.rows()[0]["routing"]["executor"]["reasoning_level"], "max")
        self.assertEqual(len([e for e in self.events() if e["type"] == "model_switch"]), 3)

    def test_cross_protocol_replay_stream_and_exact_context(self):
        path = self.root / "中文.md"
        self.sequence(
            completed({"type": "reasoning", "summary": [], "encrypted_content": "opaque-r"},
                      call("edit_file", {"path": path.name, "new_str": "one\n"}, "call_11")),
            completed(text="第一步完成"),
            stream({"type": "message_start", "message": {"role": "assistant", "usage": {"input_tokens": 100}}},
                   {"type": "content_block_start", "index": 0, "content_block": {"type": "thinking", "thinking": ""}},
                   {"type": "content_block_delta", "index": 0, "delta": {"type": "thinking_delta", "thinking": "opaque-a"}},
                   {"type": "content_block_delta", "index": 0, "delta": {"type": "signature_delta", "signature": "sig"}},
                   {"type": "content_block_stop", "index": 0},
                   {"type": "content_block_start", "index": 1, "content_block": use("read_file", {}, "toolu_2")},
                   {"type": "content_block_delta", "index": 1,
                    "delta": {"type": "input_json_delta", "partial_json": json.dumps({"path": path.name})}},
                   {"type": "content_block_stop", "index": 1},
                   {"type": "message_delta", "delta": {"stop_reason": "tool_use"}, "usage": {"output_tokens": 23}},
                   {"type": "message_stop"}),
            anthropic(use("edit_file", {"path": path.name, "old_str": "one", "new_str": "two"}, "toolu_3")),
            anthropic(text="第二步完成"),
            answer(text="第三步完成"))
        w = self.window("forge", "--commander-effort", "max")
        w.send("create")
        w.expect("第一步完成")
        w.expect("forge ›")
        w.send("/use commander budget")
        w.expect("自动对齐")
        w.send("update")
        w.expect("第二步完成")
        w.expect("forge ›")
        w.send("/use commander pair high")
        w.expect("pair (high)")
        w.send("report")
        w.expect("第三步完成")
        w.expect("forge ›")
        w.exit()
        self.assertEqual(path.read_text(), "two\n")
        req = self.api.requests
        self.assertEqual([r[0] for r in req], ["/v1/responses"] * 2 + ["/v1/messages"] * 3 + ["/v1/responses"])
        self.assertEqual(req[0][1]["Authorization"], "Bearer " + KEY)
        self.assertEqual(req[0][2]["reasoning"], {"effort": "xhigh", "summary": "auto"})
        self.assertIn("opaque-r", json.dumps(req[1][2]))
        body = req[2][2]
        self.assertEqual(req[2][1]["x-api-key"], KEY)
        self.assertGreater(body["max_tokens"], 8500)
        self.assertNotIn("top_p", body)
        self.assertNotIn("temperature", body)
        self.assertNotIn("opaque-r", json.dumps(body))
        self.assertTrue(all("input_schema" in t and "parameters" not in t for t in body["tools"]))
        blocks = [item for m in body["messages"] for item in m["content"]]
        uid = next(b["id"] for b in blocks if b["type"] == "tool_use")
        self.assertTrue(uid.startswith("toolu_"))
        self.assertEqual(uid, next(b["tool_use_id"] for b in blocks if b["type"] == "tool_result"))
        self.assertIn("opaque-a", json.dumps(req[3][2]))
        self.assertNotIn("opaque-a", json.dumps(req[-1][2]))
        self.assertEqual(len(outputs(req[-1][2])), 3)
        for i, (_, _, body) in enumerate(req):
            self.assertEqual(self.context("forge", i + 1), body)
        events = self.events()
        self.assertEqual([e["seq"] for e in events], list(range(1, len(events) + 1)))
        self.assertNotIn(KEY, json.dumps(events))

    def test_five_failures_halt_and_explicit_resume(self):
        self.sequence((429, {"error": "limit"}), (502, {}), (500, {}), b'data: {"type":',
                      stream({"type": "response.output_item.done", "item": call(
                          "edit_file", {"path": "unsafe", "new_str": "not reached"})}),
                      answer(text="recovered"))
        self.assertIn("HALTED", self.cli("run", "--name", "red", "keep work", code=3).stderr)
        self.assertFalse((self.root / "unsafe").exists())
        self.assertEqual(len(self.api.requests), 5)
        row = self.rows()[0]
        self.assertFalse(row["online"])
        self.assertEqual(row["status"], "halted")
        events = self.events("red")
        self.assertEqual(events[-1]["type"], "corps_halted")
        self.assertEqual([e["payload"]["attempt"] for e in events if e["type"] == "upstream_retry"],
                         [1, 2, 3, 4, 5])
        self.assertIn("recovered", self.cli("resume", "red").stdout)
        self.assertTrue(all(body == self.api.requests[0][2] for _, _, body in self.api.requests))
        self.assertEqual(self.rows()[0]["label"], row["label"])
        self.assertEqual(self.rows()[0]["status"], "idle")
        self.assertEqual([e["type"] for e in self.events()].count("user_input"), 1)
        self.sequence((400, {"error": {"message": "invalid input " + KEY}}))
        self.cli("run", "bad request", code=1)
        self.assertEqual(len(self.api.requests), 7)

    def test_compaction_preserves_raw_data_and_repairs_crash_tail(self):
        high = answer(text="preserve this")
        high["usage"]["input_tokens"] = 180000
        self.sequence(high, answer(text="replayed"), answer(text="after crash"))
        self.cli("run", "--name", "blue", "initial prompt")
        events = self.events()
        self.assertEqual(events[-1]["type"], "compaction")
        self.assertEqual(events[-1]["payload"]["trigger"], "threshold")
        self.cli("resume", "blue", "another prompt")
        self.assertIn("Earlier context summary", self.api.requests[1][2]["input"][0]["content"])
        self.assertEqual(self.events()[:len(events)], events)
        session = Path(json.loads(self.cli("sessions", "--json").stdout)[0]["file"])
        with session.open("a") as out:
            e = dict(self.events()[-1])
            e.update(type="tool_call", seq=e["seq"] + 1, payload={
                "call_id": "call_99", "name": "shell", "arguments": {"command": "exit 2"}})
            out.write(json.dumps(e) + '\n{"unexpected')
        self.cli("resume", "blue", "resume now")
        self.assertIn("Interrupted", outputs(self.api.requests[-1][2])[0])
        self.assertTrue(any(e["payload"].get("synthetic") for e in self.events()))
        self.assertEqual(next(session.parent.glob("*.partial")).read_text(), '{"unexpected')
        w = self.window("blue", resume=True)
        w.send("/compact")
        w.expect("已追加压缩")
        w.exit()
        self.assertEqual(self.events()[-1]["payload"]["trigger"], "manual")

    def test_secret_redaction_across_stream_frames_and_shell(self):
        self.sequence(stream({"type": "response.output_text.delta", "delta": KEY[:8]},
                             {"type": "response.output_text.delta", "delta": KEY[8:]},
                             {"type": "response.completed", "response": answer(text=KEY)}),
                      answer(call("shell", {"command": "printenv KILNCODE_API_KEY || echo removed"})),
                      answer(text="ok"))
        self.assertIn("[REDACTED]", self.cli("run", "one").stdout)
        self.cli("run", "two")
        self.assertIn("removed", outputs(self.api.requests[-1][2])[0])
        for path in self.home.rglob("*"):
            if path.is_file():
                self.assertNotIn(KEY.encode(), path.read_bytes(), path)

    def test_indexed_tool_deltas_require_a_completed_boundary(self):
        item = dict(call("edit_file", {}), arguments="", status="in_progress")
        chunks = [
            {"type": "response.output_item.added", "output_index": 0, "item": item},
            {"type": "response.function_call_arguments.delta", "output_index": 0, "delta": '{"path":"added",'},
            {"type": "response.function_call_arguments.delta", "output_index": 0, "delta": '"new_str":"created"}'},
        ]
        end = {"type": "response.completed", "response": answer()}
        self.sequence(stream(*chunks, end),
                      stream(*chunks, {"type": "response.function_call_arguments.done", "output_index": 0}, end),
                      answer(text="ready"))
        self.cli("run", "try delta input")
        self.assertEqual((self.root / "added").read_text(), "created")
        events = [e["type"] for e in self.events()]
        self.assertEqual(events.count("upstream_retry"), 1)
        self.assertEqual(events.count("file_mutation"), 1)

    def test_workspace_paths_edits_modes_and_no_blind_retry(self):
        path = self.root / "script.sh"
        path.write_text("#!/bin/sh\necho old\n")
        path.chmod(0o755)
        (self.root / "unsafe").symlink_to(self.base)
        self.sequence(answer(call("read_file", {"path": "../outside"}, "a"),
                             call("read_file", {"path": ".env"}, "b"),
                             call("edit_file", {"path": "unsafe/unwanted", "new_str": "bad"}, "c"),
                             call("edit_file", {"path": "script.sh", "old_str": "old", "new_str": "new"}, "d")),
                      answer(text="blocked"))
        self.cli("run", "invalid", code=1)
        self.assertFalse((self.base / "unwanted").exists())
        self.assertEqual(path.read_text(), "#!/bin/sh\necho old\n")
        out = outputs(self.api.requests[1][2])
        self.assertIn("outside", out[0])
        self.assertIn("outside", out[1])
        self.assertIn("symbolic", out[2])
        self.assertIn("read_file required", out[3])
        self.sequence(answer(call("read_file", {"path": "script.sh"})),
                      answer(call("edit_file", {"path": "script.sh", "old_str": "old", "new_str": "new"})),
                      answer(text="done"))
        self.cli("run", "--name", "edit", "update")
        self.assertEqual(path.stat().st_mode & 0o777, 0o755)
        self.assertIn("echo new", path.read_text())
        body = self.api.requests[-1][2]
        ids = [i["call_id"] for i in body["input"] if i.get("type") == "function_call"]
        results = [i["call_id"] for i in body["input"] if i.get("type") == "function_call_output"]
        self.assertEqual(ids, results)
        self.assertEqual(len(set(ids)), 2)
        self.cli("rollback", "edit")
        self.assertEqual(path.read_text(), "#!/bin/sh\necho old\n")
        self.assertEqual(path.stat().st_mode & 0o777, 0o755)

    def test_context_threshold_counts_provider_cache_once(self):
        msg = anthropic(text="cache test")
        msg["usage"].update(cache_read_input_tokens=145000, cache_creation_input_tokens=18000)
        res = answer(text="cache test")
        res["usage"].update(input_tokens=100000, input_tokens_details={"cached_tokens": 85000})
        self.sequence(msg, res)
        self.cli("run", "--commander", "budget", "--name", "a", "one")
        self.cli("run", "--commander", "pair", "--name", "b", "two")
        self.assertEqual(self.events("a")[-1]["type"], "compaction")
        self.assertEqual(self.events("a")[-2]["token_usage"]["input"], 163011)
        self.assertEqual(self.events("b")[-1]["type"], "assistant_output")
        self.assertEqual(self.events("b")[-1]["token_usage"]["input"], 100000)
        self.assertEqual(self.rows("b")[0]["context"]["used"], 100003)
        self.cli("resume", "b")
        self.assertEqual(self.rows("b")[0]["context"]["used"], 100003)
        self.assertEqual(len(self.api.requests), 2)

    def test_auto_compaction_preserves_current_task_verbatim(self):
        self.config({"profiles": {"pair": {"context_limit": 8192, "compact_ratio": .8}}}, local=True)
        prompt = "keep this whole task\n" + "x" * 22100 + "\nUNIQUE CONSTRAINT AT THE END"
        self.cli("run", "--name", "fresh", prompt)
        self.assertEqual(self.api.requests[0][2]["input"][-1]["content"], prompt)
        self.assertEqual(self.context("fresh", 1), self.api.requests[0][2])
        self.cli("run", "--name", "history", "first")
        self.cli("resume", "history", prompt)
        self.assertEqual(self.api.requests[-1][2]["input"][-1]["content"], prompt)
        self.assertTrue(any(e["type"] == "compaction" for e in self.events("history")))
        self.assertIn("context_limit", self.cli("run", "x" * 38000, code=1).stderr)
        self.assertEqual(len(self.api.requests), 3)

    def test_misreported_token_usage_does_not_disable_compaction(self):
        self.config({"profiles": {"pair": {"context_limit": 8192, "compact_ratio": .8}}}, local=True)
        data = "payload " * 1200
        (self.root / "log.txt").write_text(data)
        # The fixture claims seven input tokens no matter how many large results it receives.
        self.sequence(*(answer(call("read_file", {"path": "log.txt"}, f"read_{i}")) for i in range(16)),
                      answer(text="reviewed"), answer(text="continued"))
        self.cli("run", "--name", "rolling", "retain this exact constraint")
        self.cli("resume", "rolling", "verify again")
        events = self.events("rolling")
        self.assertGreaterEqual(sum(e["type"] == "compaction" for e in events), 4)
        self.assertEqual(sum(e["type"] == "tool_result" and data in e["payload"]["content"]
                             for e in events), 16)
        for i, (_, _, body) in enumerate(self.api.requests, 1):
            self.assertLess(len(json.dumps(body, ensure_ascii=False)), 8192 * 4)
            if i <= 17:
                self.assertIn("retain this exact constraint", str(body["input"]))
            if i in (2, 9, 17, 18):
                self.assertEqual(self.context("rolling", i), body)
        # Actual billing data remains verbatim in the event log and stats.
        stats = json.loads(self.cli("stats").stdout)
        self.assertEqual(stats["profiles"]["pair / high"]["input"], len(self.api.requests) * 7)

    def test_provider_auth_fallbacks_custom_schemes_and_sprite_connectors(self):
        url = self.env["KILNCODE_BASE_URL"]
        # 1. Custom YAML can explicitly opt into an environment fallback.
        custom_home = self.base / "defaults-home"
        custom_home.mkdir()
        (custom_home / "config.yaml").write_text(json.dumps(mock_routes(url)))
        fallback_env = {"KILNCODE_HOME": str(custom_home), "KILNCODE_API_KEY": None,
                        "KILNCODE_BASE_URL": None, "ANTHROPIC_AUTH_TOKEN": "mock-fallback-tok-1234",
                        "KILN_BASE_URL": url}
        self.sequence(answer(text="fallback ok"))
        self.assertIn("fallback ok", self.cli("run", "hello", env=fallback_env).stdout)
        self.assertEqual(self.api.requests[-1][1]["Authorization"], "Bearer mock-fallback-tok-1234")
        self.sequence(anthropic(text="msg fallback ok"))
        self.assertIn("msg fallback ok",
                      self.cli("run", "--commander", "flash-messages", "hello", env=fallback_env).stdout)
        self.assertEqual(self.api.requests[-1][0], "/v1/messages")
        self.assertEqual(self.api.requests[-1][1]["Authorization"], "Bearer mock-fallback-tok-1234")
        self.assertIsNone(self.api.requests[-1][1].get("x-api-key"))
        # Explicit empty KILNCODE_API_KEY still fails instead of falling back.
        self.cli("run", "blocked", code=1, env={**fallback_env, "KILNCODE_API_KEY": ""})

        # 2. Custom header, query, header_envs, custom endpoint_path, and inline secret rejection.
        bad = {"profiles": {"bad": {"protocol": "openai_responses", "model": "m",
                                    "base_url": url, "api_key": "forbidden"}}}
        self.config(bad, local=True)
        self.cli("models", code=1)
        bad_kind = {"profiles": {"bad": {"protocol": "openai_responses", "model": "m",
                                         "base_url": url, "auth": {"kind": "oauth_magic"}}}}
        self.config(bad_kind, local=True)
        self.assertIn("unsupported auth kind", self.cli("models", code=1).stderr)

        cfg = profiles(url)
        cfg["profiles"]["hdr"] = {
            "protocol": "anthropic_messages", "model": "custom-m", "base_url": url,
            "endpoint_path": "/custom/msg",
            "auth": {"kind": "api_key", "scheme": "header", "api_key_envs": ["MOCK_GW_KEY"],
                     "header": "X-Custom-Key", "prefix": "",
                     "headers": {"X-App": "kiln"},
                     "header_envs": {"X-Org": "MOCK_ORG_KEY"}}}
        cfg["profiles"]["qry"] = {
            "protocol": "openai_responses", "model": "query-m", "base_url": url,
            "append_v1": False,
            "auth": {"kind": "api_key", "scheme": "query", "api_key_envs": ["MOCK_GW_KEY"],
                     "query_param": "token"}}
        cfg["profiles"]["auto_tok"] = {
            "protocol": "anthropic_messages", "model": "auto-tok-m", "base_url": url,
            "auth": {"kind": "api_key", "scheme": "auto", "api_key_envs": ["MOCK_AUTH_TOKEN"]}}
        cfg["profiles"]["sprite_direct"] = {
            "protocol": "openai_responses", "model": "sp-m",
            "auth": {"kind": "sprite_connector", "provider": "openrouter",
                     "connection_id": "conn_1", "gateway_url": url + "/gw"}}
        cfg["profiles"]["sprite_auto"] = {
            "protocol": "anthropic_messages", "model": "sp-a", "base_url": "auto",
            "auth": {"kind": "sprite_connector", "provider": "anthropic", "discover": True,
                     "gateway_url": url + "/gw", "api_version": "2026-12-01"}}
        cfg["roles"]["commander"]["candidates"].extend(["hdr", "qry", "auto_tok", "sprite_direct", "sprite_auto"])
        self.config(cfg)
        (self.root / ".kilncode/config.yaml").unlink()
        self.api.get_respond = lambda path, hdrs: (200, {"connectors": [
            {"provider": "anthropic", "connected": True, "gateway_base_url": url + "/auto-gw"}]})
        self.sequence(anthropic(text="hdr ok"), answer(text="qry ok"),
                      anthropic(text="auto tok ok"),
                      answer(text="sprite direct ok"), anthropic(text="sprite auto ok"))
        extra_env = {"MOCK_GW_KEY": "mock-gw-secret-999", "MOCK_ORG_KEY": "mock-org-secret-888",
                     "MOCK_AUTH_TOKEN": "mock-auto-tok-777"}
        self.cli("run", "--commander", "hdr", "t1", env=extra_env)
        p, h, _ = self.api.requests[-1]
        self.assertEqual(p, "/custom/msg")
        self.assertEqual(h["X-Custom-Key"], "mock-gw-secret-999")
        self.assertEqual(h["X-Org"], "mock-org-secret-888")
        self.assertEqual(h["X-App"], "kiln")
        self.assertIsNone(h.get("Authorization"))
        self.cli("run", "--commander", "qry", "t2", env=extra_env)
        self.assertEqual(self.api.requests[-1][0], "/responses?token=mock-gw-secret-999")
        self.cli("run", "--commander", "auto_tok", "t2b", env=extra_env)
        p, h, _ = self.api.requests[-1]
        self.assertEqual(p, "/v1/messages")
        self.assertEqual(h["Authorization"], "Bearer mock-auto-tok-777")
        self.assertIsNone(h.get("x-api-key"))
        self.cli("run", "--commander", "sprite_direct", "t3")
        p, h, _ = self.api.requests[-1]
        self.assertEqual(p, "/gw/openrouter/conn_1/v1/responses")
        self.assertIsNone(h.get("Authorization"))
        self.cli("run", "--commander", "sprite_auto", "t4")
        p, h, _ = self.api.requests[-1]
        self.assertEqual(p, "/auto-gw/v1/messages")
        self.assertEqual(h["Sprites-Api-Version"], "2026-12-01")
        self.assertIsNone(h.get("x-api-key"))
        # Verify secrets are redacted from all persisted session files.
        for f in self.home.rglob("*"):
            if f.is_file():
                blob = f.read_bytes()
                self.assertNotIn(b"mock-gw-secret-999", blob)
                self.assertNotIn(b"mock-org-secret-888", blob)
                self.assertNotIn(b"mock-auto-tok-777", blob)

    def test_encrypted_reasoning_include_and_compaction_goal_plus_error_tail(self):
        self.config({"profiles": {"pair": {"context_limit": 8192, "compact_ratio": .8}}}, local=True)
        # Verify OpenAI Responses with active reasoning requests encrypted_content, 16384 ceiling,
        # and exact tail error + active_task preservation when compaction runs after tool failure.
        self.sequence(
            answer(call("shell", {"command": "i=0; while [ $i -lt 50 ]; do echo compile progress $i; i=$((i+1)); done; echo FATAL_TAIL_ERROR_MARKER; exit 1"})),
            dict(answer(text="finished"), usage={"input_tokens": 7000, "output_tokens": 100}),
            answer(text="continued"))
        goal = "UNIQUE_END_OF_TURN_GOAL_MARKER"
        self.cli("run", "--name", "tail", goal, code=1)
        first_body = self.api.requests[0][2]
        self.assertEqual(first_body.get("include"), ["reasoning.encrypted_content"])
        self.assertEqual(first_body.get("max_output_tokens"), 16384)
        events = self.events("tail")
        comp = next(e for e in events if e["type"] == "compaction")
        self.assertEqual(comp["payload"]["active_task"], goal)
        self.assertIn("FATAL_TAIL_ERROR_MARKER", comp["payload"]["summary"])
        # One explicit Messages provider can serve all three roles.
        (self.root / ".kilncode/config.yaml").unlink()
        proto_home = self.base / "proto-home"
        proto_home.mkdir()
        env_ant = {**self.env, "KILNCODE_HOME": str(proto_home)}
        self.cli("provider", "add", "team", "--model", "demo", "--api-key-env", "MOCK_TOKEN",
                 "--base-url", self.env["KILNCODE_BASE_URL"], "--protocol", "messages", env=env_ant)
        models = json.loads(self.cli("models", env=env_ant).stdout)
        self.assertEqual(models["routing"]["commander"]["protocol"], "anthropic_messages")
        self.assertEqual(models["routing"]["executor"]["protocol"], "anthropic_messages")
        self.assertEqual(models["routing"]["auditor"]["protocol"], "anthropic_messages")

    def test_directory_read_crlf_edit_consecutive_rollback_clean_and_slash_errors(self):
        (self.root / "sub").mkdir()
        (self.root / ".env").write_text("SECRET=1\n")
        crlf = self.root / "crlf.txt"
        crlf.write_bytes(b"line1\r\nline2\r\n")
        self.sequence(
            answer(call("read_file", {"path": "."}, "d1"),
                   call("read_file", {"path": "crlf.txt"}, "f1")),
            answer(call("edit_file", {"path": "crlf.txt", "old_str": "line1\nline2", "new_str": "one\ntwo"}, "e1")),
            answer(text="turn1 done"),
            answer(call("read_file", {"path": "crlf.txt"}, "f2")),
            answer(call("edit_file", {"path": "crlf.txt", "old_str": "one\ntwo", "new_str": "alpha\nbeta"}, "e2")),
            answer(text="turn2 done"))
        self.cli("run", "--name", "ux1", "first edit")
        self.assertIn("sub/", outputs(self.api.requests[1][2])[0])
        self.assertNotIn(".env", outputs(self.api.requests[1][2])[0])
        self.assertEqual(crlf.read_bytes(), b"one\r\ntwo\r\n")
        self.cli("resume", "ux1", "second edit")
        self.assertEqual(crlf.read_bytes(), b"alpha\r\nbeta\r\n")
        # Consecutive rollbacks unwind turn 2 then turn 1.
        self.cli("rollback", "ux1")
        self.assertEqual(crlf.read_bytes(), b"one\r\ntwo\r\n")
        self.cli("rollback", "ux1")
        self.assertEqual(crlf.read_bytes(), b"line1\r\nline2\r\n")
        # Slash command errors (/context trailing space, /unknown) must not emit turn_error.
        w = self.window("uxcmd")
        w.send("/context ")
        w.expect("model request step not found")
        w.send("/unknown")
        w.expect("unknown command")
        self.assertIn("cannot clean an online corps", self.cli("clean", "uxcmd", code=1).stderr)
        w.exit()
        self.assertFalse(any(e["type"] == "turn_error" for e in self.events("uxcmd")))
        self.cli("clean", "ux1")
        self.assertEqual([r["corps_id"] for r in self.rows()], ["uxcmd"])

    def test_clean_checks_instance_lock_during_resume(self):
        self.cli("run", "--name", "keep", "first")
        sock = Path(self.rows()[0]["socket"])
        meta, lock = sock.with_suffix(".meta.json"), sock.with_suffix(".lock")
        offline, inode = meta.read_bytes(), lock.stat().st_ino
        self.cli("run", "--name", "old", "obsolete")
        win = self.window("keep", resume=True)
        # Recreate the pre-publication window: resume owns the lock and log,
        # but the last visible snapshot still says offline with pid=0.
        meta.write_bytes(offline)
        self.assertEqual(json.loads(self.cli("clean", "--all", "--json").stdout), {"cleaned": ["old"]})
        self.assertIn("cannot clean", self.cli("clean", "keep", code=1).stderr)
        self.assertTrue(sock.is_socket())
        win.send("continued")
        win.expect("成功")
        win.exit()
        self.assertEqual([e["payload"]["text"] for e in self.events("keep")
                          if e["type"] == "user_input"], ["first", "continued"])
        self.cli("clean", "keep")
        self.assertEqual(lock.stat().st_ino, inode)
        self.assertFalse(self.rows())

    @unittest.skipUnless(hasattr(fcntl, "F_SETLEASE") and Path("/proc/self/fd").is_dir(),
                         "needs Linux file leases and procfs")
    def test_clean_waits_for_resume_to_publish_online(self):
        self.cli("run", "--name", "keep", "first")
        run = Path(self.rows()[0]["socket"]).parent
        log = run.parent / "sessions" / "keep.jsonl"
        names = self.home / "workspaces" / ".names.lock"
        old = signal.signal(signal.SIGIO, signal.SIG_IGN)
        self.addCleanup(signal.signal, signal.SIGIO, old)

        def launch(*args):
            p = subprocess.Popen([BIN, *args], env=self.env, cwd=self.root, stdin=subprocess.DEVNULL,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            self.addCleanup(p.wait, timeout=5)
            self.addCleanup(p.kill)
            return p

        # Stall the real resume in open(log) after it takes both locks. Closing
        # the lease below lets it publish the online snapshot and release names.
        with log.open("r+b") as barrier:
            try:
                fcntl.fcntl(barrier, fcntl.F_SETLEASE, fcntl.F_WRLCK)
            except OSError as exc:
                self.skipTest(f"filesystem does not support file leases: {exc}")
            resume = launch("resume", "keep", "--headless")
            self.wait(lambda: fcntl.fcntl(barrier, fcntl.F_GETLEASE) == fcntl.F_UNLCK)
            clean = launch("clean", "keep")
            fds = Path(f"/proc/{clean.pid}/fd")

            def waiting_or_finished():
                if clean.poll() is not None:
                    return True
                try:
                    return any(fd.readlink() == names for fd in fds.iterdir())
                except FileNotFoundError:
                    # Transient descriptors can close between readdir and readlink.
                    return False

            self.wait(waiting_or_finished)
        self.assertEqual(clean.wait(timeout=5), 1)
        self.assertTrue(self.rpc("keep")["online"])
        self.rpc("keep", "control", action="shutdown")
        self.assertEqual(resume.wait(timeout=5), 0)
        self.assertTrue(self.events("keep"))

    def test_clean_does_not_report_failed_removal_as_success(self):
        self.cli("run", "--name", "keep", "first")
        inbox = Path(self.rows()[0]["socket"]).with_suffix(".inbox.jsonl")
        inbox.mkdir()
        (inbox / "blocker").touch()
        self.assertIn("keep.inbox.jsonl", self.cli("clean", "keep", code=1).stderr)
        self.assertEqual(self.rows()[0]["corps_id"], "keep")
        self.assertTrue(self.events("keep"))
        (inbox / "blocker").unlink()
        inbox.rmdir()
        partial = inbox.with_name(inbox.name + ".saved.partial")
        partial.touch()
        self.assertEqual(json.loads(self.cli("clean", "--all", "--json").stdout), {"cleaned": ["keep"]})
        self.assertFalse(partial.exists())

    def start_paste(self):
        w = self.window("paste")
        os.write(w.master, b"\x1b[200~unfinished")
        # SIGCONT requests a redraw. Wait until the PTY has consumed the paste
        # introducer and text before delivering the signal under test.
        def shown():
            if b"unfinished" in w.buf:
                return True
            w.p.send_signal(signal.SIGCONT)
            return False
        self.wait(shown)
        return w

    def test_interrupted_paste_resets_first_enter(self):
        w = self.start_paste()
        w.p.send_signal(signal.SIGINT)
        w.expect("^C")
        w.send("next task")
        w.expect("成功")
        self.assertEqual([e["payload"]["text"] for e in self.events("paste")
                          if e["type"] == "user_input"], ["next task"])
        self.assertEqual(len(self.api.requests), 1)

    def test_unterminated_paste_does_not_block_shutdown(self):
        w = self.start_paste()
        w.p.terminate()
        try:
            self.assertEqual(w.p.wait(timeout=3), 0)
        except subprocess.TimeoutExpired:
            w.p.kill()
            self.fail("SIGTERM did not leave bracketed paste mode")
        self.assertEqual(self.api.requests, [])

    def test_bracketed_multiline_paste_is_one_task(self):
        w = self.window("paste")
        os.write(w.master, b"\x1b[200~first\nsecond\x1b[201~\r")
        w.expect("成功")
        self.assertEqual([e["payload"]["text"] for e in self.events("paste")
                          if e["type"] == "user_input"], ["first\nsecond"])
        self.assertEqual(len(self.api.requests), 1)

    def test_stdin_cap_flags_null_profile_redact_and_last_actor(self):
        # Misplaced flags fail fast.
        self.assertIn("--all", self.cli("models", "--all", code=1).stderr)
        self.assertIn("--urgent", self.cli("models", "--urgent", code=1).stderr)
        self.assertIn("--port", self.cli("models", "--port", "8080", code=1).stderr)
        # Bounded stdin rejects >128 KiB before launching model calls.
        self.assertIn("128 KiB", self.cli(input="a" * (128 * 1024 + 10), code=1).stderr)
        self.assertEqual(self.api.requests, [])
        # RFC 7396 null deletion removes a profile in global config.
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["unused"] = {"protocol": "openai_responses", "model": "m",
                                     "base_url": self.env["KILNCODE_BASE_URL"],
                                     "api_key_env": "KILNCODE_API_KEY"}
        self.config(cfg)
        cfg["profiles"]["unused"] = None
        self.config(cfg)
        self.cli("models")
        # Redact secret spanning the 1000-byte timeout tail boundary.
        secret = "tok-boundary-secret-123456"
        env = {**self.env, "KILNCODE_API_KEY": secret}
        pad = 1000 - 10
        self.sequence(answer(call("shell", {"command": f"python3 -c 'import sys,time; sys.stdout.write(\"x\"*{pad}+\"{secret}\"); sys.stdout.flush(); time.sleep(5)'",
                                            "timeout_sec": 1})),
                      answer(text="ok"))
        self.cli("run", "--name", "clipsec", "check timeout", env=env, code=1)
        self.assertNotIn(secret, self.cli("show", "clipsec", "--json", env=env).stdout)
        self.assertNotIn(secret[:12], self.cli("show", "clipsec", "--json", env=env).stdout)
        # Literal corps named "last" resolves to itself instead of a newer corps.
        self.sequence(answer(text="from last"), answer(text="from newer"))
        self.cli("run", "--name", "last", "first")
        self.cli("run", "--name", "newer", "second")
        last_ev = json.loads("[" + ",".join(self.cli("show", "last", "--json").stdout.splitlines()) + "]")
        self.assertEqual(last_ev[0]["corps_id"], "last")

    def test_trailing_slash_home_utf8_compaction_and_completed_goal_order(self):
        # Trailing slash on non-existent KILNCODE_HOME must create 0700 dir instead of 0755 self-lock.
        slash_home = str(self.base / "new-slash-home") + "/"
        slash_env = {"KILNCODE_HOME": slash_home}
        self.cli("provider", "add", "lab", "--model", "demo", "--api-key-env", "KILNCODE_API_KEY",
                 "--base-url", self.env["KILNCODE_BASE_URL"], env=slash_env)
        self.cli("run", "--name", "slash", "hi", env=slash_env)
        self.assertEqual((self.base / "new-slash-home").stat().st_mode & 0o777, 0o700)
        # CJK error tail compaction stays valid UTF-8 and completed goal stays chronological.
        self.config({"profiles": {"pair": {"context_limit": 8192, "compact_ratio": .8}}}, local=True)
        cjk_err = "中" * 300 + "结尾错误"
        self.sequence(
            answer(call("shell", {"command": f"python3 -c 'import sys; sys.stdout.write(\"{cjk_err}\"); sys.exit(1)'"})),
            dict(answer(text="已处理第一轮任务"), usage={"input_tokens": 7000, "output_tokens": 100}),
            answer(text="第二轮完成"))
        self.cli("run", "--name", "cjk", "第一轮删除临时文件", code=1)
        events = self.events("cjk")
        comp = next(e for e in events if e["type"] == "compaction")
        self.assertTrue(comp["payload"].get("goal_completed"))
        self.assertNotIn("\ufffd", comp["payload"]["summary"])
        self.cli("resume", "cjk", "第二轮任务")
        inputs = [i["content"] for i in self.api.requests[-1][2]["input"] if i.get("role") == "user"]
        self.assertEqual(inputs[-1], "第二轮任务")
        self.assertFalse(any(c == "第一轮删除临时文件" for c in inputs))
        self.assertIn("第一轮删除临时文件", inputs[0])
        self.assertLess(inputs[0].index("Goal: 第一轮删除临时文件"), inputs[0].index("Answer: 已处理第一轮任务"))

    def test_case_insensitive_private_paths_and_canonical_edits(self):
        (self.root / ".env").write_text("SECRET_TOKEN=never-leak\n")
        (self.root / ".env.prod").write_text("PROD_TOKEN=never-leak\n")
        (self.root / ".env.example").write_text("PUBLIC_SAMPLE=ok\n")
        (self.root / ".git").mkdir()
        (self.root / ".git" / "config").write_text("[core]\n\trepositoryformatversion = 0\n")
        (self.root / ".kilncode").mkdir()
        (self.root / ".kilncode" / "config.yaml").write_text("{}\n")
        (self.root / ".ssh").mkdir()
        (self.root / ".ssh" / "id_ed25519").write_text("private-key\n")
        (self.root / ".gnupg").mkdir()
        (self.root / ".gnupg" / "trustdb.gpg").write_text("gpg\n")
        blocked = [".ENV", ".Env.prod", ".Git/config", ".KILNCODE/config.yaml",
                   ".SSH/id_ed25519", ".GNUPG/trustdb.gpg"]
        calls = [call("read_file", {"path": p}, f"r{i}") for i, p in enumerate(blocked)]
        calls += [call("edit_file", {"path": p, "new_str": "x"}, f"e{i}") for i, p in enumerate(blocked)]
        calls.append(call("read_file", {"path": ".env.example"}, "sample"))
        self.sequence(answer(*calls), answer(text="checked"))
        self.cli("run", "--name", "priv", "check private paths", code=1)
        outs = outputs(self.api.requests[1][2])
        for out in outs[:-1]:
            self.assertIn("outside the allowed workspace", out)
            self.assertNotIn("never-leak", out)
        self.assertIn("PUBLIC_SAMPLE=ok", outs[-1])

        probe = self.root / "CaseProbe.txt"
        probe.write_text("before\n")
        alias = self.root / "caseprobe.txt"
        if alias.exists() and alias.stat().st_ino == probe.stat().st_ino:
            self.sequence(
                answer(call("read_file", {"path": "caseprobe.txt"}, "c1")),
                answer(call("edit_file", {"path": "CASEPROBE.TXT", "old_str": "before", "new_str": "after"}, "c2")),
                answer(text="updated"))
            self.cli("run", "--name", "apfs", "edit through mixed case")
            self.assertEqual(probe.read_text(), "after\n")
            rows = json.loads(self.cli("journal", "apfs", "--json").stdout)
            self.assertEqual([r["path"] for r in rows], ["CaseProbe.txt"])
            self.cli("rollback", "apfs")
            self.assertEqual(probe.read_text(), "before\n")

    def test_no_silent_anthropic_token_fallback_and_auth_env_parity(self):
        url = self.env["KILNCODE_BASE_URL"]
        # F-04 negative: ANTHROPIC_AUTH_TOKEN alone without explicit base_url/auth must NOT
        # silently authenticate against the hardcoded embedded default endpoint.
        clean_home = self.base / "f04-clean-home"
        clean_home.mkdir()
        unconfigured_env = {
            "KILNCODE_HOME": str(clean_home),
            "KILNCODE_API_KEY": None,
            "KILNCODE_BASE_URL": None,
            "KILN_BASE_URL": None,
            "ANTHROPIC_AUTH_TOKEN": "mock-anthropic-tok-9999",
        }
        err = self.cli("run", "hello", code=1, env=unconfigured_env).stderr
        self.assertIn("/provider", err)
        self.assertEqual(self.api.requests, [])
        models = json.loads(self.cli("models", env=unconfigured_env).stdout)
        self.assertEqual(models["routing"], {})

        # F-04 positive: explicitly configuring base_url in ~/.kilncode/config.yaml allows fallback.
        (clean_home / "config.yaml").write_text(json.dumps(mock_routes(url)))
        self.sequence(answer(text="explicit config ok"))
        self.assertIn("explicit config ok", self.cli("run", "hello", env=unconfigured_env).stdout)
        self.assertEqual(self.api.requests[-1][1]["Authorization"], "Bearer mock-anthropic-tok-9999")

        # F-48/effort parity: resolved_auth_env() respects explicitly cleared first key_envs entry.
        cfg = profiles(url)
        cfg["profiles"]["multi"] = {
            "protocol": "openai_responses",
            "model": "m",
            "base_url": url,
            "auth": {"kind": "api_key", "api_key_envs": ["MOCK_FIRST_KEY", "MOCK_SECOND_KEY"]},
        }
        cfg["roles"]["commander"]["candidates"].append("multi")
        cfg["roles"]["commander"]["default"] = "multi"
        self.config(cfg)
        parity_env = {"MOCK_FIRST_KEY": "", "MOCK_SECOND_KEY": "mock-second-5678"}
        route = json.loads(self.cli("models", env=parity_env).stdout)
        self.assertEqual(route["routing"]["commander"]["auth_source"], "MOCK_FIRST_KEY")
        self.assertIn("missing MOCK_FIRST_KEY", self.cli("run", "blocked", code=1, env=parity_env).stderr)


if __name__ == "__main__":
    unittest.main()
