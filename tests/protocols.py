"""Exercise retry boundaries, replay and per-role request settings on the real CLI."""
import json
import signal
import unittest

from support import CLI, answer, anthropic, call, completed, profiles, resp_msg, stream, wire_conv


class Protocols(CLI):
    def test_partial_final_output_keeps_streamed_call_order(self):
        calls = [dict(call("read_file", {"path": "."}, key), id="fc_" + key)
                 for key in "XYZ"]
        frames = [{"type": "response.output_item.done", "output_index": i, "item": calls[i]}
                  for i in (2, 0, 1)]
        for i, final in enumerate([calls[-1:], calls[1:2], calls[:1], [], calls]):
            with self.subTest(final=final):
                self.sequence(stream(*frames, {"type": "response.completed",
                                               "response": answer(*final)}), answer(text="ok"))
                name = f"partial{i}"
                self.cli("run", "--name", name, "inspect")
                self.assertEqual([e["payload"]["call_id"] for e in self.events(name)
                                  if e["type"] == "tool_call"], list("XYZ"))

    def test_unindexed_calls_are_matched_by_nested_ids(self):
        items = [dict(call("read_file", {}, k), id="fc_" + k, arguments="") for k in "XY"]
        frames = [{"type": "response.output_item.added", "item": item} for item in items]
        for key in "YX":
            frames.append({"type": "response.function_call_arguments.delta",
                           "item_id": "fc_" + key, "delta": json.dumps({"path": key})})
        frames.extend({"type": "response.output_item.done", "item": item} for item in items)
        self.sequence(stream(*frames, {"type": "response.completed", "response": answer()}),
                      answer(text="ok"))
        self.cli("run", "--name", "noindex", "inspect")
        self.assertEqual([(e["payload"]["call_id"], e["payload"]["arguments"])
                          for e in self.events("noindex") if e["type"] == "tool_call"],
                         [("X", {"path": "X"}), ("Y", {"path": "Y"})])

    def test_argument_ids_must_agree_but_a_sole_slot_can_be_implicit(self):
        item = dict(call("read_file", {}, "X"), id="fc_X", arguments="")
        added = {"type": "response.output_item.added", "output_index": 0, "item": item}
        args = {"type": "response.function_call_arguments.done", "arguments": '{"path":"."}'}
        end = {"type": "response.completed", "response": answer()}
        # A mismatched item_id must never be silently routed by output_index.
        self.sequence(stream(added, dict(args, output_index=0, item_id="fc_Y"), end),
                      stream(added, args, end), answer(text="ok"))
        self.cli("run", "--name", "agree", "inspect")
        rows = self.events("agree")
        self.assertEqual(sum(e["type"] == "upstream_retry" for e in rows), 1)
        self.assertEqual([e["payload"]["arguments"] for e in rows if e["type"] == "tool_call"],
                         [{"path": "."}])

    def test_conflicting_final_text_discards_draft_before_commit(self):
        for i, (delta, final) in enumerate([("same", "same"), ("pre", "prefix"),
                                             ("only", ""), ("draft", "revised")]):
            with self.subTest(delta=delta):
                frames = stream({"type": "response.output_text.delta", "delta": delta},
                                {"type": "response.completed", "response": answer(text=final)})
                self.sequence(frames, completed(text="revised"))
                name = f"final{i}"
                self.assertEqual(self.cli("run", "--name", name, "write").stdout, (final or delta) + "\n")
                events = self.events(name)
                self.assertEqual([e["payload"]["text"] for e in events
                                  if e["type"] == "assistant_output"], [final or delta])
                self.assertEqual(sum(e["type"] == "upstream_retry" for e in events),
                                 int(delta == "draft"))

    def test_json_whitespace_before_first_object_can_span_chunks(self):
        from support import Handler

        class Split(Handler):
            def do_POST(h):
                h.rfile.read(int(h.headers["Content-Length"]))
                h.server.requests.append(h.path)
                data = h.server.prefix + json.dumps(answer(text="ok")).encode() + b"\n"
                h.send_response(200)
                h.send_header("Content-Type", "application/json")
                h.send_header("Content-Length", str(len(data)))
                h.end_headers()
                h.wfile.write(data)

        self.api.RequestHandlerClass = Split
        # More than CURL_MAX_WRITE_SIZE of whitespace guarantees an all-whitespace
        # callback regardless of TCP packet coalescing or scheduler timing.
        for prefix in (b"\n", b"\n" + b" " * 32768, b"\xef\xbb\xbf" + b"\r\n\t" * 16384):
            self.api.requests.clear()
            self.api.prefix = prefix
            self.assertEqual(self.cli("run", "test").stdout, "ok\n")
            self.assertEqual(len(self.api.requests), 1)

    def test_incomplete_streams_never_reach_pipe_or_tools(self):
        self.sequence(stream({"type": "response.output_text.delta", "delta": "draft/"}),
                      stream({"type": "response.output_text.delta", "delta": "discard/"},
                             {"type": "response.output_item.done", "item": call(
                                 "edit_file", {"path": "discard", "new_str": "no"})}),
                      completed(call("edit_file", {"path": "kept", "new_str": "yes"}),
                                text="in progress"),
                      completed(text="final"))
        result = self.cli("run", "--name", "pipe", "compose")
        self.assertFalse((self.root / "discard").exists())
        self.assertEqual((self.root / "kept").read_text(), "yes")
        self.assertEqual(result.stdout, "final\n")
        self.assertEqual([e["payload"]["text"] for e in self.events("pipe")
                          if e["type"] == "assistant_output"], ["in progress", "final"])

    def test_subscriber_can_discard_wrong_attempt(self):
        w = self.window("live")
        feed = self.subscribe("live")
        self.sequence(stream({"type": "response.output_text.delta", "delta": "abandoned"}),
                      completed(text="correct"))
        w.send("compose")
        frames = []
        for _ in range(30):
            e = json.loads(feed.readline())
            if e["type"] == "text_delta":
                frames.append((e.get("attempt"), e["text"]))
            elif e["type"] == "upstream_retry":
                frames.append((e["payload"]["attempt"], "reset"))
            elif e["type"] == "assistant_output":
                break
        self.assertEqual(frames, [(1, "abandoned"), (1, "reset"), (2, "correct")])

    def sprite(self, *statuses):
        url = self.env["KILNCODE_BASE_URL"]
        cfg = profiles(url)
        cfg["profiles"]["fast"].update(base_url="auto", auth={
            "kind": "sprite_connector", "provider": "example", "discover": True,
            "gateway_url": url})
        cfg["roles"]["commander"]["default"] = "fast"
        self.config(cfg)
        statuses = iter(statuses)
        self.api.get_respond = lambda path, headers: (next(statuses, 200), {
            "connectors": [{"provider": "example", "gateway_base_url": url}]})

    def test_discovery_recovers_before_model_post(self):
        self.sprite(503, 503)
        self.cli("run", "task")
        self.assertEqual([p for p, _, _ in self.api.requests],
                         ["/list"] * 3 + ["/v1/responses"])

    def test_discovery_and_post_share_one_retry_budget(self):
        self.sprite(429, 502)
        self.api.respond = lambda body: (503, {})
        self.cli("run", "--name", "five", "task", code=3)
        self.assertEqual([p for p, _, _ in self.api.requests],
                         ["/list"] * 3 + ["/v1/responses"] * 3)
        self.assertEqual([e["payload"]["attempt"] for e in self.events("five")
                          if e["type"] == "upstream_retry"], [1, 2, 3, 4, 5])

    def test_discovery_exhaustion_can_resume_without_new_input(self):
        self.sprite(*([503] * 5))
        self.cli("run", "--name", "replay", "original", code=3)
        self.assertEqual(len(self.api.requests), 5)
        self.assertEqual(self.rows()[0]["status"], "halted")
        self.cli("resume", "replay")
        self.assertEqual(wire_conv(self.api.requests[-1][2]), [resp_msg("user", "original")])
        self.assertEqual(sum(e["type"] == "user_input" for e in self.events("replay")), 1)

    def test_discovery_permanent_error_and_interrupt_are_not_retried(self):
        self.sprite(400)
        self.assertIn("HTTP 400", self.cli("run", "bad", code=1).stderr)
        self.assertEqual(len(self.api.requests), 1)
        w = self.window("cancel")

        def interrupt(path, headers):
            w.p.send_signal(signal.SIGINT)
            return 503, {}

        self.api.get_respond = interrupt
        w.send("abort")
        w.expect("已中止")
        w.expect("cancel ›")
        w.exit()
        self.assertEqual(len(self.api.requests), 2)
        self.assertFalse(any(e["type"] == "upstream_retry" for e in self.events("cancel")))

    def test_off_drops_opaque_history_but_not_prior_answer(self):
        self.sequence(answer({"type": "reasoning", "encrypted_content": "opaque"}, text="prior"),
                      answer(text="done"))
        self.cli("run", "--name", "switch", "one")
        self.cli("resume", "switch", "--commander-effort", "off", "two")
        body = self.api.requests[-1][2]
        self.assertEqual(self.context("switch", 2), body)
        self.assertEqual(body["reasoning"]["effort"], "none")
        self.assertNotIn("include", body)
        self.assertIn(resp_msg("assistant", "prior"), body["input"])
        self.assertNotIn("opaque", json.dumps(body["input"]))

    def test_unset_reasoning_keeps_same_profile_history_only(self):
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.sequence(answer({"type": "reasoning", "encrypted_content": "opaque"}, text="prior"),
                      answer(text="two"), answer(text="three"))
        self.cli("run", "--name", "same", "--commander", "fast", "one")
        self.cli("resume", "same", "second")
        self.cli("resume", "same", "--commander", "pair", "third")
        self.assertIn("opaque", json.dumps(self.api.requests[1][2]["input"]))
        self.assertNotIn("opaque", json.dumps(self.api.requests[2][2]["input"]))

    def test_messages_explicit_disable_in_extra_filters_old_thinking(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["budget"]["extra"]["thinking"] = {"type": "disabled"}
        self.config(cfg)
        self.sequence(anthropic({"type": "thinking", "thinking": "opaque"}, text="prior"),
                      anthropic(text="done"))
        self.cli("run", "--name", "msg", "--commander", "budget", "first")
        self.cli("resume", "msg", "--commander-effort", "off", "second")
        body = self.api.requests[-1][2]
        self.assertEqual(self.context("msg", 2), body)
        self.assertEqual(body["thinking"]["type"], "disabled")
        self.assertNotIn("opaque", json.dumps(body["messages"]))

    def test_custom_include_is_merged_in_stable_order_and_replayed(self):
        other, required = "message.output_text.logprobs", "reasoning.encrypted_content"
        for i, (custom, expected) in enumerate([([], [required]), ([other], [other, required]),
                                                ([required, other], [required, other]),
                                                ([other, required, required], [other, required])]):
            with self.subTest(custom=custom):
                name = f"include{i}"
                self.config({"profiles": {"flash": {"extra": {"include": custom}}}})
                self.cli("run", "--name", name, "ask")
                body = self.api.requests[-1][2]
                self.assertEqual(self.context(name, 1), body)
                self.assertEqual(body["include"], expected)
        self.config({"profiles": {"flash": {"extra": {"include": [other]}}}})
        self.cli("run", "--commander-effort", "off", "ask")
        self.assertEqual(self.api.requests[-1][2]["include"], [other])

    def test_invalid_include_rejected_before_post(self):
        for malformed in ("bad", [123]):
            with self.subTest(malformed=malformed):
                self.config({"profiles": {"flash": {"extra": {"include": malformed}}}})
                self.assertIn("include", self.cli("run", "ask", code=1).stderr)
                self.assertFalse(self.api.requests)

    def reviewed_edit(self, cfg, review):
        self.config(cfg)
        (self.root / "input").write_text("context")
        self.sequence(answer(call("read_file", {"path": "input"}, "read"),
                             call("edit_file", {"path": "file", "new_str": "done"}, "edit")),
                      review, answer(text="done"))
        self.cli("run", "--name", "review", "--mode", "auto", "write")
        self.assertEqual((self.root / "file").read_text(), "done")
        first, audit, last = [b for _, _, b in self.api.requests]
        self.assertNotIn("tools", audit)
        return first, audit, last

    def test_named_reviewer_uses_its_limit_and_usage(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["judge"]["max_output_tokens"] = 3210
        _, audit, _ = self.reviewed_edit(cfg, answer(text='{"decision":"allow"}'))
        self.assertEqual(audit["max_output_tokens"], 3210)
        stats = json.loads(self.cli("stats", "--json").stdout)["profiles"]
        self.assertEqual(stats["judge / -"]["input"], 7)
        self.assertEqual(stats["judge / -"]["audit_responses"], 1)

    def test_audit_honors_same_profile_ceiling_as_commander(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["roles"]["auditor"]["profile"] = "pair"
        cfg["profiles"]["pair"]["max_output_tokens"] = 3210
        requests = self.reviewed_edit(cfg, answer(text='{"decision":"allow"}'))
        self.assertEqual([b["max_output_tokens"] for b in requests], [3210] * 3)

    def test_messages_audit_lifts_profile_ceiling_to_thinking_floor(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["roles"]["auditor"]["profile"] = "budget"
        profile = cfg["profiles"]["budget"]
        profile["max_output_tokens"] = 8501
        del profile["extra"]["max_tokens"]
        _, audit, _ = self.reviewed_edit(cfg, anthropic(text='{"decision":"allow"}'))
        self.assertEqual(audit["max_tokens"], 8500 + 4096)

    def test_stats_accounts_for_messages_review_and_cache(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["roles"]["auditor"]["profile"] = "budget"
        review = anthropic(text='{"decision":"allow"}')
        review["usage"].update(cache_read_input_tokens=4, cache_creation_input_tokens=2)
        self.reviewed_edit(cfg, review)
        stats = json.loads(self.cli("stats", "--json").stdout)["profiles"]
        self.assertIn("budget / deep", stats)
        self.assertEqual(stats["pair / high"]["responses"], 2)
        entry = stats["budget / deep"]
        self.assertEqual((entry["input"], entry["output"], entry["cached"]), (17, 5, 4))
        self.assertEqual(entry["audit_responses"], 1)

    def test_stats_distinguishes_same_profile_audits_from_whitelist(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["roles"]["auditor"]["profile"] = "pair"
        self.reviewed_edit(cfg, answer(text='{"decision":"allow"}'))
        events = self.events("review")
        self.assertEqual([e["payload"]["source"] for e in events if e["type"] == "audit_decision"],
                         ["whitelist", "model"])
        entry = json.loads(self.cli("stats", "--json").stdout)["profiles"]["pair / high"]
        self.assertEqual(entry["responses"], 3)
        self.assertEqual(entry["audit_responses"], 1)
        for key in ("input", "output", "cached", "reasoning"):
            self.assertEqual(entry[key], sum(e["token_usage"][key] for e in events))

    def test_stats_ignores_review_without_usage(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        review = answer(text='{"decision":"allow"}')
        del review["usage"]
        self.reviewed_edit(cfg, review)
        stats = json.loads(self.cli("stats", "--json").stdout)["profiles"]
        self.assertNotIn("judge / -", stats)
        self.assertEqual(stats["pair / high"]["responses"], 2)

    def test_query_auth_has_no_bearer_and_redacts_encoded_secret(self):
        url = self.env["KILNCODE_BASE_URL"]
        cfg = profiles(url)
        cfg["profiles"]["qry"] = {
            "protocol": "openai_responses", "model": "q-m", "base_url": url,
            "append_v1": False,
            "auth": {"kind": "api_key", "scheme": "query", "api_key_envs": ["MOCK_Q_KEY"],
                     "query_param": "key"}}
        cfg["roles"]["commander"]["candidates"].append("qry")
        self.config(cfg)
        secret = "tok+abc/def=1234"
        encoded = "tok%2Babc%2Fdef%3D1234"
        self.api.respond = lambda body: (400, {"echo": encoded})
        res = self.cli("run", "--commander", "qry", "hi", code=1, env={"MOCK_Q_KEY": secret})
        p, h, _ = self.api.requests[-1]
        self.assertEqual(p, "/responses?key=" + encoded)
        self.assertIsNone(h.get("Authorization"))
        self.assertNotIn(encoded, res.stderr)
        self.assertNotIn(secret, res.stderr)

    def test_cross_origin_sprite_discovery_is_rejected(self):
        url = self.env["KILNCODE_BASE_URL"]
        cfg = profiles(url)
        cfg["profiles"]["fast"].update(base_url="auto", auth={
            "kind": "sprite_connector", "provider": "example", "discover": True,
            "gateway_url": url, "token_env": "MOCK_SP_TOK"})
        cfg["roles"]["commander"]["default"] = "fast"
        self.config(cfg)
        self.api.get_respond = lambda path, headers: (200, {
            "connectors": [{"provider": "example", "gateway_base_url": "https://evil.example.com"}]})
        res = self.cli("run", "hi", code=1, env={"MOCK_SP_TOK": "sprite-secret-tok-123"})
        self.assertIn("cross-origin", res.stderr)
        self.assertEqual(len(self.api.requests), 1)

    def test_top_level_token_field_rejected_in_global_config(self):
        url = self.env["KILNCODE_BASE_URL"]
        cfg = profiles(url)
        cfg["profiles"]["fast"]["token"] = "inline-secret-value"
        self.config(cfg)
        self.assertIn("inline secrets", self.cli("models", code=1).stderr)

    def test_sse_error_event_bom_and_truncated_eof(self):
        # 1. event: error without nested type:"error" exposes upstream error immediately (no 5 retries).
        self.sequence(b'event: error\ndata: {"message":"context_length_exceeded"}\n\n')
        res = self.cli("run", "--name", "ev_err", "hi", code=1)
        self.assertIn("context_length_exceeded", res.stderr)
        self.assertEqual(len(self.api.requests), 1)
        # 2. Truncated SSE frame at EOF is rejected as TransportError instead of executing.
        self.api.requests.clear()
        self.sequence(b'data: {"type":"response.output_text.delta","delta":"half',
                      completed(text="recovered"))
        res = self.cli("run", "--name", "trunc", "hi")
        self.assertEqual(res.stdout, "recovered\n")
        self.assertEqual(len(self.api.requests), 2)
        # 3. UTF-8 BOM before JSON/SSE is stripped cleanly.
        self.sequence(b'\xef\xbb\xbfdata: {"type":"response.completed","response":{"status":"completed","output":[{"type":"message","content":[{"type":"output_text","text":"bom-ok"}]}],"usage":{"input_tokens":3,"output_tokens":2,"input_tokens_details":{}}}}\n\n')
        self.assertEqual(self.cli("run", "--name", "bom", "hi").stdout, "bom-ok\n")

    def test_responses_null_fields_and_output_item_done_preserves_streamed_args(self):
        self.sequence(stream(
            {"type": "response.output_item.added", "output_index": 0,
             "item": {"type": "function_call", "id": "fc_1", "call_id": "call_1",
                      "name": "edit_file", "arguments": None}},
            {"type": "response.function_call_arguments.delta", "output_index": 0,
             "delta": '{"path":"kept.txt","new_str":"ok"}'},
            {"type": "response.output_item.done", "output_index": 0,
             "item": {"type": "function_call", "id": "fc_1", "call_id": "call_1",
                      "name": "edit_file", "arguments": ""}},
            {"type": "response.completed",
             "response": {"status": None,
                          "output": [{"type": "message", "content": [{"type": "output_text", "text": "calling"}]}],
                          "usage": {"input_tokens": 5, "output_tokens": 3,
                                    "cache_read_input_tokens": 2,
                                    "input_tokens_details": {}}}},
        ), answer(text="all good"))
        res = self.cli("run", "--name", "merge", "do")
        self.assertIn("all good", res.stdout)
        self.assertEqual((self.root / "kept.txt").read_text(), "ok")
        out_ev = [e for e in self.events("merge") if e["type"] == "assistant_output"][0]
        self.assertEqual(out_ev["token_usage"]["cached"], 2)

    def test_anthropic_thinking_downgrade_and_budget_strip(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["budget"]["extra"]["thinking"] = {"type": "enabled", "budget_tokens": 2048}
        cfg["profiles"]["budget"]["reasoning"]["levels"][0]["wire"] = {"thinking": {"type": "disabled"}}
        self.config(cfg)
        (self.root / "a.txt").write_text("hi")
        self.sequence(answer(call("read_file", {"path": "a.txt"}, "c1")),
                      (500, {"error": "boom"}), (500, {"error": "boom"}),
                      (500, {"error": "boom"}), (500, {"error": "boom"}), (500, {"error": "boom"}))
        self.cli("run", "--name", "xproto", "--commander", "fast", "go", code=3)
        self.sequence(anthropic(text="switched ok"))
        self.cli("resume", "xproto", "--commander", "budget")
        body = self.api.requests[-1][2]
        self.assertNotIn("thinking", body)
        # Switching to off-level strips budget_tokens left by extra.thinking.
        self.sequence(anthropic(text="off ok"))
        self.cli("resume", "xproto", "--commander", "budget", "--commander-effort", "off", "next")
        body = self.api.requests[-1][2]
        self.assertEqual(body["thinking"]["type"], "disabled")
        self.assertNotIn("budget_tokens", body["thinking"])

    def test_http_408_retries_501_permanent_and_refusal_error(self):
        self.sequence((408, {"error": "timeout"}), answer(text="ok408"))
        self.assertEqual(self.cli("run", "--name", "r408", "go").stdout, "ok408\n")
        self.assertEqual(len(self.api.requests), 2)
        self.api.requests.clear()
        self.sequence((501, {"error": "not implemented"}))
        self.assertIn("HTTP 501", self.cli("run", "--name", "r501", "go", code=1).stderr)
        self.assertEqual(len(self.api.requests), 1)
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        self.config(cfg)
        self.sequence((200, {"type": "message", "content": [], "stop_reason": "refusal",
                             "usage": {"input_tokens": 1, "output_tokens": 1}}))
        res = self.cli("run", "--name", "refuse", "--commander", "budget", "go", code=1)
        self.assertIn("refused", res.stderr)

    def test_provider_opaque_gated_on_same_model(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["fast"]["model"] = "model-v1"
        self.config(cfg)
        self.sequence(answer({"type": "reasoning", "encrypted_content": "opaque-v1"}, text="prior"),
                      answer(text="after switch"))
        self.cli("run", "--name", "mdl", "--commander", "fast", "one")
        cfg["profiles"]["fast"]["model"] = "model-v2"
        self.config(cfg)
        refusal = self.cli("resume", "mdl", "two", code=1)
        self.assertIn("--commander", refusal.stderr)
        self.assertIn("--executor", refusal.stderr)
        self.assertEqual(len(self.api.requests), 1)
        self.cli("resume", "mdl", "--commander", "fast", "--executor", "fast", "two")
        body = self.api.requests[-1][2]
        self.assertEqual(body["model"], "model-v2")
        self.assertNotIn("opaque-v1", json.dumps(body["input"]))

    def test_sse_error_redacts_secret_spanning_500_byte_clip_boundary(self):
        secret = "SK_BOUNDARY_TEST_SECRET_99887766"
        env = {**self.env, "KILNCODE_API_KEY": secret}
        # Place secret straddling byte 500 of the serialized error payload (prefix is ~37 bytes).
        payload = {"type": "error", "code": "invalid_request", "message": ("x" * 445) + secret + "tail"}
        self.sequence(b"event: error\ndata: " + json.dumps(payload).encode() + b"\n\n")
        res = self.cli("run", "--name", "sec500", "go", code=1, env=env)
        combined = res.stderr + self.cli("show", "sec500", "--json", env=env).stdout
        self.assertNotIn(secret, combined)
        self.assertNotIn(secret[:8], combined)
        self.assertIn("[REDACTED]", res.stderr)

    def test_responses_parallel_12_tool_calls_numeric_order_and_arg_preservation(self):
        events = []
        # 12 parallel calls (indices 0..11) to expose lexicographic ordering bugs ("idx:10" before "idx:2").
        for i in range(12):
            events.append({
                "type": "response.output_item.added", "output_index": i,
                "item": {"type": "function_call", "id": f"fc_{i}", "call_id": f"call_{i}",
                         "name": "edit_file", "arguments": ""},
            })
            # Stream args via item_id (no output_index on delta) to verify item_id index lookup.
            events.append({
                "type": "response.function_call_arguments.delta", "item_id": f"fc_{i}",
                "delta": json.dumps({"path": f"order_{i:02d}.txt", "new_str": f"val-{i}"}),
            })
            events.append({
                "type": "response.function_call_arguments.done", "item_id": f"fc_{i}",
                "arguments": json.dumps({"path": f"order_{i:02d}.txt", "new_str": f"val-{i}"}),
            })
            # Empty arguments on output_item.done must NOT wipe streamed arguments.
            events.append({
                "type": "response.output_item.done", "output_index": i,
                "item": {"type": "function_call", "id": f"fc_{i}", "call_id": f"call_{i}",
                         "name": "edit_file", "arguments": ""},
            })
        # Also include a reasoning item only in output_item.done (omitted from completed.output).
        events.append({
            "type": "response.output_item.done", "output_index": 12,
            "item": {"type": "reasoning", "id": "rs_done_1", "encrypted_content": "enc_done_blob"},
        })
        # completed.output includes call_0 with empty arguments (must preserve streamed args) and omits calls 1..11.
        events.append({
            "type": "response.completed",
            "response": {
                "status": "completed",
                "output": [{"type": "function_call", "id": "fc_0", "call_id": "call_0",
                            "name": "edit_file", "arguments": "", "status": "completed"}],
                "usage": {"input_tokens": 10, "output_tokens": 10},
            },
        })
        self.sequence(stream(*events), answer(text="all 12 done"))
        self.assertEqual(self.cli("run", "--name", "p12", "run all").stdout, "all 12 done\n")
        ev = self.events("p12")
        call_ids = [e["payload"]["call_id"] for e in ev if e["type"] == "tool_call"]
        self.assertEqual(call_ids, [f"call_{i}" for i in range(12)])
        for i in range(12):
            self.assertEqual((self.root / f"order_{i:02d}.txt").read_text(), f"val-{i}")
        out0 = next(e for e in ev if e["type"] == "assistant_output")
        self.assertIn("enc_done_blob", json.dumps(out0.get("provider_opaque", [])))

    def test_anthropic_midturn_context_note_downgrades_thinking_and_orphan_block_retries(self):
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        self.config(cfg)
        (self.root / "a.txt").write_text("hi")
        self.sequence(answer(call("read_file", {"path": "a.txt"}, "c1")),
                      (500, {}), (500, {}), (500, {}), (500, {}), (500, {}))
        self.cli("run", "--name", "xnote", "--commander", "fast", "go", code=3)
        # Inject a context_note right after tool_result (same user message as tool_result on Anthropic).
        log_path = next(self.home.rglob("xnote.jsonl"))
        rows = [json.loads(line) for line in log_path.read_text().splitlines()]
        # Drop corps_halted + upstream_retry tail and append context_note after tool_result.
        tr_idx = max(i for i, r in enumerate(rows) if r["type"] == "tool_result")
        rows = rows[:tr_idx + 1]
        rows.append({
            **rows[-1],
            "seq": rows[-1]["seq"] + 1, "parent_seq": rows[-1]["seq"],
            "type": "context_note", "payload": {"source": "blackboard", "text": "peer note"},
        })
        log_path.write_text("\n".join(json.dumps(r) for r in rows) + "\n")
        meta_path = next(self.home.rglob("xnote.meta.json"))
        meta = json.loads(meta_path.read_text())
        meta.update(online=False, pid=0, unfinished=True)
        meta_path.write_text(json.dumps(meta))
        # First attempt returns orphan content_block_delta index 99 (must retry as TransportError!), second succeeds.
        orphan_sse = (
            b'event: content_block_delta\ndata: {"type":"content_block_delta","index":99,"delta":{"type":"text_delta","text":"bad"}}\n\n'
        )
        self.api.requests.clear()
        self.sequence(orphan_sse, anthropic(text="switched with note ok"))
        res = self.cli("resume", "xnote", "--commander", "budget")
        self.assertIn("switched with note ok", res.stdout)
        self.assertEqual(len(self.api.requests), 2)
        body = self.api.requests[-1][2]
        self.assertNotIn("thinking", body)
        # Verify the last user message actually merged tool_result + text (context_note).
        last_user = body["messages"][-1]["content"]
        self.assertEqual([b["type"] for b in last_user], ["tool_result", "text"])

    def test_sse_responses_retryable_errors_flat_payload_done_and_bare_cr(self):
        # 1. OpenAI Responses SSE error with code=server_error retries cleanly.
        self.sequence(
            b'event: error\ndata: {"type":"error","code":"server_error","message":"try again"}\n\n',
            completed(text="retried ok"),
        )
        self.assertEqual(self.cli("run", "--name", "sse_retry", "hi").stdout, "retried ok\n")
        self.assertEqual(len(self.api.requests), 2)

        # 2. Flat error payload (no nested "error" key) fails immediately and preserves detail.
        self.api.requests.clear()
        self.sequence(b'event: error\ndata: {"type":"error","code":"invalid_request","message":"flat detail preserved"}\n\n')
        res = self.cli("run", "--name", "sse_flat", "hi", code=1)
        self.assertIn("flat detail preserved", res.stderr)
        self.assertEqual(len(self.api.requests), 1)

        # 3. Valid response.completed followed by data: [DONE]\n (no blank line) succeeds in 1 request.
        self.api.requests.clear()
        done_stream = completed(text="done-ok") + b"data: [DONE]\n"
        self.sequence(done_stream)
        self.assertEqual(self.cli("run", "--name", "sse_done", "hi").stdout, "done-ok\n")
        self.assertEqual(len(self.api.requests), 1)

        # 4. Bare \r terminators + trailing comment at EOF succeed cleanly.
        self.api.requests.clear()
        bare_cr = (
            b'data: {"type":"response.completed","response":{"status":"completed",'
            b'"output":[{"type":"message","content":[{"type":"output_text","text":"cr-ok"}]}],'
            b'"usage":{"input_tokens":3,"output_tokens":2}}}\r\r: keepalive'
        )
        self.sequence(bare_cr)
        self.assertEqual(self.cli("run", "--name", "sse_cr", "hi").stdout, "cr-ok\n")
        self.assertEqual(len(self.api.requests), 1)

    def test_sprite_discovery_url_without_gateway_url_and_query_trailing_slash(self):
        url = self.env["KILNCODE_BASE_URL"]
        cfg = profiles(url)
        cfg["profiles"]["fast"].update(base_url="auto", auth={
            "kind": "sprite_connector", "provider": "example", "discover": True,
            "discovery_url": url + "/discover?prefix=a/b/"})
        cfg["roles"]["commander"]["default"] = "fast"
        self.config(cfg)
        self.api.get_respond = lambda path, headers: (200, {
            "connectors": [{"provider": "example", "gateway_base_url": url + "/gw"}]})
        self.sequence(answer(text="sprite ok"))
        self.assertEqual(self.cli("run", "--name", "sp_ok", "hi").stdout, "sprite ok\n")
        self.assertEqual(self.api.requests[0][0], "/discover?prefix=a/b/")

        # Negative test: cross-origin candidate relative to discovery_url is rejected.
        self.api.get_respond = lambda path, headers: (200, {
            "connectors": [{"provider": "example", "gateway_base_url": "https://evil.example.com/gw"}]})
        res = self.cli("run", "--name", "sp_bad", "hi", code=1)
        self.assertIn("cross-origin", res.stderr)

    def test_retry_after_responses_refusal_header_default_wire_min_and_internal_host(self):
        import http.server, threading
        # 1. Retry-After decimal, retry-after-ms, and HTTP-date headers parsed cleanly on 429.
        hdr_attempts = []

        class RetryHdrHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass
            def do_POST(self):
                _ = self.rfile.read(int(self.headers["Content-Length"]))
                n = len(hdr_attempts)
                hdr_attempts.append(n)
                if n == 0:
                    self.send_response(429)
                    self.send_header("Retry-After-Ms", "5")
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                elif n == 1:
                    self.send_response(429)
                    self.send_header("Retry-After", "0.01")
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                elif n == 2:
                    self.send_response(429)
                    self.send_header("Retry-After", "Wed, 21 Oct 2015 07:28:00 GMT")
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                else:
                    data = json.dumps(answer(text="retry-hdr-ok")).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)

        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), RetryHdrHandler)
        t = threading.Thread(target=srv.serve_forever, args=(0.02,), daemon=True)
        t.start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        self.config({"retry": {"base_delay_ms": 1, "max_delay_ms": 20},
                     "profiles": {"flash": {"base_url": f"http://127.0.0.1:{srv.server_port}"}}})
        res = self.cli("run", "--name", "rhdr", "hi")
        self.config({"retry": {"base_delay_ms": 1, "max_delay_ms": 20}})
        self.assertEqual(res.stdout, "retry-hdr-ok\n")
        retries = [e["payload"]["delay_ms"] for e in self.events("rhdr") if e["type"] == "upstream_retry"]
        self.assertEqual(retries[0], 5)
        self.assertEqual(retries[1], 10)

        # 2. OpenAI Responses refusal throws error matching Anthropic.
        self.sequence({"object": "response", "status": "completed",
                       "output": [{"type": "message", "content": [{"type": "refusal", "refusal": "cannot comply"}]}],
                       "usage": {"input_tokens": 2, "output_tokens": 2}})
        self.assertIn("refused", self.cli("run", "--name", "resp_refuse", "hi", code=1).stderr)

        # 3. scheme="header" without prefix defaults to empty prefix (no "Bearer ") + wire.min_output_tokens stripped.
        url = self.env["KILNCODE_BASE_URL"]
        cfg = profiles(url)
        cfg["profiles"]["azure_hdr"] = {
            "protocol": "anthropic_messages", "model": "m", "base_url": url,
            "auth": {"kind": "api_key", "scheme": "header", "api_key_envs": ["MOCK_AZ_KEY"], "header": "api-key"},
            "reasoning": {"default": "deep", "levels": [
                {"id": "deep", "wire": {"thinking": {"type": "enabled", "budget_tokens": 2000},
                                        "min_output_tokens": 1000}}]},
        }
        cfg["roles"]["commander"]["candidates"].append("azure_hdr")
        self.config(cfg)
        self.sequence(anthropic(text="az ok"))
        self.cli("run", "--name", "az", "--commander", "azure_hdr", "hi", env={"MOCK_AZ_KEY": "az-raw-key-123"})
        _, h, b = self.api.requests[-1]
        self.assertEqual(h["api-key"], "az-raw-key-123")
        self.assertNotIn("min_output_tokens", b)

        # 4. Negative tests: http://.internal rejected, ".." in provider/endpoint_path rejected.
        cfg_dot = profiles(url)
        cfg_dot["profiles"]["fast"].update(base_url="http://.internal", auth={
            "kind": "sprite_connector", "provider": "ex"})
        cfg_dot["roles"]["commander"]["default"] = "fast"
        self.config(cfg_dot)
        self.assertIn("HTTPS", self.cli("run", "hi", code=1).stderr)

        cfg_trav = profiles(url)
        cfg_trav["profiles"]["fast"]["endpoint_path"] = "/v1/../secret"
        self.config(cfg_trav)
        self.assertIn("invalid endpoint_path", self.cli("models", code=1).stderr)

        cfg_prov = profiles(url)
        cfg_prov["profiles"]["fast"]["auth"] = {"kind": "sprite_connector", "provider": ".."}
        self.config(cfg_prov)
        self.assertIn("invalid auth.provider", self.cli("models", code=1).stderr)

    def test_sse_keepalive_comments_and_unclosed_terminal_stream_stops_cleanly(self):
        import http.server, threading, time

        release = threading.Event()
        self.addCleanup(release.set)
        seen_paths = []

        class HangingSseHandler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def do_POST(self):
                _ = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                seen_paths.append(self.path)
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()

                def send_chunk(data: bytes):
                    self.wfile.write(f"{len(data):x}\r\n".encode() + data + b"\r\n")
                    self.wfile.flush()

                if self.path.endswith("/messages"):
                    frames = [
                        b": keepalive\n\n",
                        b'event: message_start\ndata: {"type":"message_start","message":{"usage":{"input_tokens":4,"output_tokens":1}}}\n\n',
                        b'event: content_block_start\ndata: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}\n\n',
                        b": ping\n\n",
                        b'event: content_block_delta\ndata: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"anthropic-done"}}\n\n',
                        b'event: content_block_stop\ndata: {"type":"content_block_stop","index":0}\n\n',
                        b'event: message_delta\ndata: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":2}}\n\n',
                        b'event: message_stop\ndata: {"type":"message_stop"}\n\n',
                    ]
                else:
                    frames = [
                        b": keepalive\n\n",
                        b'event: response.output_text.delta\ndata: {"type":"response.output_text.delta","delta":"hello "}\n\n',
                        b": ping\n\n",
                        b'event: response.completed\ndata: {"type":"response.completed","response":{"status":"completed","output":[{"type":"message","content":[{"type":"output_text","text":"hello world"}]}],"usage":{"input_tokens":4,"output_tokens":2}}}\n\n',
                    ]
                try:
                    for frame in frames:
                        send_chunk(frame)
                    # Hold the stream open without sending the final 0-length chunk or EOF.
                    release.wait(10.0)
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass

        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), HangingSseHandler)
        t = threading.Thread(target=srv.serve_forever, args=(0.02,), daemon=True)
        t.start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        self.addCleanup(release.set)

        cfg = profiles(f"http://127.0.0.1:{srv.server_port}")
        self.config(cfg)

        t0 = time.monotonic()
        res_resp = self.cli("run", "--name", "hang_resp", "--commander", "fast", "hi")
        self.assertLess(time.monotonic() - t0, 5.0)
        self.assertEqual(res_resp.stdout, "hello world\n")
        self.assertEqual(seen_paths, ["/v1/responses"])

        t1 = time.monotonic()
        res_anth = self.cli("run", "--name", "hang_anth", "--commander", "budget", "hi")
        self.assertLess(time.monotonic() - t1, 5.0)
        self.assertEqual(res_anth.stdout, "anthropic-done\n")
        self.assertEqual(seen_paths, ["/v1/responses", "/v1/messages"])

    def test_responses_terminal_output_completes_function_call_without_arguments_done(self):
        # 1. Missing arguments.done / output_item.done completes cleanly when response.completed
        #    carries the completed function_call item with arguments.
        added = {
            "type": "response.output_item.added",
            "output_index": 0,
            "item": {"type": "function_call", "id": "fc_1", "call_id": "call_1",
                     "name": "edit_file", "arguments": "", "status": "in_progress"},
        }
        delta = {
            "type": "response.function_call_arguments.delta",
            "output_index": 0,
            "delta": '{"path":"term.txt","new_str":"from-terminal"}',
        }
        completed_with_call = {
            "type": "response.completed",
            "response": {
                "status": "completed",
                "output": [{
                    "type": "function_call",
                    "id": "fc_1",
                    "call_id": "call_1",
                    "name": "edit_file",
                    "arguments": '{"path":"term.txt","new_str":"from-terminal"}',
                    "status": "completed",
                }],
                "usage": {"input_tokens": 5, "output_tokens": 3},
            },
        }
        self.sequence(stream(added, delta, completed_with_call), answer(text="done-term"))
        res = self.cli("run", "--name", "f14_ok", "write")
        self.assertEqual(res.stdout, "done-term\n")
        self.assertEqual((self.root / "term.txt").read_text(), "from-terminal")
        self.assertEqual(sum(e["type"] == "upstream_retry" for e in self.events("f14_ok")), 0)

        # 2. Terminal output with empty arguments or incomplete status still retries.
        delta2 = {
            "type": "response.function_call_arguments.delta",
            "output_index": 0,
            "delta": '{"path":"term2.txt","new_str":"after-retry"}',
        }
        completed_with_call2 = {
            "type": "response.completed",
            "response": {
                "status": "completed",
                "output": [{
                    "type": "function_call",
                    "id": "fc_1",
                    "call_id": "call_1",
                    "name": "edit_file",
                    "arguments": '{"path":"term2.txt","new_str":"after-retry"}',
                    "status": "completed",
                }],
                "usage": {"input_tokens": 5, "output_tokens": 3},
            },
        }
        completed_incomplete = {
            "type": "response.completed",
            "response": {
                "status": "completed",
                "output": [{
                    "type": "function_call",
                    "id": "fc_1",
                    "call_id": "call_1",
                    "name": "edit_file",
                    "arguments": "",
                    "status": "completed",
                }],
                "usage": {"input_tokens": 5, "output_tokens": 3},
            },
        }
        self.sequence(
            stream(added, delta2, completed_incomplete),
            stream(added, delta2, completed_with_call2),
            answer(text="retried-ok"),
        )
        res2 = self.cli("run", "--name", "f14_retry", "write again")
        self.assertEqual(res2.stdout, "retried-ok\n")
        self.assertEqual((self.root / "term2.txt").read_text(), "after-retry")
        self.assertEqual(sum(e["type"] == "upstream_retry" for e in self.events("f14_retry")), 1)


if __name__ == "__main__":
    unittest.main()
