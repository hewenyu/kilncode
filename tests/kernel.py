"""The public executable, two upstream protocols, and resumable event history."""
import json
from pathlib import Path
import unittest

from support import CLI, KEY, answer, anthropic, call, completed, outputs, profiles, stream, use


class Kernel(CLI):
    def setUp(self):
        super().setUp()
        self.data = profiles(self.env["KILNCODE_BASE_URL"])
        self.config(self.data)

    def test_role_pools_layering_and_invalid_defaults(self):
        self.assertIn("kilncode 1.", self.cli("--version").stdout)
        self.assertIn("unknown option", self.cli("--nonsense", code=1).stderr)
        self.config({"roles": {"commander": {"default_reasoning": "max"}}}, local=True)
        route = json.loads(self.cli("models").stdout)
        self.assertEqual(route["routing"]["commander"]["reasoning_level"], "max")
        self.assertIsNone(route["routing"]["executor"]["reasoning_level"])
        self.assertEqual(route["candidates"]["commander"][0]["levels"], ["high", "max"])
        self.assertIn("high, max", self.cli("--commander-effort", "low", "stop", code=1).stderr)
        self.assertIn("candidate", self.cli("--executor", "locked", "stop", code=1).stderr)
        self.assertIn("missing KILNCODE_API_KEY", self.cli("no key", code=1,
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
        self.config({"profiles": {"pair": {"model": "new-service"}}}, local=True)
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
        w.send("/use commander budget")
        w.expect("自动对齐")
        w.send("update")
        w.expect("第二步完成")
        w.send("/use commander pair high")
        w.expect("pair (high)")
        w.send("report")
        w.expect("第三步完成")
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
        self.assertIn("HALTED", self.cli("--name", "red", "keep work", code=3).stderr)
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
        self.cli("bad request", code=1)
        self.assertEqual(len(self.api.requests), 7)

    def test_compaction_preserves_raw_data_and_repairs_crash_tail(self):
        high = answer(text="preserve this")
        high["usage"]["input_tokens"] = 180000
        self.sequence(high, answer(text="replayed"), answer(text="after crash"))
        self.cli("--name", "blue", "initial prompt")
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
        self.assertIn("[REDACTED]", self.cli("one").stdout)
        self.cli("two")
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
        self.cli("try delta input")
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
        self.cli("invalid", code=1)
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
        self.cli("--name", "edit", "update")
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
        self.cli("--commander", "budget", "--name", "a", "one")
        self.cli("--commander", "pair", "--name", "b", "two")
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
        self.cli("--name", "fresh", prompt)
        self.assertEqual(self.api.requests[0][2]["input"][-1]["content"], prompt)
        self.assertEqual(self.context("fresh", 1), self.api.requests[0][2])
        self.cli("--name", "history", "first")
        self.cli("resume", "history", prompt)
        self.assertEqual(self.api.requests[-1][2]["input"][-1]["content"], prompt)
        self.assertTrue(any(e["type"] == "compaction" for e in self.events("history")))
        self.assertIn("context_limit", self.cli("x" * 38000, code=1).stderr)
        self.assertEqual(len(self.api.requests), 3)

    def test_misreported_token_usage_does_not_disable_compaction(self):
        self.config({"profiles": {"pair": {"context_limit": 8192, "compact_ratio": .8}}}, local=True)
        data = "payload " * 1200
        (self.root / "log.txt").write_text(data)
        # The fixture claims seven input tokens no matter how many large results it receives.
        self.sequence(*(answer(call("read_file", {"path": "log.txt"}, f"read_{i}")) for i in range(16)),
                      answer(text="reviewed"), answer(text="continued"))
        self.cli("--name", "rolling", "retain this exact constraint")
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


if __name__ == "__main__":
    unittest.main()
