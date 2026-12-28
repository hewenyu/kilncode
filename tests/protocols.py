"""Exercise retry boundaries, replay and per-role request settings on the real CLI."""
import json
import signal
import unittest

from support import CLI, answer, anthropic, call, completed, profiles, stream


class Protocols(CLI):
    def test_incomplete_streams_never_reach_pipe_or_tools(self):
        self.sequence(stream({"type": "response.output_text.delta", "delta": "draft/"}),
                      stream({"type": "response.output_text.delta", "delta": "discard/"},
                             {"type": "response.output_item.done", "item": call(
                                 "edit_file", {"path": "discard", "new_str": "no"})}),
                      completed(call("edit_file", {"path": "kept", "new_str": "yes"}),
                                text="in progress"),
                      completed(text="final"))
        result = self.cli("--name", "pipe", "compose")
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
        self.cli("task")
        self.assertEqual([p for p, _, _ in self.api.requests],
                         ["/list"] * 3 + ["/v1/responses"])

    def test_discovery_and_post_share_one_retry_budget(self):
        self.sprite(429, 502)
        self.api.respond = lambda body: (503, {})
        self.cli("--name", "five", "task", code=3)
        self.assertEqual([p for p, _, _ in self.api.requests],
                         ["/list"] * 3 + ["/v1/responses"] * 3)
        self.assertEqual([e["payload"]["attempt"] for e in self.events("five")
                          if e["type"] == "upstream_retry"], [1, 2, 3, 4, 5])

    def test_discovery_exhaustion_can_resume_without_new_input(self):
        self.sprite(*([503] * 5))
        self.cli("--name", "replay", "original", code=3)
        self.assertEqual(len(self.api.requests), 5)
        self.assertEqual(self.rows()[0]["status"], "halted")
        self.cli("resume", "replay")
        self.assertEqual(self.api.requests[-1][2]["input"], [{"role": "user", "content": "original"}])
        self.assertEqual(sum(e["type"] == "user_input" for e in self.events("replay")), 1)

    def test_discovery_permanent_error_and_interrupt_are_not_retried(self):
        self.sprite(400)
        self.assertIn("HTTP 400", self.cli("bad", code=1).stderr)
        self.assertEqual(len(self.api.requests), 1)
        w = self.window("cancel")

        def interrupt(path, headers):
            w.p.send_signal(signal.SIGINT)
            return 503, {}

        self.api.get_respond = interrupt
        w.send("abort")
        w.expect("kilncode: interrupted")
        w.expect("cancel ›")
        w.exit()
        self.assertEqual(len(self.api.requests), 2)
        self.assertFalse(any(e["type"] == "upstream_retry" for e in self.events("cancel")))

    def test_off_drops_opaque_history_but_not_prior_answer(self):
        self.sequence(answer({"type": "reasoning", "encrypted_content": "opaque"}, text="prior"),
                      answer(text="done"))
        self.cli("--name", "switch", "one")
        self.cli("resume", "switch", "--commander-effort", "off", "two")
        body = self.api.requests[-1][2]
        self.assertEqual(self.context("switch", 2), body)
        self.assertEqual(body["reasoning"]["effort"], "none")
        self.assertNotIn("include", body)
        self.assertIn({"role": "assistant", "content": "prior"}, body["input"])
        self.assertNotIn("opaque", json.dumps(body["input"]))

    def test_unset_reasoning_keeps_same_profile_history_only(self):
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.sequence(answer({"type": "reasoning", "encrypted_content": "opaque"}, text="prior"),
                      answer(text="two"), answer(text="three"))
        self.cli("--name", "same", "--commander", "fast", "one")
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
        self.cli("--name", "msg", "--commander", "budget", "first")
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
                self.cli("--name", name, "ask")
                body = self.api.requests[-1][2]
                self.assertEqual(self.context(name, 1), body)
                self.assertEqual(body["include"], expected)
        self.config({"profiles": {"flash": {"extra": {"include": [other]}}}})
        self.cli("--commander-effort", "off", "ask")
        self.assertEqual(self.api.requests[-1][2]["include"], [other])

    def test_invalid_include_rejected_before_post(self):
        for malformed in ("bad", [123]):
            with self.subTest(malformed=malformed):
                self.config({"profiles": {"flash": {"extra": {"include": malformed}}}})
                self.assertIn("include", self.cli("ask", code=1).stderr)
                self.assertFalse(self.api.requests)

    def reviewed_edit(self, cfg, review):
        self.config(cfg)
        (self.root / "input").write_text("context")
        self.sequence(answer(call("read_file", {"path": "input"}, "read"),
                             call("edit_file", {"path": "file", "new_str": "done"}, "edit")),
                      review, answer(text="done"))
        self.cli("--name", "review", "--mode", "auto", "write")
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


if __name__ == "__main__":
    unittest.main()
