"""Additional security, policy, and config regression tests mixed into Kernel."""
import fcntl
import json
from pathlib import Path
import socket
import subprocess

from support import BIN, KEY, answer, anthropic, call, outputs, profiles, wire_user_prompts


class KernelExtraTests:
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
                req = json.loads(wire_user_prompts(body)[0])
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
                audited.append(json.loads(wire_user_prompts(body)[0]))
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
                req = json.loads(wire_user_prompts(body)[0])
                if req["tool_name"] == "spawn_unit":
                    return answer(text='{"decision":"allow","reason":"allow spawn"}')
                return answer(text='{"decision":"reject","reason":"worker review"}')
            prompt = wire_user_prompts(body)[0]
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
