"""Permanent automated mock-upstream regression suite for Phase-2 Codex parity."""
import contextlib
import http.server
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import threading
import time
import unittest

from support import (
    BIN, CLI, Window, answer, call, outputs, profiles, stream, wire_user_prompts,
)

ANSI_SGR_RE = re.compile(r"\x1b\[[0-9;]*m")


def sse_line(event):
    return ("data: " + json.dumps(event, ensure_ascii=False) + "\r\n\r\n").encode("utf-8")


def openai_sse(text="", calls=(), chunks=()):
    events = [{"type": "response.created", "response": {"id": "resp_p2", "status": "in_progress"}}]
    for chunk in chunks:
        events.append({"type": "response.output_text.delta", "delta": chunk})
    if text and not chunks:
        events.append({"type": "response.output_text.delta", "delta": text})
    final_text = "".join(chunks) if chunks else text
    events.append({"type": "response.completed", "response": answer(*calls, text=final_text)})
    return stream(*events)


class CodexParityV2(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.env["NO_COLOR"] = "1"
        for k in ("OPENAI_API_KEY", "ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN", "COLORFGBG", "KILNCODE_SANDBOX"):
            self.env.pop(k, None)

    def color_env(self):
        return {k: v for k, v in self.env.items() if k not in ("NO_COLOR", "COLORFGBG")}

    def open_win(self, name, *extra, dims=(32, 118), env=None):
        w = Window(env or self.env, self.root, name, *extra, dimensions=dims)
        self.addCleanup(w.exit)
        w.expect(name + " ›", timeout=5)
        return w

    def send_cr(self, w, text):
        os.write(w.master, (text + "\r").encode("utf-8"))

    def start_server(self, handler_cls):
        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler_cls)
        thread = threading.Thread(target=srv.serve_forever, args=(0.02,), daemon=True)
        thread.start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        return srv

    def tool_results(self, name):
        return {
            e["payload"]["call_id"]: e["payload"]
            for e in self.events(name)
            if e["type"] == "tool_result"
        }

    def audits(self, name):
        return [e["payload"] for e in self.events(name) if e["type"] == "audit_decision"]

    def rpc_expect_wl_rejected(self, corps, approval_id, expected="cannot whitelist policy-restricted request"):
        res = self.cli(
            "rpc", corps,
            json.dumps({"op": "resolve_approval", "approval_id": approval_id, "decision": "allow_and_whitelist"}),
            code=1,
        )
        self.assertIn(expected, res.stderr)

    def wait_pending(self, corps, seen_ids=()):
        seen = set(seen_ids)
        return self.wait(lambda: next(
            (r for r in self.rpc(corps).get("pending_approvals", []) if r["approval_id"] not in seen),
            None,
        ))

    # 1. apply_patch engine, CAS, rollback, and --mode auto delete whitelist policy
    def test_01_apply_patch_engine_cas_rollback_and_auto_delete_policy(self):
        # A. Positive: multi-file Add + Pass-4 Unicode/CRLF Update + Move + Delete + lenient heredoc + rollback.
        doc_orig = "title\r\nfoo \u2014 \u201cbar\u201d\u00a0end\r\nkeep\r\n".encode("utf-8")
        mod_orig = b"def greet():\n    return 'old'\n"
        obs_orig = b"obsolete\n"
        (self.root / "doc.txt").write_bytes(doc_orig)
        (self.root / "old_mod.py").write_bytes(mod_orig)
        (self.root / "obsolete.txt").write_bytes(obs_orig)

        patch_ok = (
            "<<'EOF'\n"
            "*** Begin Patch\n"
            "*** Add File: added/hello.txt\n"
            "+line one\n"
            "+line two\n"
            "*** Update File: doc.txt\n"
            "@@ title\n"
            '-  foo - "bar" end  \n'
            '+foo - "baz" end\n'
            " keep\n"
            "*** Update File: old_mod.py\n"
            "*** Move to: moved/new_mod.py\n"
            "@@ def greet():\n"
            "-    return 'old'\n"
            "+    return 'new'\n"
            "*** Delete File: obsolete.txt\n"
            "*** End Patch\n"
            "EOF\n"
        )
        self.sequence(
            answer(
                call("read_file", {"path": "doc.txt"}, "r_doc"),
                call("read_file", {"path": "old_mod.py"}, "r_mod"),
                call("read_file", {"path": "obsolete.txt"}, "r_obs"),
            ),
            answer(call("apply_patch", {"patch": patch_ok}, "ap_pos")),
            answer(text="patch-pos-ok"),
        )
        self.assertEqual(self.cli("run", "--name", "ap_pos", "apply multi patch").stdout, "patch-pos-ok\n")
        tr = self.tool_results("ap_pos")
        self.assertEqual(tr["ap_pos"]["status"], "ok")
        for needle in ("Success. Updated the following files:", "A added/hello.txt",
                       "M doc.txt", "R old_mod.py -> moved/new_mod.py", "D obsolete.txt"):
            self.assertIn(needle, tr["ap_pos"]["content"])
        self.assertEqual((self.root / "added/hello.txt").read_bytes(), b"line one\nline two\n")
        self.assertEqual((self.root / "doc.txt").read_bytes(), b'title\r\nfoo - "baz" end\r\nkeep\r\n')
        self.assertFalse((self.root / "old_mod.py").exists())
        self.assertEqual((self.root / "moved/new_mod.py").read_bytes(), b"def greet():\n    return 'new'\n")
        self.assertFalse((self.root / "obsolete.txt").exists())

        # Rollback restores every file byte-for-byte.
        rb = self.cli("rollback", "ap_pos")
        self.assertIn("rolled back", rb.stdout.lower())
        self.assertFalse((self.root / "added/hello.txt").exists())
        self.assertEqual((self.root / "doc.txt").read_bytes(), doc_orig)
        self.assertEqual((self.root / "old_mod.py").read_bytes(), mod_orig)
        self.assertFalse((self.root / "moved/new_mod.py").exists())
        self.assertEqual((self.root / "obsolete.txt").read_bytes(), obs_orig)

        # B. Negative controls: unread existing file rejects atomically (0 partial writes),
        #    duplicate target rejected, workspace escape rejected.
        (self.root / "unread.txt").write_text("UNREAD_ORIG\n", encoding="utf-8")
        (self.root / "read_ok.txt").write_text("READ_ORIG\n", encoding="utf-8")
        bad_unread = (
            "*** Begin Patch\n"
            "*** Add File: no_partial.txt\n+must not land\n"
            "*** Update File: unread.txt\n@@\n-UNREAD_ORIG\n+MODIFIED\n"
            "*** End Patch\n"
        )
        bad_dup = (
            "*** Begin Patch\n"
            "*** Update File: read_ok.txt\n@@\n-READ_ORIG\n+A\n"
            "*** Update File: read_ok.txt\n@@\n-A\n+B\n"
            "*** End Patch\n"
        )
        bad_escape = "*** Begin Patch\n*** Add File: ../escaped_patch.txt\n+pwn\n*** End Patch\n"
        self.sequence(
            answer(call("read_file", {"path": "read_ok.txt"}, "r_ok")),
            answer(
                call("apply_patch", {"patch": bad_unread}, "ap_unread"),
                call("apply_patch", {"patch": bad_dup}, "ap_dup"),
                call("apply_patch", {"patch": bad_escape}, "ap_esc"),
            ),
            answer(text="patch-neg-done"),
        )
        self.assertEqual(self.cli("run", "--name", "ap_neg", "bad patches", code=1).stdout, "patch-neg-done\n")
        trn = self.tool_results("ap_neg")
        self.assertEqual(trn["ap_unread"]["status"], "error")
        self.assertIn("read_file required", trn["ap_unread"]["content"])
        self.assertFalse((self.root / "no_partial.txt").exists())
        self.assertEqual((self.root / "unread.txt").read_text(encoding="utf-8"), "UNREAD_ORIG\n")
        self.assertEqual(trn["ap_dup"]["status"], "error")
        self.assertIn("multiple operations target", trn["ap_dup"]["content"])
        self.assertEqual((self.root / "read_ok.txt").read_text(encoding="utf-8"), "READ_ORIG\n")
        self.assertEqual(trn["ap_esc"]["status"], "error")
        self.assertIn("outside the allowed workspace", trn["ap_esc"]["content"])
        self.assertFalse((self.base / "escaped_patch.txt").exists())

        # C. --mode auto: indented "  *** Delete File:" AND 40-hunk trailing "*** Delete File:"
        #    both set allow_whitelist=false & reject RPC allow_and_whitelist with policy-restricted error.
        (self.root / "victim.txt").write_text("KEEP_VICTIM\n", encoding="utf-8")
        indented_del = "*** Begin Patch\n  *** Delete File: victim.txt\n*** End Patch\n"
        hunks_40 = "*** Begin Patch\n" + "".join(
            f"*** Add File: h_{i:02d}_aaaaaaaaaaaaaaaaaa.txt\n+x\n" for i in range(39)
        ) + "*** Delete File: victim.txt\n*** End Patch\n"
        self.assertLess(len(hunks_40.encode("utf-8")), 4096)

        step = [0]
        def respond_auto_patch(body):
            if body.get("model") == "auditor":
                return answer(text='{"decision":"reject","reason":"delete requires human review"}')
            step[0] += 1
            if step[0] == 1:
                return answer(
                    call("apply_patch", {"patch": indented_del}, "ap_ind"),
                    call("apply_patch", {"patch": hunks_40}, "ap_40"),
                )
            return answer(text="ap-auto-done")

        self.api.respond = respond_auto_patch
        w = self.open_win("ap_auto", "--mode", "auto")
        self.send_cr(w, "delete files")
        seen_ids = set()
        for _ in range(2):
            req = self.wait_pending("ap_auto", seen_ids)
            seen_ids.add(req["approval_id"])
            self.assertEqual(req["tool_name"], "apply_patch")
            self.assertIs(req.get("allow_whitelist"), False)
            self.assertIs(req.get("patch_has_delete"), True)
            self.assertFalse(req.get("arguments_truncated", False))
            self.assertNotIn("whitelist_hash", req)
            self.rpc_expect_wl_rejected("ap_auto", req["approval_id"])
            self.rpc("ap_auto", "resolve_approval", approval_id=req["approval_id"], decision="reject")
        w.expect("ap-auto-done", timeout=6)
        w.expect("ap_auto ›", timeout=3)
        w.exit()
        self.assertEqual((self.root / "victim.txt").read_text(encoding="utf-8"), "KEEP_VICTIM\n")

    # 2. Zero-scan parallel search_files
    def test_02_search_files_zero_scan_parallel_whitelist_and_guards(self):
        (self.root / "src").mkdir()
        (self.root / "src/alpha.py").write_text(
            "def alpha():\n    token = 'NEEDLE_ONE'\n    raw = 'a[unclosed'\n", encoding="utf-8"
        )
        (self.root / "src/beta.cpp").write_text("int beta() { return 42; } // NEEDLE_TWO\n", encoding="utf-8")
        (self.root / ".env").write_text("SECRET=NEEDLE_ONE\n", encoding="utf-8")
        (self.root / ".git").mkdir()
        (self.root / ".git/config").write_text("[core]\n    needle = NEEDLE_ONE\n", encoding="utf-8")
        outside = self.base / "sf_outside.txt"
        outside.write_text("OUTSIDE_NEEDLE_ONE\n", encoding="utf-8")
        (self.root / "sym_out.txt").symlink_to(outside)
        (self.root / "src/sym_in.py").symlink_to(self.root / "src/alpha.py")

        self.api.requests.clear()
        self.sequence(
            answer(
                call("search_files", {"pattern": "NEEDLE_ONE", "glob": "*.py"}, "s_pat"),
                call("search_files", {"glob": "*.{py,cpp}"}, "s_glob"),
                call("search_files", {"pattern": "NO_SUCH_MATCH_ZZZ"}, "s_none"),
                call("search_files", {"pattern": "a[unclosed"}, "s_badre"),
            ),
            answer(text="search-auto-ok"),
        )
        res = self.cli("run", "--name", "sf_auto", "--mode", "auto", "search files")
        self.assertEqual(res.stdout, "search-auto-ok\n")
        self.assertEqual(len(self.api.requests), 2, "whitelisted search_files must invoke 0 auditor calls")
        self.assertEqual(list(self.home.rglob("scan.lock")), [], "zero-scan search_files must never create scan.lock")

        aud = self.audits("sf_auto")
        self.assertEqual(len(aud), 4)
        for a in aud:
            self.assertEqual((a["tool_name"], a["decision"], a["source"]), ("search_files", "allow", "whitelist"))

        # Parallel dispatch emits all 4 headers cleanly.
        self.assertGreaterEqual(res.stderr.count("→ search_files"), 4)
        tr = self.tool_results("sf_auto")
        self.assertEqual(tr["s_pat"]["status"], "ok")
        self.assertIn("src/alpha.py:2:", tr["s_pat"]["content"])
        for forbidden in (".env", ".git", "sym_out.txt", "sym_in.py", "OUTSIDE_NEEDLE_ONE"):
            self.assertNotIn(forbidden, tr["s_pat"]["content"])
        self.assertEqual(tr["s_glob"]["status"], "ok")
        self.assertIn("src/alpha.py", tr["s_glob"]["content"])
        self.assertIn("src/beta.cpp", tr["s_glob"]["content"])
        self.assertNotIn("sym_in.py", tr["s_glob"]["content"])
        self.assertEqual(tr["s_none"]["status"], "ok")
        self.assertEqual(tr["s_none"]["content"], "No matches found.")
        self.assertEqual(tr["s_badre"]["status"], "ok")
        self.assertIn("invalid regex syntax; fell back to literal substring search", tr["s_badre"]["content"])
        self.assertIn("src/alpha.py:3:", tr["s_badre"]["content"])

        # Negative controls: .. escape and direct symlink rejected, still zero scan.lock.
        self.sequence(
            answer(
                call("search_files", {"path": "../"}, "s_esc"),
                call("search_files", {"path": "sym_out.txt"}, "s_sym"),
            ),
            answer(text="search-neg-done"),
        )
        self.cli("run", "--name", "sf_neg", "probe escape", code=0)
        trn = self.tool_results("sf_neg")
        self.assertEqual(trn["s_esc"]["status"], "error")
        self.assertIn("outside the allowed workspace", trn["s_esc"]["content"])
        self.assertEqual(trn["s_sym"]["status"], "error")
        self.assertIn("symbolic", trn["s_sym"]["content"])
        self.assertEqual(list(self.home.rglob("scan.lock")), [])

    # 3. Codex exec_policy AST/segment danger gate, banned prefixes, and OutsideWorkspaceAccess
    def test_03_exec_policy_ast_danger_gate_banned_prefixes_and_outside_warning(self):
        (self.root / "backups").mkdir()
        (self.root / "backups/keep.txt").write_text("SAFE_BACKUP\n", encoding="utf-8")
        auditor_payloads = []
        turn_idx = [0]

        def respond_policy(body):
            if body.get("model") == "auditor":
                auditor_payloads.append(json.loads(wire_user_prompts(body)[0]))
                return answer(text='{"decision":"reject","reason":"auditor rejected"}')
            turn_idx[0] += 1
            if turn_idx[0] == 1:
                return answer(
                    call("shell", {"command": "find backups; rm -rf backups; ls -la"}, "d_rm"),
                    call("shell", {"command": "git reset --hard HEAD"}, "d_git"),
                    call("shell", {"command": "env " * 9 + "echo hi"}, "d_env9"),
                )
            if turn_idx[0] == 2:
                return answer(text="danger-phase-done")
            if turn_idx[0] == 3:
                return answer(
                    call("shell", {"command": "bash -c 'echo hi'"}, "b_bash"),
                    call("shell", {"command": "python3 -c 'print(1)'"}, "b_py"),
                    call("shell", {"command": "cat /etc/passwd"}, "o_etc"),
                    call("shell", {"command": "echo safe_contrast"}, "p_safe"),
                )
            return answer(text="banned-phase-done")

        self.api.respond = respond_policy
        w = self.open_win("ep_auto", "--mode", "auto")

        # Turn 1: 3 deterministic danger commands bypass LLM Auditor completely (0 auditor calls).
        self.send_cr(w, "run danger probes")
        seen_ids = set()
        for idx in range(3):
            req = self.wait_pending("ep_auto", seen_ids)
            seen_ids.add(req["approval_id"])
            self.assertIs(req.get("allow_whitelist"), False)
            self.assertNotIn("whitelist_hash", req)
            if idx == 0:
                self.rpc_expect_wl_rejected("ep_auto", req["approval_id"])
            self.rpc("ep_auto", "resolve_approval", approval_id=req["approval_id"], decision="reject")
        w.expect("danger-phase-done", timeout=6)
        w.expect("ep_auto ›", timeout=3)
        self.assertEqual(len(auditor_payloads), 0, "deterministic danger gate must bypass LLM Auditor")
        self.assertEqual((self.root / "backups/keep.txt").read_text(encoding="utf-8"), "SAFE_BACKUP\n")

        policy_audits = self.audits("ep_auto")
        self.assertEqual(len(policy_audits), 3)
        self.assertEqual([a["source"] for a in policy_audits], ["policy", "policy", "policy"])
        self.assertEqual(
            [a["danger_code"] for a in policy_audits],
            ["ForcedRm", "DestructiveGit", "WrapperDepthExceeded"],
        )

        # Turn 2: banned prefixes (allow_whitelist=False), OutsideWorkspaceAccess (danger_warning),
        #         and positive control echo (allow_whitelist=True).
        self.send_cr(w, "run banned and outside probes")
        pending_t2 = []
        for _ in range(4):
            req = self.wait_pending("ep_auto", seen_ids)
            seen_ids.add(req["approval_id"])
            pending_t2.append(req)
            if req["arguments"].get("command", "").startswith(("bash -c", "python3 -c")):
                self.rpc_expect_wl_rejected("ep_auto", req["approval_id"])
            self.rpc("ep_auto", "resolve_approval", approval_id=req["approval_id"], decision="reject")
        w.expect("banned-phase-done", timeout=6)
        w.expect("ep_auto ›", timeout=3)
        w.exit()

        by_cmd = {r["arguments"]["command"]: r for r in pending_t2}
        self.assertIs(by_cmd["bash -c 'echo hi'"]["allow_whitelist"], False)
        self.assertIs(by_cmd["python3 -c 'print(1)'"]["allow_whitelist"], False)
        self.assertIs(by_cmd["echo safe_contrast"]["allow_whitelist"], True)

        aud_by_cmd = {p["arguments"]["command"]: p for p in auditor_payloads}
        self.assertIn("cat /etc/passwd", aud_by_cmd)
        warn = aud_by_cmd["cat /etc/passwd"].get("danger_warning", {})
        self.assertEqual(warn.get("code"), "OutsideWorkspaceAccess")
        self.assertIn("/etc/passwd", warn.get("reason", ""))

    # 4. OS-level WorkspaceWrite sandbox (--mode auto)
    def test_04_os_workspace_write_sandbox_isolation_and_git_commit(self):
        # Probe whether kernel OS sandbox is active in this environment.
        def allow_auditor_or(reply_iter):
            def handler(body):
                if body.get("model") == "auditor":
                    return answer(text='{"decision":"allow","reason":"test sandbox"}')
                return next(reply_iter)
            return handler

        self.api.respond = allow_auditor_or(iter([
            answer(call("shell", {"command": "echo sb_probe_ok"}, "p0")),
            answer(text="probe-done"),
        ]))
        probe_res = subprocess.run(
            [BIN, "run", "--name", "sb_probe", "--mode", "auto", "probe"],
            cwd=self.root, text=True, capture_output=True,
            env={**self.env, "KILNCODE_SANDBOX": "strict"}, timeout=15,
        )
        if probe_res.returncode != 0 and "unavailable" in (probe_res.stderr + probe_res.stdout).lower():
            self.skipTest("OS sandbox unavailable in this environment")
        self.assertEqual(probe_res.returncode, 0, (probe_res.stdout, probe_res.stderr))

        # Initialize a clean git repository + .kilncode metadata directory in workspace.
        for gcmd in (
            ["git", "init", "-b", "main"],
            ["git", "config", "user.email", "test@example.com"],
            ["git", "config", "user.name", "Test"],
        ):
            subprocess.run(gcmd, cwd=self.root, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        (self.root / "init.txt").write_text("init\n", encoding="utf-8")
        subprocess.run(["git", "add", "init.txt"], cwd=self.root, check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["git", "commit", "-m", "initial"], cwd=self.root, check=True, stdout=subprocess.DEVNULL)
        (self.root / ".kilncode").mkdir(exist_ok=True)
        (self.root / ".kilncode/keep.txt").write_text("KEEP\n", encoding="utf-8")

        # Positive: write inside workspace + legitimate git add && git commit succeed in --mode auto.
        self.api.respond = allow_auditor_or(iter([
            answer(
                call("shell", {"command": "echo inside_ok > inside.txt && cat inside.txt"}, "sb_in"),
                call("shell", {"command": "git add inside.txt && git commit -m 'sandbox commit'"}, "sb_commit"),
            ),
            answer(text="sandbox-pos-ok"),
        ]))
        self.assertEqual(
            self.cli("run", "--name", "sb_pos", "--mode", "auto", "write and commit").stdout,
            "sandbox-pos-ok\n",
        )
        self.assertEqual((self.root / "inside.txt").read_text(encoding="utf-8"), "inside_ok\n")
        git_msg = subprocess.check_output(["git", "log", "-1", "--pretty=%s"], cwd=self.root, text=True).strip()
        self.assertEqual(git_msg, "sandbox commit")

        # Negative: ../outside, .git/pwn, .kilncode/pwn, AND fake lease="git-write" fail with EROFS.
        self.api.respond = allow_auditor_or(iter([
            answer(
                call("shell", {"command": "echo x > ../outside_pwn"}, "sb_out"),
                call("shell", {"command": "echo x > .git/pwn"}, "sb_git"),
                call("shell", {"command": "echo x > .kilncode/pwn"}, "sb_kiln"),
                call("shell", {"command": "echo x > .git/pwn", "lease": "git-write"}, "sb_fake"),
            ),
            answer(text="sandbox-neg-done"),
        ]))
        self.cli("run", "--name", "sb_neg", "--mode", "auto", "probe sandbox blocks", code=1)
        trn = self.tool_results("sb_neg")
        erofs_pat = r"Read-only file system|Operation not permitted"
        for cid in ("sb_out", "sb_git", "sb_kiln", "sb_fake"):
            self.assertEqual(trn[cid]["status"], "error", trn[cid])
            self.assertRegex(trn[cid]["content"], erofs_pat, trn[cid])
        self.assertFalse((self.base / "outside_pwn").exists())
        self.assertFalse((self.root / ".git/pwn").exists())
        self.assertFalse((self.root / ".kilncode/pwn").exists())

    # 5. Codex UnifiedExec PTY exec_command + write_stdin
    def test_05_unified_exec_pty_python_sigint_and_auto_gating(self):
        # A. Interactive python3 -u -i -> write_stdin print(6*7) -> 42 -> exit(0) code 0.
        py_state = {"step": 0, "sid": 0}

        def respond_py(body):
            py_state["step"] += 1
            s = py_state["step"]
            if s == 1:
                return answer(call("exec_command", {"cmd": "python3 -u -i", "tty": True, "yield_time_ms": 500}, "py1"))
            last_out = outputs(body)[-1]
            if s == 2:
                m = re.search(r"Process running with session ID (\d+)", last_out)
                self.assertIsNotNone(m, last_out)
                py_state["sid"] = int(m.group(1))
                for hdr in ("Chunk ID:", "Wall time:", "Original token count:", "Output:"):
                    self.assertIn(hdr, last_out)
                return answer(call("write_stdin", {
                    "session_id": py_state["sid"], "chars": "print(6*7)\n", "yield_time_ms": 600,
                }, "py2"))
            if s == 3:
                self.assertIn("42", last_out)
                return answer(call("write_stdin", {
                    "session_id": py_state["sid"], "chars": "exit(0)\n", "yield_time_ms": 1200,
                }, "py3"))
            self.assertIn("Process exited with code 0", last_out)
            return answer(text="pty-py-ok")

        self.api.respond = respond_py
        self.assertEqual(self.cli("run", "--name", "pty_py", "run python repl").stdout, "pty-py-ok\n")
        tr_py = self.tool_results("pty_py")
        self.assertTrue(tr_py["py1"]["running"])
        self.assertEqual(tr_py["py1"]["session_id"], py_state["sid"])
        self.assertEqual(tr_py["py3"]["status"], "ok")
        self.assertFalse(tr_py["py3"]["running"])
        self.assertEqual(tr_py["py3"]["exit_code"], 0)

        # B. cat + \x03 SIGINT exits cleanly.
        cat_state = {"step": 0, "sid": 0}

        def respond_cat(body):
            cat_state["step"] += 1
            if cat_state["step"] == 1:
                return answer(call("exec_command", {"cmd": "cat", "tty": True, "yield_time_ms": 300}, "c1"))
            last_out = outputs(body)[-1]
            if cat_state["step"] == 2:
                m = re.search(r"Process running with session ID (\d+)", last_out)
                self.assertIsNotNone(m, last_out)
                cat_state["sid"] = int(m.group(1))
                return answer(call("write_stdin", {
                    "session_id": cat_state["sid"], "chars": "\x03", "yield_time_ms": 1200,
                }, "c2"))
            self.assertIn("Process exited with code 130", last_out)
            return answer(text="pty-cat-ok")

        self.api.respond = respond_cat
        self.assertEqual(self.cli("run", "--name", "pty_cat", "interrupt cat").stdout, "pty-cat-ok\n")
        tr_cat = self.tool_results("pty_cat")
        self.assertFalse(tr_cat["c2"]["running"])
        self.assertEqual(tr_cat["c2"]["exit_code"], 130)

        # C. --mode auto: exec_policy danger gate on exec_command (rm -rf 0-auditor bypass),
        #    empty write_stdin poll whitelisted, non-empty write_stdin gated (allow_whitelist=False).
        (self.root / "pty_keep").mkdir()
        (self.root / "pty_keep/f.txt").write_text("KEEP\n", encoding="utf-8")
        auto_state = {"step": 0, "sid": 0, "auditor_tools": []}

        def respond_pty_auto(body):
            if body.get("model") == "auditor":
                payload = json.loads(wire_user_prompts(body)[0])
                auto_state["auditor_tools"].append(payload["tool_name"])
                if payload["tool_name"] == "write_stdin" and "print(99)" in payload["arguments"].get("chars", ""):
                    return answer(text='{"decision":"reject","reason":"non-empty stdin requires human ok"}')
                return answer(text='{"decision":"allow","reason":"ok"}')
            auto_state["step"] += 1
            s = auto_state["step"]
            if s == 1:
                return answer(call("exec_command", {"cmd": "rm -rf pty_keep", "yield_time_ms": 300}, "ea_rm"))
            if s == 2:
                return answer(call("exec_command", {"cmd": "python3 -u -i", "tty": True, "yield_time_ms": 400}, "ea_py"))
            last_out = outputs(body)[-1]
            if s == 3:
                m = re.search(r"Process running with session ID (\d+)", last_out)
                self.assertIsNotNone(m, last_out)
                auto_state["sid"] = int(m.group(1))
                return answer(call("write_stdin", {"session_id": auto_state["sid"], "chars": "", "yield_time_ms": 500}, "ea_poll"))
            if s == 4:
                return answer(call("write_stdin", {"session_id": auto_state["sid"], "chars": "print(99)\n", "yield_time_ms": 600}, "ea_send"))
            if s == 5:
                self.assertIn("99", last_out)
                return answer(call("write_stdin", {"session_id": auto_state["sid"], "chars": "exit(0)\n", "yield_time_ms": 1200}, "ea_exit"))
            return answer(text="pty-auto-ok")

        self.api.respond = respond_pty_auto
        w = self.open_win("pty_auto", "--mode", "auto")
        self.send_cr(w, "test pty auto policy")
        req_rm = self.wait_pending("pty_auto")
        self.assertEqual(req_rm["tool_name"], "exec_command")
        self.assertIs(req_rm.get("allow_whitelist"), False)
        self.assertEqual(auto_state["auditor_tools"], [], "rm -rf exec_command must bypass LLM Auditor")
        self.rpc_expect_wl_rejected("pty_auto", req_rm["approval_id"])
        self.rpc("pty_auto", "resolve_approval", approval_id=req_rm["approval_id"], decision="reject")

        req_ws = self.wait_pending("pty_auto", {req_rm["approval_id"]})
        self.assertEqual(req_ws["tool_name"], "write_stdin")
        self.assertIs(req_ws.get("allow_whitelist"), False)
        self.assertEqual(req_ws.get("session_cmd"), "python3 -u -i")
        self.rpc_expect_wl_rejected("pty_auto", req_ws["approval_id"])
        self.rpc("pty_auto", "resolve_approval", approval_id=req_ws["approval_id"], decision="allow_once")

        w.expect("pty-auto-ok", timeout=8)
        w.expect("pty_auto ›", timeout=3)
        w.exit()

        self.assertEqual((self.root / "pty_keep/f.txt").read_text(encoding="utf-8"), "KEEP\n")
        self.assertEqual(auto_state["auditor_tools"], ["exec_command", "write_stdin", "write_stdin"])
        au = self.audits("pty_auto")
        self.assertEqual((au[0]["tool_name"], au[0]["source"], au[0].get("danger_code")),
                         ("exec_command", "policy", "ForcedRm"))
        self.assertEqual((au[2]["tool_name"], au[2]["source"], au[2]["decision"]),
                         ("write_stdin", "whitelist", "allow"))

    # 6. Stream-overlapped read-only pre-fetch & retry discard with zero seen_ leak
    def test_06_stream_overlapped_readonly_prefetch_and_retry_discard(self):
        probe_path = self.root / "probe.txt"
        probe_path.write_text("PREFETCH_V1\n", encoding="utf-8")
        (self.root / "second.txt").write_text("SECOND_V1\n", encoding="utf-8")
        never_path = self.root / "never_read.txt"
        never_path.write_text("ORIGINAL_UNREAD\n", encoding="utf-8")

        mode = {"case": "pos", "req": 0}

        class PrefetchSSEHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                _ = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                mode["req"] += 1
                n = mode["req"]
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()
                with contextlib.suppress(BrokenPipeError, ConnectionResetError, OSError):
                    if mode["case"] == "pos":
                        if n == 1:
                            fc0 = {"type": "function_call", "id": "fc_0", "call_id": "pf_1",
                                   "name": "read_file", "arguments": '{"path":"probe.txt"}', "status": "completed"}
                            fc1 = {"type": "function_call", "id": "fc_1", "call_id": "pf_2",
                                   "name": "read_file", "arguments": '{"path":"second.txt"}', "status": "completed"}
                            for ev in (
                                {"type": "response.created", "response": {"id": "r_pf", "status": "in_progress"}},
                                {"type": "response.output_item.added", "output_index": 0,
                                 "item": {**fc0, "arguments": "", "status": "in_progress"}},
                                {"type": "response.function_call_arguments.delta", "output_index": 0,
                                 "delta": '{"path":"probe.txt"}'},
                                {"type": "response.output_item.done", "output_index": 0, "item": fc0},
                            ):
                                self.wfile.write(sse_line(ev))
                                self.wfile.flush()
                            time.sleep(0.25)
                            probe_path.write_text("MUTATED_V2\n", encoding="utf-8")
                            time.sleep(0.15)
                            for ev in (
                                {"type": "response.output_item.done", "output_index": 1, "item": fc1},
                                {"type": "response.completed", "response": answer(fc0, fc1)},
                            ):
                                self.wfile.write(sse_line(ev))
                                self.wfile.flush()
                        else:
                            self.wfile.write(openai_sse(text="prefetch-pos-ok"))
                            self.wfile.flush()
                    else:
                        if n == 1:
                            fc_drop = {"type": "function_call", "id": "fc_d", "call_id": "pf_drop",
                                       "name": "read_file", "arguments": '{"path":"never_read.txt"}',
                                       "status": "completed"}
                            for ev in (
                                {"type": "response.created", "response": {"id": "r_drop", "status": "in_progress"}},
                                {"type": "response.output_item.done", "output_index": 0, "item": fc_drop},
                            ):
                                self.wfile.write(sse_line(ev))
                                self.wfile.flush()
                            time.sleep(0.18)
                            # Drop stream abruptly before response.completed -> retry must discard prefetch!
                        elif n == 2:
                            ed = call("edit_file", {
                                "path": "never_read.txt", "old_str": "ORIGINAL_UNREAD", "new_str": "PWNED",
                            }, "ed_unread")
                            self.wfile.write(openai_sse(calls=[ed]))
                            self.wfile.flush()
                        else:
                            self.wfile.write(openai_sse(text="prefetch-drop-done"))
                            self.wfile.flush()

        srv = self.start_server(PrefetchSSEHandler)
        self.config(profiles(f"http://127.0.0.1:{srv.server_port}"))

        # Positive: pre-fetched probe.txt yields PREFETCH_V1 despite mid-stream disk mutation to MUTATED_V2.
        self.assertEqual(self.cli("run", "--name", "pf_pos", "read both").stdout, "prefetch-pos-ok\n")
        tr_pos = self.tool_results("pf_pos")
        self.assertEqual(tr_pos["pf_1"]["status"], "ok")
        self.assertIn("PREFETCH_V1", tr_pos["pf_1"]["content"])
        self.assertNotIn("MUTATED_V2", tr_pos["pf_1"]["content"])
        self.assertIn("SECOND_V1", tr_pos["pf_2"]["content"])

        # Negative: dropped/retried stream discards pre-fetch with zero Harness::seen_ leak.
        mode["case"], mode["req"] = "neg", 0
        self.assertEqual(self.cli("run", "--name", "pf_neg", "retry edit", code=1).stdout, "prefetch-drop-done\n")
        evs_neg = self.events("pf_neg")
        self.assertTrue(any(e["type"] == "upstream_retry" for e in evs_neg))
        tr_neg = self.tool_results("pf_neg")
        self.assertEqual(tr_neg["ed_unread"]["status"], "error")
        self.assertIn("read_file required", tr_neg["ed_unread"]["content"])
        self.assertEqual(never_path.read_text(encoding="utf-8"), "ORIGINAL_UNREAD\n")

    # 7. Step-wide read budget, non-amnesic compaction (/compact + /clear), & sticky blocked hygiene
    def test_07_step_read_budget_non_amnesic_compaction_and_blocked_hygiene(self):
        # A. context_limit=12000 with 9x7 KiB read_file -> total committed <= 9000B + trim notice;
        #    /compact emits Inspected files: + anti-loop directive; /clear resets cleanly.
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["profiles"]["pair"]["context_limit"] = 12000
        self.config(cfg)
        for i in range(9):
            lines = [f"f{i}_row_{r:03d}_" + ("x" * 60) + "\n" for r in range(100)]
            (self.root / f"big_{i}.txt").write_text("".join(lines), encoding="utf-8")

        self.sequence(
            answer(*[call("read_file", {"path": f"big_{i}.txt"}, f"br{i}") for i in range(9)]),
            answer(text="nine-read-ok"),
            answer(text="after-clear-ok"),
        )
        w = self.open_win("budg")
        self.send_cr(w, "inspect nine big files")
        w.expect("nine-read-ok", timeout=6)
        w.expect("budg ›", timeout=3)

        tr_b = self.tool_results("budg")
        total_bytes = sum(len(tr_b[f"br{i}"]["content"].encode("utf-8")) for i in range(9))
        self.assertLessEqual(total_bytes, 9000, f"expected <= 9000B step read budget, got {total_bytes}")
        self.assertTrue(
            all("[batch trimmed to fit context window" in tr_b[f"br{i}"]["content"] for i in range(9))
        )

        self.send_cr(w, "/compact")
        w.expect("已追加压缩锚点", timeout=4)
        w.expect("budg ›", timeout=3)
        compacts = [e["payload"] for e in self.events("budg") if e["type"] == "compaction"]
        self.assertEqual(len(compacts), 1)
        self.assertEqual(compacts[0]["trigger"], "manual")
        self.assertIn("Inspected files:", compacts[0]["summary"])
        self.assertIn("Already inspected (do NOT re-read all at once", compacts[0]["summary"])
        for i in range(9):
            self.assertIn(f"big_{i}.txt", compacts[0]["inspected_files"])
            self.assertIn(f"big_{i}.txt", compacts[0]["summary"])

        self.send_cr(w, "/clear")
        w.expect("已开始新对话", timeout=4)
        w.expect("budg ›", timeout=3)
        self.send_cr(w, "fresh turn post clear")
        w.expect("after-clear-ok", timeout=5)
        w.expect("budg ›", timeout=3)
        self.send_cr(w, "/compact")
        w.expect("已追加压缩锚点", timeout=4)
        w.expect("budg ›", timeout=3)
        w.exit()

        post_clear_req_dump = json.dumps(self.api.requests[-1][2], ensure_ascii=False)
        self.assertNotIn("Inspected files:", post_clear_req_dump)
        self.assertNotIn("big_0.txt", post_clear_req_dump)
        compacts_all = [e["payload"] for e in self.events("budg") if e["type"] == "compaction"]
        self.assertEqual(compacts_all[1]["trigger"], "clear")
        self.assertNotIn("inspected_files", compacts_all[-1])
        self.assertNotIn("big_0.txt", compacts_all[-1]["summary"])

        # B. Sticky blocked hygiene: 3 positive rc=0 cases + 2 negative rc=1 cases.
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        calc = self.root / "calc.py"
        calc.write_text("def add(a, b):\n    return a - b\n", encoding="utf-8")
        (self.root / "test_calc.py").write_text(
            "import unittest, calc\n"
            "class T(unittest.TestCase):\n"
            "    def test_add(self): self.assertEqual(calc.add(2, 3), 5)\n",
            encoding="utf-8",
        )

        # 1) Pre-fix failing unittest -> edit -> passing unittest -v -> rc=0.
        self.sequence(
            answer(call("shell", {"command": "python3 -m unittest"}, "u_fail")),
            answer(call("read_file", {"path": "calc.py"}, "u_read")),
            answer(call("edit_file", {"path": "calc.py", "old_str": "return a - b", "new_str": "return a + b  # fixed"}, "u_ed")),
            answer(call("shell", {"command": "python3 -m unittest -v"}, "u_pass")),
            answer(text="fixed-verified"),
        )
        self.assertEqual(self.cli("run", "--name", "blk_fix", "fix calc", code=0).stdout, "fixed-verified\n")

        # 2) Read-only diagnostic failing unittest (0 writes) -> rc=0.
        calc.write_text("def add(a, b):\n    return a - b\n", encoding="utf-8")
        self.sequence(
            answer(call("shell", {"command": "python3 -m unittest"}, "d_fail")),
            answer(text="diagnosed-bug"),
        )
        self.assertEqual(self.cli("run", "--name", "blk_diag", "diagnose bug", code=0).stdout, "diagnosed-bug\n")

        # 3) Read-only search no-match exit 1 (portable grep + optional rg) -> rc=0.
        self.sequence(
            answer(call("shell", {"command": "grep NONEXISTENT_ZZZ_TOKEN calc.py"}, "grep_1")),
            answer(text="grep-none"),
        )
        self.assertEqual(self.cli("run", "--name", "blk_grep", "search calc", code=0).stdout, "grep-none\n")
        if shutil.which("rg"):
            self.sequence(
                answer(call("shell", {"command": "rg NONEXISTENT_ZZZ_TOKEN calc.py"}, "rg_1")),
                answer(text="rg-none"),
            )
            self.assertEqual(self.cli("run", "--name", "blk_rg", "search calc rg", code=0).stdout, "rg-none\n")

        # 4) Negative control: shell("false") stays rc=1.
        self.sequence(
            answer(call("shell", {"command": "false"}, "sh_false")),
            answer(text="false-done"),
        )
        self.cli("run", "--name", "blk_false", "run false", code=1)

        # 5) Negative control: failing unittest + edit WITHOUT retest stays rc=1.
        self.sequence(
            answer(call("shell", {"command": "python3 -m unittest"}, "nr_fail")),
            answer(call("read_file", {"path": "calc.py"}, "nr_read")),
            answer(call("edit_file", {"path": "calc.py", "old_str": "return a - b", "new_str": "return a + b"}, "nr_ed")),
            answer(text="edited-no-retest"),
        )
        self.cli("run", "--name", "blk_noret", "edit no retest", code=1)

    # 8. Codex TUI (PTY): Markdown, NO_COLOR, • 已探索, inline diffs, live draft/previews, 3-way approval card
    def test_08_codex_tui_markdown_explore_diffs_draft_and_approval_cards(self):
        # A. Color PTY: • 已探索 grouping (read_file + search_files), colored inline diffs
        #    (edit_file + apply_patch), and incremental colored Markdown (heading/bold/code/fence/table).
        (self.root / "alpha.txt").write_text("old_alpha\n", encoding="utf-8")
        (self.root / "beta.txt").write_text("old_beta\n", encoding="utf-8")
        beta_patch = "*** Begin Patch\n*** Update File: beta.txt\n@@\n-old_beta\n+new_beta\n*** End Patch\n"
        md_chunks = [
            "# Heading One\n",
            "Body with **bold text** and ",
            "`inline_code`.\n",
            "```py\nx = 1 + 2\n```\n",
            "| ColA | ColB |\n| --- | --- |\n| alpha_cell | beta_cell |\n",
        ]
        self.sequence(
            answer(
                call("read_file", {"path": "alpha.txt"}, "t_r1"),
                call("read_file", {"path": "beta.txt"}, "t_r2"),
                call("search_files", {"pattern": "old_"}, "t_s1"),
            ),
            answer(
                call("edit_file", {"path": "alpha.txt", "old_str": "old_alpha", "new_str": "new_alpha"}, "t_ed"),
                call("apply_patch", {"patch": beta_patch}, "t_ap"),
            ),
            openai_sse(chunks=md_chunks),
        )
        wc = self.open_win("tuicolor", dims=(36, 120), env=self.color_env())
        self.send_cr(wc, "explore edit and report")
        out_c = wc.expect("beta_cell", timeout=8) + wc.expect("tuicolor ›", timeout=4)
        wc.exit()

        self.assertIn("• 已探索 · 已读 2 项 · 已搜 1 项", out_c)
        self.assertIn("\033[38;5;217;48;5;52m-old_alpha", out_c)
        self.assertIn("\033[38;5;157;48;5;22m+new_alpha", out_c)
        self.assertIn("\033[38;5;217;48;5;52m-old_beta", out_c)
        self.assertIn("\033[38;5;157;48;5;22m+new_beta", out_c)
        self.assertIn("\033[1;38;5;80mHeading One", out_c)
        self.assertIn("\033[1mbold text", out_c)
        self.assertIn("\033[38;5;222;48;5;236minline_code", out_c)
        self.assertIn("── py", out_c)
        self.assertIn("\033[38;5;252mx = 1 + 2", out_c)
        self.assertIn("─┼─", out_c)
        self.assertIn("alpha_cell", out_c)

        # B. NO_COLOR=1 control: Markdown renders cleanly with 0 ANSI color/SGR escapes.
        self.sequence(openai_sse(chunks=md_chunks))
        wn = self.open_win("tuinc", dims=(36, 120), env=self.env)
        self.send_cr(wn, "plain markdown")
        out_nc = wn.expect("beta_cell", timeout=6) + wn.expect("tuinc ›", timeout=4)
        wn.exit()
        self.assertEqual(ANSI_SGR_RE.findall(out_nc), [], f"unexpected SGR under NO_COLOR=1: {out_nc!r}")
        for tok in ("Heading One", "**bold text**", "`inline_code`", "── py", "x = 1 + 2", "─┼─", "alpha_cell"):
            self.assertIn(tok, out_nc)

        # C. Live visible tool-phase draft + ⏳ 排队消息 (Tab) + ⚡ 中途引导 (Enter) previews.
        started = self.root / "draft_started"
        release = self.root / "draft_release"
        hold_cmd = "touch draft_started; while [ ! -f draft_release ]; do sleep 0.04; done; echo held-ok"
        draft_calls = [0]
        def respond_draft(body):
            draft_calls[0] += 1
            if draft_calls[0] == 1:
                return answer(call("shell", {"command": hold_cmd}, "h1"))
            return answer(text="draft-turn-done")

        self.api.respond = respond_draft
        wd = self.open_win("tuidraft", dims=(30, 118), env=self.color_env())
        self.send_cr(wd, "start held tool")
        self.wait(lambda: started.exists())
        os.write(wd.master, b"LIVE_DRAFT_TOKEN")
        wd.expect("LIVE_DRAFT_TOKEN", timeout=4)
        os.write(wd.master, b"\t")
        wd.expect("⏳ 排队消息", timeout=4)
        os.write(wd.master, b"STEER_PREVIEW_TOKEN\r")
        wd.expect("⚡ 中途引导", timeout=4)
        release.write_text("go", encoding="utf-8")
        wd.expect("draft-turn-done", timeout=6)
        wd.expect("tuidraft ›", timeout=4)
        wd.exit()

        # D. app_ui.cpp 3-way whitelist-disabled hints + formatted apply_patch approval card.
        (self.root / "card_upd.txt").write_text("u1\n", encoding="utf-8")
        (self.root / "card_del.txt").write_text("d1\n", encoding="utf-8")
        card_patch = (
            "*** Begin Patch\n"
            "*** Add File: card_add.txt\n+added_row\n"
            "*** Update File: card_upd.txt\n*** Move to: card_mov.txt\n@@\n-u1\n+u2\n"
            "*** Delete File: card_del.txt\n"
            "*** End Patch\n"
        )
        card_step = [0]
        def respond_cards(body):
            if body.get("model") == "auditor":
                return answer(text='{"decision":"reject","reason":"human review required"}')
            card_step[0] += 1
            if card_step[0] == 1:
                return answer(
                    call("apply_patch", {"patch": card_patch}, "c_ap"),
                    call("write_stdin", {"session_id": 99999, "chars": "Z" * 5000}, "c_tr"),
                    call("shell", {"command": "echo whitelist_ok"}, "c_ok"),
                )
            return answer(text="cards-checked-ok")

        self.api.respond = respond_cards
        wa = self.open_win("tuicard", "--mode", "auto", dims=(36, 120), env=self.env)
        self.send_cr(wa, "trigger three approval cards")

        # Arm 1: formatted apply_patch card + 安全策略禁止加入白名单 (not 参数已脱敏) + '2' blocked.
        card1 = wa.expect("裁决 [1/3]", timeout=6)
        for token in ("[包含删除文件]", "[新增文件] card_add.txt", "[修改文件] card_upd.txt",
                      "[移动至] card_mov.txt", "[删除文件] card_del.txt", "安全策略禁止加入白名单"):
            self.assertIn(token, card1)
        self.assertNotIn("参数已脱敏", card1)
        self.send_cr(wa, "2")
        wa.expect("不可加入白名单，请输入 1 或 3", timeout=4)
        self.send_cr(wa, "3 deny patch")

        # Arm 2: truncated executable arguments -> 参数已截断，不可加入白名单.
        card2 = wa.expect("裁决 [1/3]", timeout=6)
        self.assertIn("参数已截断，不可加入白名单", card2)
        self.assertNotIn("安全策略禁止加入白名单", card2)
        self.send_cr(wa, "3 deny trunc")

        # Contrast: unrestricted shell command still offers 2 放行并加入白名单 ([1/2/3]).
        card3 = wa.expect("裁决 [1/2/3]", timeout=6)
        self.assertIn("2 放行并加入白名单", card3)
        self.send_cr(wa, "3 deny contrast")

        wa.expect("cards-checked-ok", timeout=6)
        wa.expect("tuicard ›", timeout=4)
        wa.exit()


if __name__ == "__main__":
    unittest.main()
