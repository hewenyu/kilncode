"""The public executable, two upstream protocols, and resumable event history."""
import fcntl
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import unittest

from support import BIN, CLI, KEY, answer, anthropic, call, completed, outputs, profiles, mock_routes, stream, use


class Kernel(CLI):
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

    def test_shell_prefixes_block_all_bypass_vectors_and_private_paths(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["corps_defaults"] = {
            "permission_mode": "auto",
            "whitelist": {
                "allowed_tools": ["read_file"],
                "allowed_paths": ["."],
                "shell_prefixes": ["git", "git diff", "git ls-remote", "find .", "rg", "sort", "cat", "echo"],
            },
        }
        self.config(cfg)
        (self.root / "safe.txt").write_text("safe content\n")
        (self.root / ".env").write_text("SECRET=1\n")
        (self.root / ".env.local").write_text("LOCAL_SECRET=2\n")
        (self.root / ".ssh").mkdir()
        (self.root / ".ssh" / "id_rsa").write_text("private\n")
        (self.root / "link_out").symlink_to(self.base)

        bypass_vectors = [
            # F-01: brace expansion / metacharacters rejected in safe_prefix
            "cat {/,}etc/passwd",
            "cat {.en,v}{v,}",
            "git ls-remote {--upload-pack=/tmp/pwn,} .",
            "git ls-remote {--upload-pack=sh,} .",
            # F-02: unambiguous -- long-option prefix abbreviations
            "git ls-remote --upload-p=sh .",
            "git ls-remote --u=sh .",
            "sort --out=target.txt safe.txt",
            "sort --o=target.txt safe.txt",
            "git diff --no-i safe.txt safe.txt",
            "git --exec-p=. status",
            "git --git-d=. status",
            "git --work-t=. status",
            "rg --pr=sh foo",
            "rg --hostname-bin=sh --hyperlink-format=default foo",
            "sort --compress-program=sh safe.txt",
            "sort --comp=sh safe.txt",
            "sort -uo target.txt safe.txt",
            # F-03: rg hidden / ignore / symlink / glob / zip flags
            "rg --hidden foo",
            "rg -uuu foo",
            "rg -L foo",
            "rg -. foo",
            "rg -iL foo",
            "rg -g safe.txt foo",
            "rg --no-ignore foo",
            "rg --no-ignore-vcs foo",
            "rg --follow foo",
            "rg --unrestricted foo",
            "rg --ignore-file safe.txt foo",
            "rg --glob safe.txt foo",
            "rg --search-zip foo",
            "rg -z foo",
            # Existing vectors
            "git ls-remote --upload-pack=/tmp/pwn .",
            "git ls-remote --receive-pack=/tmp/pwn .",
            "sort -o../../.bashrc safe.txt",
            "sort -oout.txt safe.txt",
            "find . -okdir echo {} +",
            "find . -fprint out.txt",
            "find . -fprintf out.txt %p",
            "find . -fls out.txt",
            "git -C /etc status",
            "git -Csub status",
            "git --git-dir /tmp/evil status",
            "git --git-dir=evil status",
            "git --work-tree / status",
            "git --work-tree=/ status",
            "git diff --no-index safe.txt safe.txt",
            "rg foo .env",
            "rg foo .env.local",
            "cat /etc/passwd",
            "cat ../outside",
            "cat ~/.ssh/id_rsa",
            "cat .ssh/id_rsa",
            "cat link_out",
        ]
        safe_cmds = [
            "cat safe.txt",
            "find . -maxdepth 1 -type f",
            "echo #direct_exec_literal",
            "sort --unique safe.txt",
        ]
        audited_cmds = []

        all_calls = [call("shell", {"command": c}, f"b{i}") for i, c in enumerate(bypass_vectors)]
        all_calls += [call("shell", {"command": c}, f"s{i}") for i, c in enumerate(safe_cmds)]
        batches = [all_calls[i:i + 20] for i in range(0, len(all_calls), 20)]
        batch_idx = 0

        def respond(body):
            nonlocal batch_idx
            if body["model"] == "auditor":
                req = json.loads(body["input"][0]["content"])
                audited_cmds.append(req["arguments"]["command"])
                return answer(text='{"decision":"reject","reason":"blocked bypass"}')
            if batch_idx < len(batches):
                chunk = batches[batch_idx]
                batch_idx += 1
                return answer(*chunk)
            return answer(text="done")

        self.api.respond = respond
        w = self.window("secvec")
        w.send("run bypass suite")
        for _ in bypass_vectors:
            w.expect("裁决 [1/2/3]")
            w.send("3 blocked")
        w.expect("done")
        w.exit()

        self.assertEqual(audited_cmds, bypass_vectors)
        events = self.events("secvec")
        audit_sources = [e["payload"]["source"] for e in events if e["type"] == "audit_decision"]
        self.assertEqual(audit_sources.count("model"), len(bypass_vectors))
        self.assertEqual(audit_sources.count("whitelist"), len(safe_cmds))
        results_by_id = {e["payload"]["call_id"]: e["payload"] for e in events if e["type"] == "tool_result"}
        self.assertIn("safe content", results_by_id["s0"]["content"])
        # Direct execvp (not /bin/sh -c) preserves '#direct_exec_literal' instead of treating it as a shell comment.
        self.assertEqual(results_by_id["s2"]["status"], "ok")
        self.assertIn("#direct_exec_literal", results_by_id["s2"]["content"])
        # Safe full long options like --unique remain allowed.
        self.assertEqual(results_by_id["s3"]["status"], "ok")
        self.assertIn("safe content", results_by_id["s3"]["content"])

    def test_config_trust_resume_mode_home_dotfiles_ids_and_cli_flags(self):
        url = self.env["KILNCODE_BASE_URL"]
        # 1. F-14a: resume without --mode must never downgrade global auto to full.
        self.cli("run", "--name", "keepauto", "initial")
        meta_path = Path(self.rows("keepauto")[0]["socket"]).with_suffix(".meta.json")
        meta = json.loads(meta_path.read_text())
        self.assertEqual(meta["permission_mode"], "full")

        # F-48: invalid saved max_concurrent_units rejected on resume.
        bad_meta = dict(meta, max_concurrent_units=999)
        meta_path.write_text(json.dumps(bad_meta))
        self.assertIn("1..32", self.cli("resume", "keepauto", code=1).stderr)
        meta_path.write_text(json.dumps(meta))

        cfg = profiles(url)
        cfg["corps_defaults"] = {
            "permission_mode": "auto",
            "whitelist": {"allowed_tools": ["read_file"], "allowed_paths": ["."], "shell_prefixes": []},
        }
        cfg["profiles"]["private_prof"] = {
            "protocol": "openai_responses",
            "model": "priv-m",
            "base_url": url,
            "api_key_env": "KILNCODE_API_KEY",
        }
        self.config(cfg)
        w = self.window("keepauto", resume=True)
        self.assertEqual(self.rpc("keepauto")["permission_mode"], "auto")
        w.exit()

        # 2. F-14b: untrusted workspace config cannot steer roles to auditor or non-global candidates.
        for bad_role in [
            {"roles": {"commander": {"default": "judge"}}},
            {"roles": {"commander": {"candidates": ["pair", "judge"]}}},
            {"roles": {"executor": {"default": "private_prof"}}},
            {"roles": {"executor": {"candidates": ["fast", "private_prof"]}}},
        ]:
            self.config(bad_role, local=True)
            self.assertIn("workspace config", self.cli("models", code=1).stderr)

        # 3. F-14c: trusted_workspaces rejects relative "." and accepts absolute path.
        local_extra = {
            "profiles": {
                "local_extra": {
                    "protocol": "openai_responses",
                    "model": "loc-m",
                    "base_url": url,
                    "api_key_env": "KILNCODE_API_KEY",
                }
            },
            "roles": {"commander": {"candidates": ["pair", "local_extra"]}},
        }
        self.config(local_extra, local=True)
        cfg["trusted_workspaces"] = ["."]
        self.config(cfg)
        self.assertIn("workspace config", self.cli("models", code=1).stderr)
        cfg["trusted_workspaces"] = [str(self.root)]
        self.config(cfg)
        trusted_models = json.loads(self.cli("models").stdout)
        self.assertIn("local_extra", [c["profile"] for c in trusted_models["candidates"]["commander"]])
        (self.root / ".kilncode/config.yaml").unlink()

        # 4. F-15: running in $HOME where ~/.kilncode/config.yaml == root/.kilncode/config.yaml works
        # even when global config is a symlink with base_url and trusted_workspaces.
        fake_home = self.base / "fake_home"
        (fake_home / ".kilncode").mkdir(parents=True)
        dotfiles_cfg = self.base / "dotfiles-config.yaml"
        dotfiles_cfg.write_text(json.dumps(cfg))
        (fake_home / ".kilncode" / "config.yaml").symlink_to(dotfiles_cfg)
        home_env = {"HOME": str(fake_home), "KILNCODE_HOME": None}
        home_models = json.loads(self.cli("models", cwd=fake_home, env=home_env).stdout)
        self.assertEqual(home_models["routing"]["commander"]["profile"], "pair")

        # 5. F-09: dangling global config symlink is explicitly reported instead of silently ignored.
        dangling_home = self.base / "dangling_home"
        dangling_home.mkdir()
        (dangling_home / "config.yaml").symlink_to(self.base / "does-not-exist.json")
        self.assertIn("dangling symlink",
                      self.cli("models", code=1, env={"KILNCODE_HOME": str(dangling_home)}).stderr)

        # 6. F-16: identifier() rejects leading '-'.
        self.assertIn("invalid corps ID", self.cli("run", "--name", "-bad", "hi", code=1).stderr)
        self.assertIn("invalid corps ID", self.cli("status", "--", "--version", code=1).stderr)
        bad_id_cfg = profiles(url)
        bad_id_cfg["profiles"]["-bad"] = {
            "protocol": "openai_responses", "model": "m", "base_url": url, "api_key_env": "KILNCODE_API_KEY"}
        self.config(bad_id_cfg)
        self.assertIn("invalid profile name", self.cli("models", code=1).stderr)
        self.config(profiles(url))

        # 7. F-48: malformed JSON field types give clean errors (no raw nlohmann exceptions),
        # and early-return CLI commands reject invalid flags.
        for bad_json, expected_msg in [
            ({"profiles": None}, "profiles must be an object"),
            ({"roles": {"commander": {"default_reasoning": 123}}}, "must be a string"),
        ]:
            self.config(bad_json, local=True)
            err = self.cli("models", code=1).stderr
            self.assertIn(expected_msg, err)
            self.assertNotIn("json.exception", err)
        (self.root / ".kilncode/config.yaml").unlink()
        bad_label_cfg = profiles(url)
        bad_label_cfg["profiles"]["pair"]["reasoning"] = {
            "default": "high", "levels": [{"id": "high", "label": 123}]}
        self.config(bad_label_cfg)
        err = self.cli("models", code=1).stderr
        self.assertIn("label must be a string", err)
        self.assertNotIn("json.exception", err)
        self.config(profiles(url))

        self.assertIn("permission mode must be full or auto", self.cli("ui", "--mode", "invalid", code=1).stderr)
        self.assertIn("--mode", self.cli("ui", "--mode", "auto", code=1).stderr)
        self.assertIn("permission mode must be full or auto", self.cli("ls", "--mode", "bogus", "--max-steps", "5", code=1).stderr)
        self.assertIn("--max-steps", self.cli("ls", "--max-steps", "5", code=1).stderr)
        self.assertIn("--port", self.cli("ls", "--port", "0", code=1).stderr)

        # 8. F-60: KILNCODE_HOME="/" rejected; C1 control chars scrubbed while UTF-8 CJK preserved.
        self.assertIn("outside KILNCODE_HOME", self.cli("models", code=1, env={"KILNCODE_HOME": "/"}).stderr)
        self.sequence(answer(text="成功\u009b31mOK"))
        out = self.cli("run", "c1 check").stdout
        self.assertIn("成功?31mOK", out)
        self.assertNotIn("\u009b", out)

    def test_auditor_output_config_glob_boundaries_large_args_and_secret_variants(self):
        url = self.env["KILNCODE_BASE_URL"]
        cfg = profiles(url)
        cfg["profiles"]["anth_judge"] = {
            "protocol": "anthropic_messages",
            "model": "auditor-anth",
            "base_url": url,
            "api_key_env": "KILNCODE_API_KEY",
            "reasoning": {
                "default": "high",
                "levels": [
                    {
                        "id": "high",
                        "wire": {
                            "thinking": {"type": "enabled", "budget_tokens": 1024},
                            "output_config": {"effort": "high"},
                        },
                    }
                ],
            },
        }
        cfg["roles"]["auditor"] = {"profile": "anth_judge", "reasoning": "high"}
        cfg["corps_defaults"] = {
            "permission_mode": "auto",
            "whitelist": {
                "allowed_tools": ["read_file"],
                "allowed_paths": ["src/**/public/*"],
                "shell_prefixes": [],
            },
        }
        self.config(cfg)

        (self.root / "src/a/public/nested").mkdir(parents=True)
        (self.root / "src/a/public/ok.txt").write_text("public ok\n")
        (self.root / "src/a/public/nested/secret.txt").write_text("deep secret\n")

        big_text = "L" * 60000
        auditor_bodies = []

        def respond(body):
            if body["model"] == "auditor-anth":
                auditor_bodies.append(body)
                return anthropic(text='{"decision":"reject","reason":"review needed"}')
            outs = outputs(body)
            if not outs:
                return answer(
                    call("read_file", {"path": "src/a/public/ok.txt"}, "g_ok"),
                    call("read_file", {"path": "src/a/public/nested/secret.txt"}, "g_deep"),
                    call("read_file", {"path": "../outside"}, "g_inv"),
                    call("edit_file", {"path": "big.txt", "new_str": big_text}, "big1"),
                )
            if len(outs) == 4:
                return answer(call("edit_file", {"path": "big.txt", "old_str": big_text, "new_str": big_text}, "noop"),
                              call("edit_file", {"path": "big.txt", "new_str": big_text}, "big2"))
            return answer(text="all checked")

        self.api.respond = respond
        w = self.window("f39")
        w.send("verify security")
        # 1) g_deep rejected -> deny
        w.expect("裁决 [1/2/3]")
        w.send("3 no deep")
        # 2) g_inv rejected -> deny
        w.expect("裁决 [1/2/3]")
        w.send("3 no escape")
        # 3) big1 rejected -> allow_and_whitelist (2)
        w.expect("裁决 [1/2/3]")
        w.send("2 allow big")
        # 4) noop (different args) rejected -> deny; big2 (same full 60KiB args!) must hit whitelist!
        w.expect("裁决 [1/2/3]")
        w.send("3 no noop")
        w.expect("all checked")
        w.exit()

        # F-26: Anthropic auditor preserved output_config.effort!
        self.assertGreaterEqual(len(auditor_bodies), 4)
        for ab in auditor_bodies:
            self.assertEqual(ab.get("output_config"), {"effort": "high"})

        # F-39: audited targets include nested/secret.txt, ../outside, and clipped big1 (NOT ok.txt or big2).
        parsed_audits = [json.loads(ab["messages"][0]["content"][0]["text"]) for ab in auditor_bodies]
        self.assertEqual([r["target_path"] for r in parsed_audits],
                         ["src/a/public/nested/secret.txt", "../outside", "big.txt", "big.txt"])
        # big1 arguments were clipped for Auditor (< 20 KiB, not 60 KiB).
        self.assertLess(len(json.dumps(parsed_audits[2]["arguments"])), 20000)
        # Actual file received the full unclipped 60 KiB content!
        self.assertEqual((self.root / "big.txt").read_text(), big_text)
        # big2 matched permanent whitelist via precomputed full-args whitelist_hash (only 4 auditor calls total).
        self.assertEqual(len(auditor_bodies), 4)
        # Verify audit_decision log has whitelist allow for ok.txt and big2, model reject for g_deep/g_inv/big1/noop.
        ev = self.events("f39")
        decisions = [(e["payload"]["tool_name"], e["payload"]["source"])
                     for e in ev if e["type"] == "audit_decision"]
        self.assertIn(("read_file", "whitelist"), decisions)
        self.assertIn(("edit_file", "whitelist"), decisions)

        # F-24: lowercase percent-encoded and JSON-escaped secret variants are redacted.
        special_secret = 'tok+abc/def"ghi\\jkl'
        lower_pct = "tok%2babc%2fdef%22ghi%5cjkl"
        json_esc = 'tok+abc/def\\"ghi\\\\jkl'
        self.sequence(answer(text=f"leaked1={lower_pct} leaked2={json_esc}"))
        sec_env = {**self.env, "KILNCODE_API_KEY": special_secret}
        p = self.cli("run", "--name", "secvar", "check variants", env=sec_env)
        self.assertNotIn(lower_pct, p.stdout)
        self.assertNotIn(json_esc, p.stdout)
        self.assertIn("[REDACTED]", p.stdout)
        for path in self.home.rglob("*"):
            if path.is_file():
                blob = path.read_bytes()
                self.assertNotIn(lower_pct.encode(), blob, path)
                self.assertNotIn(json_esc.encode(), blob, path)

    def test_auto_mode_shell_cap_tui_full_command_and_worker_ipc_approval(self):
        # F-04: shell.command up to 16 KiB passes unclipped to Auditor and TUI (no 1600 B re-clip),
        # while > 16 KiB shell commands fail closed in auto mode.
        url = self.env["KILNCODE_BASE_URL"]
        cfg = profiles(url)
        cfg["corps_defaults"] = {
            "permission_mode": "auto",
            "whitelist": {"allowed_tools": ["read_file"], "allowed_paths": ["."], "shell_prefixes": []},
        }
        self.config(cfg)

        medium_cmd = "echo " + ("A" * 5200) + " TAIL_VISIBLE_6K"
        huge_cmd = "echo " + ("B" * 17000)
        audited = []

        def respond_shell(body):
            if body["model"] == "auditor":
                audited.append(json.loads(body["input"][0]["content"]))
                return answer(text='{"decision":"reject","reason":"review shell"}')
            if not outputs(body):
                return answer(call("shell", {"command": medium_cmd}, "sh_med"),
                              call("shell", {"command": huge_cmd}, "sh_huge"))
            return answer(text="shell cap done")

        self.api.respond = respond_shell
        w = self.window("shcap")
        w.send("check shell cap")
        modal = w.expect("裁决 [1/2/3]")
        # TUI must render full <=16 KiB shell.command without re-clipping to 1600 B.
        self.assertIn("TAIL_VISIBLE_6K", modal)
        w.send("1")
        w.expect("shell cap done")
        w.exit()

        # Auditor received exact unclipped 5.2 KiB command, and was never called for >16 KiB shell.
        self.assertEqual(len(audited), 1)
        self.assertEqual(audited[0]["arguments"]["command"], medium_cmd)
        ev = self.events("shcap")
        by_id = {e["payload"]["call_id"]: e["payload"] for e in ev if e["type"] == "tool_result"}
        self.assertEqual(by_id["sh_med"]["status"], "ok")
        self.assertIn("TAIL_VISIBLE_6K", by_id["sh_med"]["content"])
        self.assertEqual(by_id["sh_huge"]["status"], "denied")
        self.assertIn("16 KiB", by_id["sh_huge"]["content"])
        policy_rejects = [e["payload"] for e in ev
                          if e["type"] == "audit_decision" and e["payload"].get("source") == "policy"]
        self.assertEqual(len(policy_rejects), 1)
        self.assertEqual(policy_rejects[0]["decision"], "reject")

        # F-19: worker IPC approval_requested disallows allow_and_whitelist on clipped args
        # and verifies/recomputes whitelist_hash on unclipped args.
        big_worker_text = "W" * 60000

        def respond_ipc(body):
            if body["model"] == "auditor":
                req = json.loads(body["input"][0]["content"])
                if req["tool_name"] == "spawn_unit":
                    return answer(text='{"decision":"allow","reason":"allow spawn"}')
                return answer(text='{"decision":"reject","reason":"worker review"}')
            prompt = body["input"][0]["content"]
            outs = outputs(body)
            if prompt == "delegate ipc check":
                if not outs:
                    return answer(call("spawn_unit", {"name": "w1", "task": "worker ipc task"}))
                return answer(text="ipc delegate done")
            if not outs:
                return answer(
                    call("edit_file", {"path": "wbig.txt", "new_str": big_worker_text}, "w_big"),
                    call("shell", {"command": "echo ipc_unclipped_ok"}, "w_sh"),
                )
            return answer(text="worker finished")

        self.api.respond = respond_ipc
        w2 = self.window("ipcguard")
        wl_path = Path(self.rows("ipcguard")[0]["socket"]).with_suffix(".whitelist.json")
        w2.send("delegate ipc check")
        # 1) Clipped worker edit_file over IPC must reject allow_and_whitelist and accept allow_once.
        req1 = self.wait(lambda: (self.rpc("ipcguard").get("pending_approvals") or [None])[0])
        self.assertEqual(req1["tool_name"], "edit_file")
        self.assertFalse(req1.get("allow_whitelist", True))
        self.assertNotIn("whitelist_hash", req1)
        bad_wl = self.cli("rpc", "ipcguard", json.dumps({
            "op": "resolve_approval", "approval_id": req1["approval_id"],
            "decision": "allow_and_whitelist",
        }), code=1)
        self.assertIn("truncated", bad_wl.stderr)
        self.assertFalse(wl_path.exists())
        self.rpc("ipcguard", "resolve_approval",
                 approval_id=req1["approval_id"], decision="allow_once")
        # 2) Unclipped worker shell over IPC verifies hash and allows allow_and_whitelist.
        req2 = self.wait(lambda: next(
            (r for r in self.rpc("ipcguard").get("pending_approvals", [])
             if r["approval_id"] != req1["approval_id"]), None))
        self.assertEqual(req2["tool_name"], "shell")
        self.assertTrue(req2.get("allow_whitelist", False))
        self.rpc("ipcguard", "resolve_approval",
                 approval_id=req2["approval_id"], decision="allow_and_whitelist")
        w2.expect("ipc delegate done")
        w2.exit()

        self.assertEqual((self.root / "wbig.txt").read_text(), big_worker_text)
        wl_data = json.loads(wl_path.read_text())
        self.assertEqual([v["name"] for v in wl_data.values()], ["shell"])

        # F-19: worker wait_for_decision() ignores non-JSON and missing/non-bool 'allowed' frames.
        def respond_raw_worker(body):
            if body["model"] == "auditor":
                return answer(text='{"decision":"reject","reason":"need decision"}')
            if not outputs(body):
                return answer(call("shell", {"command": "echo ipc_robust_ok"}, "rw1"))
            return answer(text="raw worker ok")

        self.api.respond = respond_raw_worker
        space = next(p for p in (self.home / "workspaces").iterdir() if p.is_dir())
        wave_dir = space / "run" / "rawipc.wave-01"
        wave_dir.mkdir(parents=True, exist_ok=True)
        (space / "sessions" / "rawipc.sub").mkdir(parents=True, exist_ok=True)
        exec_route = json.loads(self.cli("models").stdout)["routing"]["executor"]
        parent_sock, child_sock = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(parent_sock.close)
        try:
            proc = subprocess.Popen(
                [BIN, "--internal-worker-fd", str(child_sock.fileno())],
                cwd=self.root,
                env=self.env,
                pass_fds=(child_sock.fileno(),),
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
        finally:
            child_sock.close()
        self.addCleanup(proc.stderr.close)
        self.addCleanup(lambda: (proc.kill(), proc.wait()) if proc.poll() is None else None)
        boot = {
            "root": str(self.root),
            "home": str(self.home),
            "secrets": {"KILNCODE_API_KEY": KEY},
            "explicitly_cleared": [],
            "permission": "auto",
            "commander": "pair",
            "commander_effort": "high",
            "slots": 4,
            "steps": 6,
            "id": "rawipc",
            "session_id": "sess_rawipc",
            "unit": {
                "name": "u1",
                "actor": "rawipc/wave-01/unit-1",
                "profile": "fast",
                "route": {
                    "target": exec_route["target"],
                    "session_key": False,
                    "context_limit": exec_route["context_limit"],
                    "compact_ratio": exec_route["compact_ratio"],
                },
                "effort": "",
                "task": "run echo",
                "system": "",
                "files": [],
                "restricted": False,
                "peers": ["leader"],
                "allowed": None,
                "dir": str(wave_dir),
                "policy_dir": str(space / "run"),
                "turn_id": 1,
                "timeout": 30,
            },
        }
        parent_sock.settimeout(10)
        parent_sock.sendall((json.dumps(boot) + "\n").encode())
        reader = parent_sock.makefile("rb")
        self.addCleanup(reader.close)
        apr_id = None
        sub_result = None
        while True:
            raw_line = reader.readline()
            if not raw_line:
                self.fail(f"worker exited prematurely: {proc.stderr.read().decode(errors='replace')}")
            msg = json.loads(raw_line)
            if msg.get("type") == "approval_requested":
                apr_id = msg["payload"]["approval_id"]
                # Send malformed JSON, missing 'allowed', non-bool 'allowed', then valid decision.
                parent_sock.sendall(b"{not valid json\n")
                parent_sock.sendall((json.dumps({"approval_id": apr_id}) + "\n").encode())
                parent_sock.sendall((json.dumps({"approval_id": apr_id, "allowed": "yes"}) + "\n").encode())
                parent_sock.sendall((json.dumps({
                    "approval_id": apr_id, "actor": "rawipc/wave-01/unit-1",
                    "decision": "allow_once", "allowed": True, "reason": "ok", "note": "",
                }) + "\n").encode())
            elif msg.get("type") == "subagent_result":
                sub_result = msg["payload"]
                break
        self.assertIsNotNone(apr_id)
        self.assertTrue(sub_result["ok"], sub_result)
        self.assertEqual(proc.wait(timeout=5), 0)
        proc.stderr.close()

    def test_untrusted_workspace_profile_allowlist_and_trusted_extra_wire(self):
        # F-12: untrusted workspace config can only override context_limit/compact_ratio on
        # existing non-auditor profiles; model/protocol/reasoning/extra/wire/max_output_tokens
        # are all rejected.
        url = self.env["KILNCODE_BASE_URL"]
        self.config(profiles(url))
        for bad_patch in [
            {"model": "hijack-model"},
            {"protocol": "anthropic_messages"},
            {"reasoning": {"default": "low", "levels": [{"id": "low", "wire": {"reasoning": {"effort": "low"}}}]}},
            {"extra": {"temperature": 0.1}},
            {"wire": {"reasoning": {"effort": "none"}}},
            {"max_output_tokens": 1024},
            {"unknown_field": "x"},
        ]:
            with self.subTest(patch=bad_patch):
                self.config({"profiles": {"pair": bad_patch}}, local=True)
                err = self.cli("models", code=1).stderr
                self.assertIn("workspace config", err)
        # Allow-listed fields still work in untrusted workspaces.
        self.config({"profiles": {"pair": {"context_limit": 8192, "compact_ratio": 0.75}}}, local=True)
        route = json.loads(self.cli("models").stdout)["routing"]["commander"]
        self.assertEqual((route["context_limit"], route["compact_ratio"]), (8192, 0.75))
        # Trusted workspace can still configure extra and reasoning wire.
        trusted_cfg = profiles(url)
        trusted_cfg["trusted_workspaces"] = [str(self.root)]
        self.config(trusted_cfg)
        self.config({"profiles": {"pair": {
            "extra": {"temperature": 0.25},
            "reasoning": {"default": "custom", "levels": [
                {"id": "custom", "wire": {"reasoning": {"effort": "medium"}}}]},
        }}}, local=True)
        self.sequence(answer(text="trusted ok"))
        self.cli("run", "check trusted extra")
        body = self.api.requests[-1][2]
        self.assertEqual(body.get("temperature"), 0.25)
        self.assertEqual(body.get("reasoning", {}).get("effort"), "medium")

    def test_explicit_mode_precedence_missing_auth_envs_short_secret_and_malformed_cli_json(self):
        url = self.env["KILNCODE_BASE_URL"]
        # 1. F-07: explicit CLI --mode full overrides global auto, while project config cannot.
        cfg = profiles(url)
        cfg["corps_defaults"] = {
            "permission_mode": "auto",
            "whitelist": {"allowed_tools": ["read_file"], "allowed_paths": ["."], "shell_prefixes": []},
        }
        self.config(cfg)
        self.config({"corps_defaults": {"permission_mode": "full"}}, local=True)
        self.sequence(answer(call("shell", {"command": "echo explicit_full"})), answer(text="done"))
        self.cli("run", "--name", "expfull", "--mode", "full", "run shell")
        self.assertEqual(self.rows("expfull")[0]["permission_mode"], "full")
        self.assertFalse(any(e["type"] == "audit_decision" for e in self.events("expfull")))
        (self.root / ".kilncode/config.yaml").unlink()

        # 2. F-38: interactive preflight catches missing sprite_connector token_env & secret_header_envs.
        auth_cfg = profiles(url)
        auth_cfg["profiles"]["sprite_tok"] = {
            "protocol": "openai_responses",
            "model": "sp-model",
            "base_url": url,
            "auth": {"kind": "sprite_connector", "provider": "openai", "token_env": "MISSING_SPRITE_TOK"},
        }
        auth_cfg["profiles"]["hdr_env"] = {
            "protocol": "openai_responses",
            "model": "hdr-model",
            "base_url": url,
            "api_key_env": "KILNCODE_API_KEY",
            "auth": {"kind": "api_key", "header_envs": {"X-Org-Key": "MISSING_ORG_HDR"}},
        }
        auth_cfg["roles"]["commander"]["candidates"].extend(["sprite_tok", "hdr_env"])
        self.config(auth_cfg)
        self.api.requests.clear()
        w_sp = self.window("miss_sp", "--commander", "sprite_tok")
        w_sp.send("hello sprite")
        w_sp.expect("未设置 MISSING_SPRITE_TOK")
        w_sp.exit()
        w_hdr = self.window("miss_hdr", "--commander", "hdr_env")
        w_hdr.send("hello hdr")
        w_hdr.expect("未设置 MISSING_ORG_HDR")
        w_hdr.exit()
        self.assertEqual(self.api.requests, [])

        # 3. F-42: validate_secret_value rejects secrets shorter than 4 characters.
        self.assertIn("请设置有效的 KILNCODE_API_KEY",
                      self.cli("run", "short key", code=1, env={"KILNCODE_API_KEY": "abc"}).stderr)
        self.assertIn("请设置有效的 MISSING_ORG_HDR",
                      self.cli("run", "--commander", "hdr_env", "short hdr", code=1,
                               env={"MISSING_ORG_HDR": "xyz"}).stderr)
        self.assertEqual(self.api.requests, [])

        # 4. F-43: malformed rpc JSON and malformed saved session_windows give clean errors.
        self.config(profiles(url))
        w_rpc = self.window("rpcbad")
        for bad_rpc in ("{not-json", "[]", "{}", '{"op": 123}', '{"op": ""}'):
            err = self.cli("rpc", "rpcbad", bad_rpc, code=1).stderr
            self.assertIn("invalid rpc request", err)
            self.assertNotIn("json.exception", err)
        w_rpc.exit()

        meta_path = Path(self.rows("rpcbad")[0]["socket"]).with_suffix(".meta.json")
        orig_meta = json.loads(meta_path.read_text())
        pair_target = json.loads(self.cli("models").stdout)["routing"]["commander"]["target"]
        for bad_sw in (
            {"pair": "not-an-object"},
            {"pair": {"target": 123}},
            {"pair": {"target": pair_target, "context_limit": "bad", "compact_ratio": 0.8}},
            {"pair": {"target": pair_target, "context_limit": 8192, "compact_ratio": "bad"}},
        ):
            meta_path.write_text(json.dumps(dict(orig_meta, session_windows=bad_sw)))
            err = self.cli("resume", "rpcbad", code=1).stderr
            self.assertIn("invalid saved", err)
            self.assertNotIn("json.exception", err)
        meta_path.write_text(json.dumps(orig_meta))

    def test_shell_lease_cannot_downgrade_inferred_git_lease_to_build_test(self):
        # F-18: model-supplied lease="build-test" must not downgrade git-write inferred from command.
        self.cli("run", "--name", "initspace", "hi")
        space = Path(self.rows("initspace")[0]["socket"]).parent.parent
        leases_dir = space / "run" / "leases"
        leases_dir.mkdir(parents=True, exist_ok=True)
        self.sequence(
            answer(call("shell", {"command": "git --version", "lease": "build-test"}, "sh_lease")),
            answer(text="lease done"),
        )
        with (leases_dir / "git-write.lock").open("w") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            with subprocess.Popen(
                [BIN, "run", "--name", "leasetest", "check git"],
                env=self.env, cwd=self.root,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            ) as proc:
                try:
                    # Wait until the model request for sh_lease has been served, then confirm
                    # the process stays blocked on git-write.lock rather than using build-test.
                    self.wait(lambda: len(self.api.requests) >= 1)
                    with self.assertRaises(subprocess.TimeoutExpired):
                        proc.wait(timeout=0.35)
                finally:
                    fcntl.flock(lock, fcntl.LOCK_UN)
                out, err = proc.communicate(timeout=10)
                self.assertEqual(proc.returncode, 0, err)
                self.assertIn("lease done", out)


if __name__ == "__main__":
    unittest.main()
