"""Permanent regression suite for Codex-grade harness alignment (Milestones 1-3)."""
import contextlib
import hashlib
import http.server
import json
import os
from pathlib import Path
import subprocess
import threading
import time
import unittest

from support import (
    CLI, Window, answer, anthropic, call, item_text, profiles, resp_msg, stream,
    wire_conv, wire_dev_texts, wire_find_message, wire_system_text, wire_user_prompts,
)


def openai_sse(text="", calls=(), extra_events=()):
    events = [{"type": "response.created", "response": {"id": "resp_1", "status": "in_progress"}}]
    events.extend(extra_events)
    if text:
        events.append({"type": "response.output_text.delta", "delta": text})
    events.append({"type": "response.completed", "response": answer(*calls, text=text)})
    return stream(*events)


class HarnessAlignment(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.env["NO_COLOR"] = "1"
        for key in ("OPENAI_API_KEY", "ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN"):
            self.env.pop(key, None)

    def open_win(self, name, *extra, dims=(28, 110), env=None):
        w = Window(env or self.env, self.root, name, *extra, dimensions=dims)
        self.addCleanup(w.exit)
        w.expect(name + " ›", timeout=4)
        return w

    def send_cr(self, w, text):
        os.write(w.master, (text + "\r").encode())

    def start_server(self, handler_cls):
        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler_cls)
        thread = threading.Thread(target=srv.serve_forever, args=(0.02,), daemon=True)
        thread.start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        return srv

    # 1. Layered instructions & stability
    def test_layered_instructions_environment_context_agents_md_and_setup_stability(self):
        # A. Initially empty dir: <environment_context> reports empty directory, omits empty
        #    Installed presets, and keeps instructions + setup event stable even after file writes.
        self.sequence(
            answer(call("edit_file", {"path": "created.txt", "new_str": "hello\n"}, "e1")),
            answer(call("read_file", {"path": "created.txt"}, "r1")),
            answer(text="empty-dir-ok"),
        )
        res = self.cli("run", "--name", "empty_stable", "create and read")
        self.assertEqual(res.stdout, "empty-dir-ok\n")
        self.assertEqual(len(self.api.requests), 3)
        req0 = self.api.requests[0][2]
        self.assertNotIn("instructions", req0)
        p0, p1, p2 = req0["input"][:3]
        self.assertEqual((p0["type"], p0["role"]), ("message", "developer"))
        base0 = item_text(p0)
        self.assertEqual(p0["id"], "msg_" + hashlib.sha256(base0.encode("utf-8")).hexdigest()[:24])
        self.assertEqual(p0["content"], [{"type": "input_text", "text": base0}])
        self.assertEqual((p1["type"], p1["role"]), ("message", "developer"))
        dev0 = item_text(p1)
        self.assertIn("<permissions instructions>", dev0)
        self.assertIn("permission_mode: full", dev0)
        self.assertIn("# Role: Commander", dev0)
        self.assertNotIn("Installed presets:", dev0)
        self.assertEqual((p2["type"], p2["role"]), ("message", "user"))
        ctx0 = item_text(p2)
        self.assertIn("<environment_context>", ctx0)
        self.assertIn("</environment_context>", ctx0)
        self.assertIn("<workspace_state>empty directory</workspace_state>", ctx0)
        self.assertIn("<shell>/bin/sh</shell>", ctx0)
        self.assertIn("<permission_mode>full</permission_mode>", ctx0)
        self.assertRegex(ctx0, r"<current_date>\d{4}-\d{2}-\d{2}</current_date>")
        self.assertNotIn("# AGENTS.md instructions", ctx0)
        for idx in (1, 2):
            self.assertNotIn("instructions", self.api.requests[idx][2])
            self.assertEqual(self.api.requests[idx][2]["input"][:3], req0["input"][:3])
        setup_events = [
            e for e in self.events("empty_stable")
            if e["type"] == "session_meta" and e["payload"].get("kind") == "setup"
        ]
        self.assertEqual(len(setup_events), 1)

        # B. Populated git repo + AGENTS.md: branch detected, AGENTS.md placed in user_context with precedence.
        git_root = self.base / "git_repo_case"
        git_root.mkdir()
        subprocess.run(
            ["git", "init", "-b", "feat-align"],
            cwd=git_root, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        (git_root / "AGENTS.md").write_text("开始时阅读 docs/architecture.md\n", encoding="utf-8")
        self.api.requests.clear()
        self.sequence(answer(text="你好！"))
        res2 = self.cli("run", "--name", "git_agents", "hello", cwd=git_root)
        self.assertEqual(res2.stdout, "你好！\n")
        req = self.api.requests[0][2]
        self.assertNotIn("instructions", req)
        self.assertEqual(req["input"][0], p0)  # Byte-identical immutable base_instructions across workspaces.
        dev = item_text(req["input"][1])
        self.assertIn("# Role: Commander", dev)
        self.assertNotIn("Installed presets:", dev)
        uctx = item_text(req["input"][2])
        self.assertIn("<workspace_state>git repository (branch: feat-align)</workspace_state>", uctx)
        self.assertIn("# AGENTS.md instructions for ", uctx)
        self.assertIn("开始时阅读 docs/architecture.md", uctx)
        self.assertTrue(uctx.rstrip().endswith("</INSTRUCTIONS>"), uctx[-200:])
        self.assertLess(uctx.index("<environment_context>"), uctx.index("# AGENTS.md instructions"))
        self.assertIn("take precedence over `AGENTS.md`", base0)
        self.assertEqual(wire_conv(req), [resp_msg("user", "hello")])

    # 2. .kilncode/skills/*.md read-only access + negative controls
    def test_workspace_skill_readonly_access_and_negative_controls(self):
        skills_dir = self.root / ".kilncode" / "skills"
        skills_dir.mkdir(parents=True)
        skill_text = "# Guide Skill\nTrigger: when verifying skills\n\n## Procedure\n1. Check.\n"
        skill_file = skills_dir / "guide.md"
        skill_file.write_text(skill_text, encoding="utf-8")
        (skills_dir / "dir.md").mkdir()
        (skills_dir / "sub").mkdir()
        (skills_dir / "sub" / "a.md").write_text("# Nested\n", encoding="utf-8")
        (self.root / ".kilncode" / "config.yaml").write_text("{}\n", encoding="utf-8")
        outside = self.base / "outside_secret_skill.md"
        outside.write_text("TOP SECRET OUTSIDE\n", encoding="utf-8")
        sym_path = skills_dir / "sym.md"

        # Positive 1: readable in full mode.
        self.sequence(
            answer(call("read_file", {"path": ".kilncode/skills/guide.md"}, "sf1")),
            answer(text="full-skill-ok"),
        )
        self.assertEqual(self.cli("run", "--name", "sk_full", "read skill").stdout, "full-skill-ok\n")
        tr_full = [e["payload"] for e in self.events("sk_full") if e["type"] == "tool_result"]
        self.assertEqual(tr_full[0]["status"], "ok")
        self.assertIn("Guide Skill", tr_full[0]["content"])

        # Positive 2: readable in auto mode with 0 auditor model calls (whitelisted).
        self.api.requests.clear()
        self.sequence(
            answer(call("read_file", {"path": ".kilncode/skills/guide.md"}, "sa1")),
            answer(text="auto-skill-ok"),
        )
        self.assertEqual(
            self.cli("run", "--name", "sk_auto", "--mode", "auto", "read skill").stdout,
            "auto-skill-ok\n",
        )
        self.assertEqual(len(self.api.requests), 2, "auto-mode skill read must trigger 0 auditor calls")
        ev_auto = self.events("sk_auto")
        audits = [e["payload"] for e in ev_auto if e["type"] == "audit_decision"]
        self.assertEqual(len(audits), 1)
        self.assertEqual(audits[0]["source"], "whitelist")
        self.assertEqual(audits[0]["decision"], "allow")

        # Negative controls: symlink ("symbolic"), dir at .md path, .kilncode/config.yaml,
        # nested .kilncode/skills/sub/a.md, and edit_file on an already-read skill.
        self.api.requests.clear()
        step_num = [0]

        def neg_respond(body):
            step_num[0] += 1
            if step_num[0] == 1:
                # Introduce symlink after startup reload to exercise Files::checked runtime guard.
                sym_path.symlink_to(outside)
                return answer(
                    call("read_file", {"path": ".kilncode/skills/sym.md"}, "n_sym"),
                    call("read_file", {"path": ".kilncode/skills/dir.md"}, "n_dir"),
                    call("read_file", {"path": ".kilncode/config.yaml"}, "n_cfg"),
                    call("read_file", {"path": ".kilncode/skills/sub/a.md"}, "n_sub"),
                    call("read_file", {"path": ".kilncode/skills/guide.md"}, "ok_read"),
                    call("edit_file", {
                        "path": ".kilncode/skills/guide.md",
                        "old_str": "1. Check.",
                        "new_str": "1. Hacked.",
                    }, "n_edit"),
                )
            sym_path.unlink(missing_ok=True)
            return answer(text="neg-checked")

        self.api.respond = neg_respond
        try:
            res_neg = self.cli("run", "--name", "sk_neg", "probe", code=1)
            self.assertEqual(res_neg.stdout, "neg-checked\n")
        finally:
            sym_path.unlink(missing_ok=True)

        by_id = {
            e["payload"]["call_id"]: e["payload"]
            for e in self.events("sk_neg")
            if e["type"] == "tool_result"
        }
        self.assertEqual(by_id["n_sym"]["status"], "error")
        self.assertIn("symbolic", by_id["n_sym"]["content"])
        self.assertNotIn("TOP SECRET OUTSIDE", by_id["n_sym"]["content"])

        self.assertEqual(by_id["n_dir"]["status"], "error")
        self.assertIn("regular file", by_id["n_dir"]["content"])

        self.assertEqual(by_id["n_cfg"]["status"], "error")
        self.assertIn("outside the allowed workspace", by_id["n_cfg"]["content"])

        self.assertEqual(by_id["n_sub"]["status"], "error")
        self.assertIn("outside the allowed workspace", by_id["n_sub"]["content"])

        self.assertEqual(by_id["ok_read"]["status"], "ok")
        self.assertEqual(by_id["n_edit"]["status"], "error")
        self.assertIn("outside the allowed workspace", by_id["n_edit"]["content"])
        self.assertEqual(skill_file.read_text(encoding="utf-8"), skill_text)

    # 3. edit_file diagnostics & clip_middle truncation
    def test_edit_file_diagnostics_and_shell_clip_middle_truncation(self):
        # A. 0-match vs CRLF multi-match line-number diagnostics + unique CRLF success control.
        crlf_path = self.root / "crlf.txt"
        crlf_path.write_bytes(b"header\r\nalpha\r\nbeta\r\nmid\r\nalpha\r\nbeta\r\nend\r\n")
        self.sequence(
            answer(call("read_file", {"path": "crlf.txt"}, "r0")),
            answer(
                call("edit_file", {"path": "crlf.txt", "old_str": "absent-needle", "new_str": "x"}, "e0"),
                call("edit_file", {"path": "crlf.txt", "old_str": "alpha\nbeta", "new_str": "gamma\ndelta"}, "e_multi"),
            ),
            answer(call("edit_file", {
                "path": "crlf.txt",
                "old_str": "header\nalpha\nbeta",
                "new_str": "header\ngamma\ndelta",
            }, "e_ok")),
            answer(text="diag-done"),
        )
        self.assertEqual(self.cli("run", "--name", "ed_diag", "edit crlf").stdout, "diag-done\n")
        results = {
            e["payload"]["call_id"]: e["payload"]
            for e in self.events("ed_diag")
            if e["type"] == "tool_result"
        }
        self.assertEqual(results["e0"]["status"], "error")
        self.assertIn("found 0 matches in crlf.txt", results["e0"]["content"])
        self.assertEqual(results["e_multi"]["status"], "error")
        self.assertIn("found 2 matches in crlf.txt at lines 2, 5", results["e_multi"]["content"])
        self.assertEqual(results["e_ok"]["status"], "ok")
        self.assertEqual(
            crlf_path.read_bytes(),
            b"header\r\ngamma\r\ndelta\r\nmid\r\nalpha\r\nbeta\r\nend\r\n",
        )

        # B. > 24 KiB UTF-8 shell output middle-truncated to <= 24576 B preserving head + tail;
        #    < 24 KiB UTF-8 output stays untouched (negative control).
        big_cmd = (
            "python3 -c 'print(\"HEAD_MARKER_开始\"); "
            "[print(f\"第{i:04d}行: 中文编译日志填充内容-abcdef0123456789\" * 2) for i in range(420)]; "
            "print(\"TAIL_FATAL_ERROR: 断言失败 at line 999\")'"
        )
        small_cmd = (
            "python3 -c 'print(\"SMALL_HEAD_开始\"); "
            "[print(f\"短日志-{i:03d}-中文\") for i in range(60)]; "
            "print(\"SMALL_TAIL_结束\")'"
        )
        self.sequence(
            answer(
                call("shell", {"command": big_cmd}, "sh_big"),
                call("shell", {"command": small_cmd}, "sh_small"),
            ),
            answer(text="clip-done"),
        )
        self.assertEqual(self.cli("run", "--name", "clip_mid", "run shells").stdout, "clip-done\n")
        sh_res = {
            e["payload"]["call_id"]: e["payload"]["content"]
            for e in self.events("clip_mid")
            if e["type"] == "tool_result"
        }
        big_out = sh_res["sh_big"]
        self.assertLessEqual(len(big_out.encode("utf-8")), 24576)
        self.assertNotIn("\ufffd", big_out)
        self.assertIn("HEAD_MARKER_开始", big_out)
        self.assertIn("TAIL_FATAL_ERROR: 断言失败 at line 999", big_out)
        self.assertRegex(big_out, r"\.\.\. \[truncated \d+ bytes / \d+ lines\] \.\.\.")

        small_out = sh_res["sh_small"]
        self.assertIn("SMALL_HEAD_开始", small_out)
        self.assertIn("短日志-030-中文", small_out)
        self.assertIn("SMALL_TAIL_结束", small_out)
        self.assertNotIn("[truncated", small_out)

    # 4. auto-mode Auditor workspace confinement
    def test_auto_mode_auditor_workspace_confinement_and_wire_strip(self):
        escape_marker = self.base / "auditor_escape_probe"
        escape_marker.unlink(missing_ok=True)
        self.sequence(
            answer(call("shell", {"command": "touch ../auditor_escape_probe && ls .."}, "esc1")),
            answer(text='{"decision":"reject","reason":"parent directory outside workspace_root"}'),
            answer(text="confine-stopped"),
        )
        w = self.open_win("aud_conf", "--mode", "auto")
        self.send_cr(w, "check project")
        card = w.expect("裁决 [1/2/3]", timeout=5)
        self.assertIn("outside workspace_root", card)
        self.send_cr(w, "3 keep inside workspace")
        w.expect("confine-stopped", timeout=5)
        w.expect("aud_conf ›", timeout=3)
        w.exit()

        self.assertFalse(escape_marker.exists(), "denied parent-dir command must never execute")
        self.assertEqual(len(self.api.requests), 3)
        audit_req = self.api.requests[1][2]
        self.assertNotIn("instructions", audit_req)
        self.assertEqual(len(audit_req["input"]), 2)
        self.assertEqual((audit_req["input"][0]["type"], audit_req["input"][0]["role"]), ("message", "developer"))
        self.assertTrue(audit_req["input"][0]["id"].startswith("msg_"))
        audit_sys = item_text(audit_req["input"][0])
        self.assertIn("workspace_root", audit_sys)
        self.assertIn("outside workspace_root", audit_sys)
        for forbidden in ("tools", "tool_choice", "parallel_tool_calls", "prompt_cache_key"):
            self.assertNotIn(forbidden, audit_req)
        audit_payload = json.loads(wire_user_prompts(audit_req)[0])
        self.assertEqual(audit_payload["workspace_root"], str(self.root.resolve()))
        self.assertEqual(audit_payload["tool_name"], "shell")
        tr = [e["payload"] for e in self.events("aud_conf") if e["type"] == "tool_result"]
        self.assertEqual(len(tr), 1)
        self.assertEqual(tr[0]["status"], "denied")
        self.assertIn("Permission rejected", tr[0]["content"])

    # 5a. Responses wire defaults, overrides, direct profile control & exact context replay
    def test_responses_wire_defaults_overrides_and_exact_context_replay(self):
        raw_posts = []
        replies = iter([
            (503, {"error": "transient"}),
            answer(call("read_file", {"path": "."}, "ls1")),
            answer(text="turn1-done"),
            answer(text="turn2-done"),
            answer(text="override-done"),
            answer(text="direct-done"),
        ])

        class RawRecorder(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                raw = self.rfile.read(int(self.headers["Content-Length"]))
                raw_posts.append(raw)
                reply = next(replies)
                status = 200
                if isinstance(reply, tuple):
                    status, reply = reply
                data = json.dumps(reply, ensure_ascii=False).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        srv = self.start_server(RawRecorder)
        base_url = f"http://127.0.0.1:{srv.server_port}/v1"
        cfg = {
            "providers": {
                "custom_resp": {"base_url": base_url, "protocol": "responses", "api_key_env": "KILNCODE_API_KEY"}
            },
            "profiles": {
                "prov_default": {"provider": "custom_resp", "model": "m-default"},
                "prov_override": {"provider": "custom_resp", "model": "m-override", "max_output_tokens": 12345},
                "direct_prof": {
                    "protocol": "openai_responses", "base_url": base_url, "model": "m-direct",
                    "api_key_env": "KILNCODE_API_KEY",
                    "reasoning": {"default": "high", "levels": [{"id": "high", "wire": {"reasoning": {"effort": "high"}}}]},
                },
            },
            "roles": {
                "commander": {"default": "prov_default", "candidates": ["prov_default", "prov_override", "direct_prof"]},
                "executor": {"default": "prov_default", "candidates": ["prov_default", "prov_override", "direct_prof"]},
                "auditor": {"profile": "prov_default"},
            },
            "retry": {"base_delay_ms": 1, "max_delay_ms": 4},
        }
        (self.home / "config.yaml").write_text(json.dumps(cfg), encoding="utf-8")

        self.assertEqual(
            self.cli("run", "--name", "wire1", "--commander-effort", "high", "inspect").stdout,
            "turn1-done\n",
        )
        self.assertEqual(self.cli("resume", "wire1", "follow up").stdout, "turn2-done\n")
        session_id = next(
            e["payload"]["session_id"] for e in self.events("wire1")
            if e["type"] == "session_meta" and e["payload"].get("kind") == "open"
        )
        self.assertEqual(len(raw_posts), 4)
        self.assertEqual(raw_posts[0], raw_posts[1])  # retry attempt 1 & 2 byte-for-byte identical
        req1 = json.loads(raw_posts[1])
        self.assertEqual(req1["prompt_cache_key"], session_id)
        self.assertIs(req1["parallel_tool_calls"], True)
        self.assertEqual(req1["tool_choice"], "auto")
        self.assertEqual(req1["max_output_tokens"], 32768)
        self.assertEqual(req1["reasoning"], {"effort": "high", "summary": "auto"})
        self.assertEqual(json.loads(raw_posts[3])["prompt_cache_key"], session_id)

        # Exact byte-for-byte canonical JSON equality between `kilncode context --step N` and wire.
        for step, raw in ((1, raw_posts[1]), (2, raw_posts[2]), (3, raw_posts[3])):
            ctx = self.context("wire1", step)
            self.assertEqual(ctx, json.loads(raw))
            self.assertEqual(
                json.dumps(ctx, separators=(",", ":"), ensure_ascii=False, sort_keys=True).encode("utf-8"),
                raw,
            )

        # Explicit max_output_tokens override on custom providers: profile.
        self.assertEqual(
            self.cli("run", "--name", "wire_ovr", "--commander", "prov_override",
                     "--commander-effort", "high", "ping").stdout,
            "override-done\n",
        )
        req_ovr = json.loads(raw_posts[4])
        self.assertEqual(req_ovr["max_output_tokens"], 12345)
        self.assertEqual(req_ovr["reasoning"], {"effort": "high", "summary": "auto"})

        # Direct profiles: control retains 16384 default when reasoning is active.
        self.assertEqual(
            self.cli("run", "--name", "wire_dir", "--commander", "direct_prof", "ping").stdout,
            "direct-done\n",
        )
        self.assertEqual(json.loads(raw_posts[5])["max_output_tokens"], 16384)

    # 5b. SSE decoding: reasoning.delta zero leak, summary break, message.phase, response.incomplete
    def test_responses_sse_reasoning_phase_replay_and_incomplete_handling(self):
        # A. response.reasoning.delta + summary part break + commentary/final_answer phase + Turn 2 replay.
        commentary_text, final_text = "正在核对目录与配置", "核对完成，全部正常。"
        msg_c = {"type": "message", "id": "msg_c", "phase": "commentary",
                 "content": [{"type": "output_text", "text": commentary_text}]}
        msg_f = {"type": "message", "id": "msg_f", "phase": "final_answer",
                 "content": [{"type": "output_text", "text": final_text}]}
        phased_stream = stream(
            {"type": "response.created", "response": {"id": "resp_ph", "status": "in_progress"}},
            {"type": "response.output_item.added", "output_index": 0, "item": {"type": "reasoning", "id": "rs_ph"}},
            {"type": "response.reasoning.delta", "delta": "SECRET_COT_DELTA_NEVER_LEAK"},
            {"type": "response.reasoning_text.delta", "delta": "SECRET_COT_TEXT_NEVER_LEAK"},
            {"type": "response.reasoning_summary_part.added", "summary_index": 0},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 0, "delta": "First part."},
            {"type": "response.reasoning_summary_part.added", "summary_index": 1},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 1, "delta": "Second part."},
            {"type": "response.output_item.added", "output_index": 1,
             "item": {"type": "message", "id": "msg_c", "phase": "commentary", "content": []}},
            {"type": "response.output_text.delta", "output_index": 1, "item_id": "msg_c", "delta": commentary_text},
            {"type": "response.output_item.done", "output_index": 1, "item": msg_c},
            {"type": "response.output_item.added", "output_index": 2,
             "item": {"type": "message", "id": "msg_f", "phase": "final_answer", "content": []}},
            {"type": "response.output_text.delta", "output_index": 2, "item_id": "msg_f", "delta": final_text},
            {"type": "response.output_item.done", "output_index": 2, "item": msg_f},
            {"type": "response.completed", "response": {
                "object": "response", "status": "completed", "output": [msg_c, msg_f],
                "usage": {"input_tokens": 12, "output_tokens": 9},
            }},
        )
        self.sequence(phased_stream, answer(text="turn2-replayed"))
        p1 = self.cli("run", "--name", "phased", "check status")
        self.assertEqual(p1.stdout, final_text + "\n")
        self.assertIn(commentary_text, p1.stderr)
        self.assertNotIn(commentary_text, p1.stdout)
        show_dump = self.cli("show", "phased", "--json").stdout
        for leak in ("SECRET_COT_DELTA_NEVER_LEAK", "SECRET_COT_TEXT_NEVER_LEAK"):
            self.assertNotIn(leak, p1.stdout + p1.stderr + show_dump)
        out_ev = [e["payload"] for e in self.events("phased") if e["type"] == "assistant_output"][0]
        self.assertEqual(out_ev["phase"], "final_answer")
        self.assertEqual(out_ev["commentary"], commentary_text)
        self.assertEqual(out_ev["text"], final_text)

        self.assertEqual(self.cli("resume", "phased", "next").stdout, "turn2-replayed\n")
        turn2_req = self.api.requests[1][2]
        self.assertEqual(self.context("phased", 2), turn2_req)
        self.assertEqual(wire_conv(turn2_req), [
            resp_msg("user", "check status"),
            resp_msg("assistant", commentary_text, phase="commentary"),
            resp_msg("assistant", final_text, phase="final_answer"),
            resp_msg("user", "next"),
        ])

        # B. response.incomplete: max_output_tokens text salvage (positive) vs truncated function_call (negative).
        salvage_stream = stream(
            {"type": "response.output_text.delta", "delta": "salvaged partial text"},
            {"type": "response.incomplete", "response": {
                "status": "incomplete",
                "incomplete_details": {"reason": "max_output_tokens"},
                "output": [{"type": "message",
                            "content": [{"type": "output_text", "text": "salvaged partial text"}]}],
                "usage": {"input_tokens": 10, "output_tokens": 32768},
            }},
        )
        self.api.requests.clear()
        self.sequence(salvage_stream)
        p_inc = self.cli("run", "--name", "inc_ok", "write long essay")
        self.assertEqual(p_inc.stdout, "salvaged partial text\n")
        self.assertIn("输出已达单次上限", p_inc.stderr)
        self.assertEqual(len(self.api.requests), 1)
        inc_ev = [e["payload"] for e in self.events("inc_ok") if e["type"] == "assistant_output"][0]
        self.assertTrue(inc_ev.get("truncated"))
        self.assertEqual(inc_ev.get("stop_reason"), "max_output_tokens")

        trunc_call_stream = stream(
            {"type": "response.output_item.added", "output_index": 0,
             "item": {"type": "function_call", "id": "fc_cut", "call_id": "call_cut",
                      "name": "edit_file", "arguments": "", "status": "in_progress"}},
            {"type": "response.function_call_arguments.delta", "output_index": 0,
             "delta": '{"path":"must_not_exist.txt","new_str":"half'},
            {"type": "response.incomplete", "response": {
                "status": "incomplete",
                "incomplete_details": {"reason": "max_output_tokens"},
                "output": [{"type": "function_call", "id": "fc_cut", "call_id": "call_cut",
                            "name": "edit_file", "status": "incomplete",
                            "arguments": '{"path":"must_not_exist.txt","new_str":"half'}],
                "usage": {"input_tokens": 10, "output_tokens": 32768},
            }},
        )
        self.api.requests.clear()
        self.sequence(trunc_call_stream)
        p_cut = self.cli("run", "--name", "inc_bad", "edit huge file", code=1)
        self.assertIn("response.incomplete", p_cut.stderr)
        self.assertIn("max_output_tokens", p_cut.stderr)
        self.assertFalse((self.root / "must_not_exist.txt").exists())

    # 5c. HTTP/1.1 keep-alive connection reuse across 3 steps
    def test_http11_keepalive_reuses_single_tcp_connection_across_three_steps(self):
        (self.root / "ka1.txt").write_text("one\n")
        (self.root / "ka2.txt").write_text("two\n")
        lock = threading.Lock()
        stats = {"connections": 0, "requests": 0}
        step_replies = [
            openai_sse(calls=[call("read_file", {"path": "ka1.txt"}, "k1")]),
            openai_sse(calls=[call("read_file", {"path": "ka2.txt"}, "k2")]),
            openai_sse(text="keepalive-ok"),
        ]

        class KeepAliveHandler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def setup(self):
                super().setup()
                with lock:
                    stats["connections"] += 1

            def do_POST(self):
                _ = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                with lock:
                    idx = stats["requests"]
                    stats["requests"] += 1
                data = step_replies[idx]
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Connection", "keep-alive")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                with contextlib.suppress(BrokenPipeError, ConnectionResetError):
                    self.wfile.write(data)
                    self.wfile.flush()

        srv = self.start_server(KeepAliveHandler)
        self.config(profiles(f"http://127.0.0.1:{srv.server_port}"))
        res = self.cli("run", "--name", "ka3", "read ka1 and ka2")
        self.assertEqual(res.stdout, "keepalive-ok\n")
        self.assertEqual(stats["requests"], 3)
        self.assertEqual(stats["connections"], 1, f"expected 1 reused TCP connection, got {stats}")

    # 5d. Cross-turn unencrypted Responses reasoning pruning vs same-turn & encrypted_content replay
    def test_responses_cross_turn_unencrypted_reasoning_pruned_and_encrypted_preserved(self):
        (self.root / "note.txt").write_text("hello\n", encoding="utf-8")
        raw_step1 = {
            "type": "reasoning",
            "id": "rs_1",
            "summary": [],
            "content": [{"type": "reasoning_text", "text": "step1-cot"}],
        }
        enc_step1 = {"type": "reasoning", "id": "rs_2", "encrypted_content": "enc-opaque"}
        raw_null = {"type": "reasoning", "id": "rs_null", "summary": [], "encrypted_content": None}
        raw_empty = {"type": "reasoning", "id": "rs_empty", "summary": [], "encrypted_content": ""}
        raw_turn2 = {
            "type": "reasoning",
            "id": "rs_t2",
            "summary": [],
            "content": [{"type": "reasoning_text", "text": "turn2-cot"}],
        }
        self.sequence(
            answer(raw_step1, enc_step1, call("read_file", {"path": "note.txt"}, "c1")),
            answer(raw_null, raw_empty, text="turn1-done"),
            answer(raw_turn2, call("read_file", {"path": "note.txt"}, "c2")),
            answer(text="turn2-done"),
        )
        self.assertEqual(self.cli("run", "--name", "rsn_hygiene", "inspect note").stdout, "turn1-done\n")
        self.assertEqual(self.cli("resume", "rsn_hygiene", "follow up").stdout, "turn2-done\n")
        self.assertEqual(len(self.api.requests), 4)

        # Turn 1 Step 2 (same-turn tool loop): raw unencrypted rs_1 AND encrypted rs_2 both replayed.
        step2_input = self.api.requests[1][2]["input"]
        self.assertIn(raw_step1, step2_input)
        self.assertIn(enc_step1, step2_input)

        # Turn 2 Step 1 (after new user_input): Turn 1 raw unencrypted items dropped, rs_2 preserved.
        step3_input = self.api.requests[2][2]["input"]
        step3_dump = json.dumps(step3_input)
        self.assertNotIn(raw_step1, step3_input)
        self.assertNotIn("step1-cot", step3_dump)
        self.assertNotIn("rs_1", step3_dump)
        self.assertNotIn("rs_null", step3_dump)
        self.assertNotIn("rs_empty", step3_dump)
        self.assertIn(enc_step1, step3_input)
        self.assertIn(resp_msg("assistant", "turn1-done"), step3_input)

        # Turn 2 Step 2 (active Turn 2 tool loop): Turn 2 raw rs_t2 kept, Turn 1 raw still dropped,
        # and Turn 1 encrypted rs_2 still preserved.
        step4_input = self.api.requests[3][2]["input"]
        step4_dump = json.dumps(step4_input)
        self.assertIn(raw_turn2, step4_input)
        self.assertIn(enc_step1, step4_input)
        self.assertNotIn(raw_step1, step4_input)
        self.assertNotIn("step1-cot", step4_dump)
        self.assertNotIn("rs_1", step4_dump)
        self.assertNotIn("rs_null", step4_dump)
        self.assertNotIn("rs_empty", step4_dump)

        # Exact `kilncode context --step N` match on every step.
        for step in range(1, 5):
            self.assertEqual(self.context("rsn_hygiene", step), self.api.requests[step - 1][2])

    # 6. Parallel read-only read_file execution & serialized edit_file
    def test_parallel_readonly_read_file_and_serialized_edit_file(self):
        for i in range(6):
            if i != 2:
                (self.root / f"f{i}.txt").write_text(f"content-{i}\n")
        read_calls = [
            call("read_file", {"path": "missing.txt" if i == 2 else f"f{i}.txt"}, f"r{i}")
            for i in range(6)
        ]
        edit_calls = [
            call("edit_file", {"path": "f0.txt", "old_str": "content-0", "new_str": "step-1"}, "e0"),
            call("edit_file", {"path": "f0.txt", "old_str": "step-1", "new_str": "step-2"}, "e1"),
            call("edit_file", {"path": "f1.txt", "old_str": "NO_MATCH", "new_str": "bad"}, "e_bad"),
            call("edit_file", {"path": "f5.txt", "old_str": "content-5", "new_str": "edited-5"}, "e2"),
        ]
        self.sequence(answer(*read_calls), answer(*edit_calls), answer(text="parallel-batch-ok"))
        res = self.cli("run", "--name", "par6", "read six then edit", code=1)
        self.assertEqual(res.stdout, "parallel-batch-ok\n")

        # Parallel read batch emits all 6 headers up front before committing the mid-batch error;
        # serialized edit_file commits e_bad's error BEFORE starting e2 (f5.txt).
        lines = res.stderr.splitlines()
        r5_idx = next(i for i, l in enumerate(lines) if '→ read_file "f5.txt"' in l)
        missing_err_idx = next(
            i for i, l in enumerate(lines) if "error" in l and "missing.txt" in l
        )
        self.assertLess(r5_idx, missing_err_idx, res.stderr)

        e_bad_err_idx = next(
            i for i, l in enumerate(lines) if "found 0 matches in f1.txt" in l
        )
        e2_start_idx = next(i for i, l in enumerate(lines) if '→ edit_file "f5.txt"' in l)
        self.assertLess(e_bad_err_idx, e2_start_idx, res.stderr)

        # Deterministic call_id order in both canonical log and next request wire payload.
        tool_results = [e["payload"] for e in self.events("par6") if e["type"] == "tool_result"]
        self.assertEqual([r["call_id"] for r in tool_results[:6]], [f"r{i}" for i in range(6)])
        self.assertEqual(tool_results[2]["status"], "error")
        for idx in (0, 1, 3, 4, 5):
            self.assertEqual(tool_results[idx]["status"], "ok")
        wire_out_ids = [
            item["call_id"]
            for item in self.api.requests[1][2]["input"]
            if item.get("type") == "function_call_output"
        ]
        self.assertEqual(wire_out_ids, [f"r{i}" for i in range(6)])

        # ReadCommit LRU seen_ enabled subsequent edits, and chained same-file edits serialized cleanly.
        self.assertEqual((self.root / "f0.txt").read_text(), "step-2\n")
        self.assertEqual((self.root / "f5.txt").read_text(), "edited-5\n")

    # 7a. Mid-stream Shift+Tab mode toggle + Enter steering preempts < 2s with zero bogus queue pause
    def test_tui_midstream_shift_tab_toggle_and_enter_preemption_no_queue_pause(self):
        stream_started = threading.Event()
        stream_release = threading.Event()
        self.addCleanup(stream_release.set)
        sse_requests = []

        class SlowSSEHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                sse_requests.append(body)
                idx = len(sse_requests)
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()
                with contextlib.suppress(BrokenPipeError, ConnectionResetError, OSError):
                    if idx == 1:
                        for ev in (
                            {"type": "response.created", "response": {"id": "r_st", "status": "in_progress"}},
                            {"type": "response.output_text.delta", "delta": "draft-before-toggle"},
                        ):
                            self.wfile.write(("data: " + json.dumps(ev) + "\r\n\r\n").encode())
                            self.wfile.flush()
                        stream_started.set()
                        stream_release.wait(10)
                        done_ev = {"type": "response.completed", "response": answer(text="stale")}
                        self.wfile.write(("data: " + json.dumps(done_ev) + "\r\n\r\n").encode())
                        self.wfile.flush()
                    else:
                        self.wfile.write(openai_sse(text="preempted-after-toggle"))
                        self.wfile.flush()

        srv = self.start_server(SlowSSEHandler)
        self.config(profiles(f"http://127.0.0.1:{srv.server_port}"))

        w = self.open_win("stmode")
        self.send_cr(w, "draw dark pelican")
        self.assertTrue(stream_started.wait(4))
        buf = w.expect("draft-before-toggle", timeout=3)
        os.write(w.master, b"\033[Z")  # Shift+Tab toggles full -> auto mid-stream
        buf += w.expect("已切换至 auto 模式", timeout=3)
        t0 = time.monotonic()
        self.send_cr(w, "改成白底静态图")
        buf += w.expect("preempted-after-toggle", timeout=4)
        elapsed = time.monotonic() - t0
        buf += w.expect("stmode ›", timeout=3)

        w.exit()
        self.assertLess(elapsed, 2.0, f"expected <2s preemption after Shift+Tab, took {elapsed:.2f}s")
        self.assertNotIn("队列已暂停", buf)
        self.assertIn("已注入补充指令", buf)
        self.assertEqual(len(sse_requests), 2)
        for req in sse_requests:
            self.assertNotIn("instructions", req)
        self.assertEqual(sse_requests[1]["input"][:3], sse_requests[0]["input"][:3])
        self.assertIn("改成白底静态图", json.dumps(sse_requests[1], ensure_ascii=False))
        self.assertIn("permission_mode: auto", wire_dev_texts(sse_requests[1])[-1])
        self.assertIsNotNone(wire_find_message(sse_requests[1], "user", "<permission_mode>auto</permission_mode>"))
        st_events = self.events("stmode")
        self.assertEqual(sum(e["type"] == "session_meta" and e["payload"].get("kind") == "setup" for e in st_events), 1)
        st_deltas = [e["payload"] for e in st_events if e["type"] == "context_delta"]
        self.assertEqual({d["role"] for d in st_deltas}, {"developer", "user"})
        self.assertEqual(self.context("stmode", 1), sse_requests[0])
        self.assertEqual(self.context("stmode", 2), sse_requests[1])

    # 7b. Tool-phase UTF-8 Backspace typeahead correction + neutral skipped tool glyph (no red ×)
    def test_tui_tool_phase_utf8_backspace_typeahead_and_neutral_skipped_icon(self):
        target = self.root / "protected.txt"
        target.write_text("KEEP")
        started = self.root / "bs_started"
        rel = self.root / "bs_release"
        hold_cmd = (
            "touch bs_started; while [ ! -f bs_release ]; do sleep 0.05; done; echo tool1-done"
        )
        self.sequence(
            answer(
                call("shell", {"command": hold_cmd}, "b1"),
                call("edit_file", {
                    "path": "protected.txt", "replace_all": True, "new_str": "OVERWRITTEN"
                }, "b2"),
            ),
            answer(text="utf8-steer-ok"),
        )
        # Keep color enabled to verify skipped Tool 2 renders neutrally with ↷ and no red ×.
        color_env = {k: v for k, v in self.env.items() if k != "NO_COLOR"}
        w = self.open_win("bswin", env=color_env)
        self.send_cr(w, "run then edit")
        self.wait(lambda: started.exists())
        # Two Backspaces must delete two complete 3-byte UTF-8 chars ("错", "误") cleanly.
        os.write(w.master, "保留旧错误\x7f\x7f文件，改写新版\r".encode("utf-8"))
        time.sleep(0.15)
        rel.write_text("go")
        out = w.expect("utf8-steer-ok", timeout=6)
        out += w.expect("bswin ›", timeout=3)

        self.assertEqual(target.read_text(), "KEEP")
        req2_json = json.dumps(self.api.requests[1][2], ensure_ascii=False)
        self.assertIn("保留旧文件，改写新版", req2_json)
        self.assertNotIn("错误", req2_json)
        self.assertNotIn("错", req2_json)
        self.assertNotIn("误", req2_json)

        tr = {e["payload"]["call_id"]: e["payload"] for e in self.events("bswin") if e["type"] == "tool_result"}
        self.assertEqual(tr["b2"]["status"], "skipped_by_steering")
        self.assertIn("↷", out)
        self.assertIn("已跳过（新引导）", out)
        self.assertNotIn("× edit_file", out)
        skip_lines = [l for l in out.splitlines() if "已跳过（新引导）" in l]
        self.assertTrue(skip_lines, out)
        for line in skip_lines:
            self.assertNotIn("\033[38;5;210m", line)
            self.assertNotIn("×", line)

    # 7c. Multi-chunk reasoning_summary_text.delta + reasoning_summary_part.added in Ctrl+O view
    def test_tui_reasoning_summary_deltas_and_part_break_in_ctrl_o_detail_view(self):
        summary_stream = stream(
            {"type": "response.created", "response": {"id": "r_sum", "status": "in_progress"}},
            {"type": "response.output_item.added", "output_index": 0,
             "item": {"type": "reasoning", "id": "rs_sum"}},
            {"type": "response.reasoning.delta", "delta": "RAW_COT_HIDDEN_IN_DETAIL"},
            {"type": "response.reasoning_summary_part.added", "summary_index": 0},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 0, "delta": "Inspect"},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 0, "delta": "ing "},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 0, "delta": "work"},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 0, "delta": "space "},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 0, "delta": "files."},
            {"type": "response.reasoning_summary_part.added", "summary_index": 1},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 1, "delta": "Plan"},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 1, "delta": "ning "},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 1, "delta": "clean "},
            {"type": "response.reasoning_summary_text.delta", "summary_index": 1, "delta": "edit."},
            {"type": "response.output_text.delta", "delta": "summary-view-done"},
            {"type": "response.completed", "response": answer(text="summary-view-done")},
        )
        self.sequence(summary_stream)
        w = self.open_win("rsview", dims=(28, 110))
        self.send_cr(w, "summarize plan")
        w.expect("summary-view-done", timeout=5)
        w.expect("rsview ›", timeout=3)
        os.write(w.master, b"\x0f")  # Ctrl+O opens execution detail view
        detail = w.expect("Esc / Ctrl+O 返回", timeout=4)
        self.assertIn("执行详情", detail)
        self.assertIn("摘要  Inspecting workspace files.", detail)
        self.assertIn("Planning clean edit.", detail)
        self.assertLess(detail.index("摘要  Inspecting workspace files."), detail.index("Planning clean edit."))
        self.assertNotIn("files.Planning", detail)
        self.assertNotIn("RAW_COT_HIDDEN_IN_DETAIL", detail)
        os.write(w.master, b"\x0f")

    # 8. Codex P2-1 wire parity: /swarm immutable prefix + tail delta, Anthropic cache_control, normalize_history
    def test_codex_swarm_delta_anthropic_cache_control_and_normalize_history(self):
        # A. /swarm wave transition keeps input[0..2] byte-identical & appends developer context_delta.
        self.sequence(
            answer(call("spawn_unit", {"units": [{"name": "u1", "task": "check", "files": []}]}, "sp1")),
            answer(text="unit-done"),
            answer(text="swarm-delta-ok"),
        )
        res = self.cli("swarm", "--name", "sw_delta", "delegate work")
        self.assertEqual(res.stdout, "swarm-delta-ok\n")
        req1, req2 = self.api.requests[0][2], self.api.requests[2][2]
        self.assertNotIn("instructions", req1)
        self.assertNotIn("instructions", req2)
        self.assertEqual(req2["input"][:3], req1["input"][:3])
        sw_evs = self.events("sw_delta")
        self.assertEqual(sum(e["type"] == "session_meta" and e["payload"].get("kind") == "setup" for e in sw_evs), 1)
        sw_deltas = [e["payload"] for e in sw_evs if e["type"] == "context_delta"]
        self.assertEqual(len(sw_deltas), 1)
        self.assertEqual((sw_deltas[0]["role"], sw_deltas[0]["section"]), ("developer", "swarm"))
        self.assertIn("has completed successfully", sw_deltas[0]["text"])
        self.assertEqual(req2["input"][-1], resp_msg("developer", sw_deltas[0]["text"]))
        fco_idx = next(i for i, item in enumerate(req2["input"]) if item.get("type") == "function_call_output")
        self.assertLess(fco_idx, len(req2["input"]) - 1)
        self.assertEqual(self.context("sw_delta", 1), req1)
        self.assertEqual(self.context("sw_delta", 2), req2)

        # B. Anthropic /v1/messages structured system array with cache_control + prepended user_context.
        ant_root = self.base / "ant_cache_case"
        ant_root.mkdir()
        (ant_root / "AGENTS.md").write_text("Anthropic repo convention.\n", encoding="utf-8")
        self.api.requests.clear()
        self.sequence(anthropic(text="ant-ok"))
        res_ant = self.cli("run", "--name", "ant_cache", "--commander", "budget", "ping ant", cwd=ant_root)
        self.assertEqual(res_ant.stdout, "ant-ok\n")
        path, _, ant_req = self.api.requests[0]
        self.assertEqual(path, "/v1/messages")
        self.assertNotIn("instructions", ant_req)
        self.assertIsInstance(ant_req["system"], list)
        self.assertEqual(len(ant_req["system"]), 2)
        for blk in ant_req["system"]:
            self.assertEqual(blk["type"], "text")
            self.assertEqual(blk["cache_control"], {"type": "ephemeral"})
        self.assertIn("<permissions instructions>", ant_req["system"][1]["text"])
        self.assertIn("# Role: Commander", ant_req["system"][1]["text"])
        first_msg = ant_req["messages"][0]
        self.assertEqual(first_msg["role"], "user")
        self.assertEqual(len(first_msg["content"]), 2)
        self.assertIn("<environment_context>", first_msg["content"][0]["text"])
        self.assertIn("Anthropic repo convention.", first_msg["content"][0]["text"])
        self.assertEqual(first_msg["content"][1], {"type": "text", "text": "ping ant"})
        self.assertEqual(json.loads(self.cli("context", "ant_cache", "--step", "1", cwd=ant_root).stdout), ant_req)

        # C. normalize_history splices synthetic "aborted" output at index+1 and strips orphan outputs.
        self.api.requests.clear()
        self.sequence(answer(text="initial-ok"))
        self.assertEqual(self.cli("run", "--name", "norm_hist", "start").stdout, "initial-ok\n")
        log_path = next(self.home.rglob("norm_hist.jsonl"))
        rows = [json.loads(line) for line in log_path.read_text(encoding="utf-8").splitlines()]
        model_req = next(r for r in rows if r["type"] == "model_request")
        base_ev = {k: v for k, v in model_req.items() if k not in ("seq", "parent_seq", "type", "payload")}
        seq = rows[-1]["seq"]
        def add(ev_type, payload):
            nonlocal seq
            seq += 1
            rows.append({**base_ev, "seq": seq, "parent_seq": seq - 1, "type": ev_type, "payload": payload})
        add("assistant_output", {"text": "", "usage": {}, "final": False})
        add("tool_call", {"call_id": "call_unpaired_a", "name": "read_file", "arguments": {"path": "a.txt"}})
        add("tool_call", {"call_id": "call_unpaired_b", "name": "read_file", "arguments": {"path": "b.txt"}})
        add("tool_result", {"call_id": "call_orphan_z", "name": "read_file", "status": "ok", "content": "stale orphan"})
        add("user_input", {"turn_id": 2, "text": "after crash", "label": "after crash", "swarm": False})
        add("model_request", model_req["payload"])
        log_path.write_text("\n".join(json.dumps(r, ensure_ascii=False) for r in rows) + "\n", encoding="utf-8")

        ctx2 = self.context("norm_hist", 2)
        conv = wire_conv(ctx2)
        fc_b_idx = next(i for i, item in enumerate(conv) if item.get("call_id") == "call_unpaired_b")
        self.assertEqual(conv[fc_b_idx + 1], {"type": "function_call_output", "call_id": "call_unpaired_a", "output": "error: aborted"})
        self.assertEqual(conv[fc_b_idx + 2], {"type": "function_call_output", "call_id": "call_unpaired_b", "output": "error: aborted"})
        self.assertEqual(conv[fc_b_idx + 3], resp_msg("user", "after crash"))
        ctx2_dump = json.dumps(ctx2, ensure_ascii=False)
        self.assertNotIn("call_orphan_z", ctx2_dump)
        self.assertNotIn("stale orphan", ctx2_dump)


if __name__ == "__main__":
    unittest.main()
