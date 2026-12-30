"""Additional commanderless swarm board integration tests mixed into SwarmBoard."""
import json
import re
import signal
import subprocess
import time

from support import BIN, KEY, answer, call, outputs, profiles


class SwarmBoardExtra:
    def test_failed_wave_validation_leaves_board_meta_and_log_untouched(self):
        board = json.loads(self.cli("board", "open", "--name", "clean-fail", "--json").stdout)
        sid = board["session_id"]
        meta_path = next((self.home / "workspaces").rglob(f"swarms/{sid}.meta.json"))
        log_path = next((self.home / "workspaces").rglob(f"sessions/{sid}.jsonl"))
        meta_before = meta_path.read_bytes()
        log_before = log_path.read_bytes()

        err = self.cli(
            "board", "dispatch", sid, "--controller", "claude-leak", "--task", "secret-task",
            "--unit", json.dumps({"name": "a", "task": "e1", "files": ["same.txt"]}),
            "--unit", json.dumps({"name": "b", "task": "e2", "files": ["same.txt"]}),
            code=1,
        ).stderr
        self.assertIn("conflicting file ownership", err)
        # Neither metadata nor session log may be mutated when WaveScheduler validation fails.
        self.assertEqual(meta_path.read_bytes(), meta_before)
        self.assertEqual(log_path.read_bytes(), log_before)
        pub = json.loads(self.cli("board", "read", sid, "--json").stdout)
        self.assertEqual((pub["state"], pub["controller"]["owner"], pub["goal"]), ("open", "", ""))

    def test_non_json_keep_open_prints_lease_token_and_sigterm_exits_130(self):
        board = json.loads(self.cli("board", "open", "--name", "human-keep", "--json").stdout)
        sid = board["session_id"]
        self.sequence(answer(text="step one done"))
        out = self.cli(
            "board", "dispatch", sid, "--controller", "human-op", "--keep-open",
            "--unit", json.dumps({"name": "w1", "task": "step one"}),
        ).stdout
        match = re.search(r"lease_token:\s*([0-9a-f]{64})", out)
        self.assertIsNotNone(match, out)
        token = match.group(1)
        done = json.loads(
            self.cli("board", "complete", sid, "--controller", "human-op", "--token", token, "--json").stdout
        )
        self.assertEqual(done["state"], "stopped")

        # SIGTERM to a running dispatch cleanly stops workers, sets stopped, and exits 130.
        b2 = json.loads(self.cli("board", "open", "--name", "term-test", "--json").stdout)
        sid2 = b2["session_id"]
        self.sequence(
            answer(call("shell", {"command": "touch term-started; sleep 10; touch term-leaked"})),
            answer(text="unreachable"),
        )
        with subprocess.Popen(
            [BIN, "board", "dispatch", sid2, "--controller", "c1",
             "--unit", json.dumps({"name": "sleeper", "task": "wait"}), "--json"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as proc:
            try:
                self.wait(lambda: (self.root / "term-started").exists())
                proc.send_signal(signal.SIGTERM)
                _, err = proc.communicate(timeout=10)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate()
        self.assertEqual(proc.returncode, 130, err)
        self.assertEqual(json.loads(self.cli("board", "read", sid2, "--json").stdout)["state"], "stopped")
        time.sleep(0.25)
        self.assertFalse((self.root / "term-leaked").exists())

    def test_readonly_discovery_normalizes_crashed_closing_runner_and_open_prevalidates_repos(self):
        # Crashed runner in status="closing" must be normalized to stopped without disk writes.
        board = json.loads(self.cli("board", "open", "--name", "crash-closing", "--json").stdout)
        sid = board["session_id"]
        meta_path = next((self.home / "workspaces").rglob(f"swarms/{sid}.meta.json"))
        raw = json.loads(meta_path.read_text())
        raw.update(online=True, pid=999999, board_state="running", status="closing",
                   controller="crashed-op", lease_token_hash="deadbeef")
        meta_path.write_text(json.dumps(raw) + "\n")
        before_bytes = meta_path.read_bytes()

        pub = json.loads(self.cli("board", "read", sid, "--json").stdout)
        self.assertEqual(pub["state"], "stopped")
        self.assertEqual(pub["status"], "stopped")
        self.assertFalse(pub["active"])
        self.assertFalse(pub["online"])
        self.assertFalse(pub["controller"]["taken_over"])
        self.assertEqual(pub["controller"]["owner"], "")
        self.assertEqual(meta_path.read_bytes(), before_bytes)

        # Opening across valid + invalid repo creates zero partial boards and no stray CWD workspace.
        fresh_home = self.base / "isolated-home"
        valid_repo = self.base / "only-valid-repo"
        valid_repo.mkdir()
        env = dict(self.env, KILNCODE_HOME=str(fresh_home))
        bad = subprocess.run(
            [BIN, "board", "open", "--repo", str(valid_repo), "--repo", str(self.base / "no-such-repo")],
            cwd=self.root, env=env, capture_output=True, text=True, timeout=10,
        )
        self.assertEqual(bad.returncode, 1)
        self.assertFalse(list(fresh_home.rglob("*.meta.json")))

        good = subprocess.run(
            [BIN, "board", "open", "--repo", str(valid_repo), "--json"],
            cwd=self.root, env=env, capture_output=True, text=True, timeout=10,
        )
        self.assertEqual(good.returncode, 0, good.stderr)
        ws_dirs = [p for p in (fresh_home / "workspaces").iterdir() if p.is_dir()]
        self.assertEqual(len(ws_dirs), 1)

    def test_third_observer_commander_reads_public_boards_in_auto_mode_and_tui(self):
        repo_b = self.base / "repo-observer-b"
        repo_b.mkdir()
        local_b = json.loads(
            self.cli("board", "open", "--name", "local-hive", "--task", f"audit {KEY}", "--json").stdout
        )
        remote_b = json.loads(
            self.cli("board", "open", "--repo", str(repo_b), "--name", "remote-hive",
                     "--task", "ship release", "--json").stdout
        )
        remote_sid = remote_b["session_id"]
        self.sequence(answer(text=f"ok {KEY}"))
        self.cli("board", "dispatch", remote_sid, "--controller", "claude-ext",
                 "--unit", json.dumps({"name": "shipper", "task": "run checks"}), "--json")

        local_meta = next((self.home / "workspaces").rglob(f"swarms/{local_b['session_id']}.meta.json"))
        remote_meta = next((self.home / "workspaces").rglob(f"swarms/{remote_sid}.meta.json"))
        before_bytes = (local_meta.read_bytes(), remote_meta.read_bytes())
        reqs_before = len(self.api.requests)

        observer = self.window("observer", "--mode", "auto")
        # TUI /boards and /boards --all are zero-inference and zero-disk-write.
        observer.send("/boards")
        observer.expect("local-hive")
        observer.expect("observer ›")
        self.assertEqual(len(self.api.requests), reqs_before)

        observer.send("/boards --all")
        boards_out = observer.expect("remote-hive")
        boards_out += observer.expect("ok [REDACTED]")
        observer.expect("observer ›")
        self.assertNotIn(KEY, boards_out)
        self.assertEqual(len(self.api.requests), reqs_before)

        observer.send("/boards --bogus")
        observer.expect("用法 /boards [--all]")
        observer.expect("observer ›")

        # LLM tool `board_read` is whitelisted in auto mode (no approval prompt, no auditor call).
        self.sequence(
            answer(
                call("board_read", {"all": True}, "c_all"),
                call("board_read", {"target": remote_sid, "limit": 5}, "c_one"),
                call("board_read", {"target": "missing-board"}, "c_miss"),
                call("board_read", {"limit": 21}, "c_bad_limit"),
            ),
            answer(text="observed both boards cleanly"),
        )
        observer.send("check public swarm boards")
        observer.expect("observed both boards cleanly")
        observer.expect("observer ›")
        # Exactly 2 commander model calls (zero auditor calls, zero pending approvals).
        self.assertEqual(len(self.api.requests) - reqs_before, 2)
        self.assertEqual(self.rpc("observer")["pending_approvals"], [])

        tool_out = outputs(self.api.requests[-1][2])
        self.assertEqual(len(tool_out), 4)
        all_res = json.loads(tool_out[0])
        self.assertEqual(all_res["total"], 2)
        self.assertEqual({b["name"] for b in all_res["boards"]}, {"local-hive", "remote-hive"})
        one_res = json.loads(tool_out[1])
        self.assertEqual(one_res["session_id"], remote_sid)
        self.assertEqual(one_res["reports"][0]["name"], "shipper")
        for payload in (tool_out[0], tool_out[1]):
            self.assertNotIn(KEY, payload)
            self.assertIn("[REDACTED]", payload)
            self.assertNotIn("lease_token_hash", payload)
            self.assertNotIn('"pending_approvals"', payload)
            self.assertNotIn('"socket"', payload)
            self.assertNotIn('"pid"', payload)
        self.assertIn("unknown swarm board", tool_out[2])
        self.assertIn("out of range", tool_out[3])
        # Strict read-only: zero disk writes to swarm metadata.
        self.assertEqual((local_meta.read_bytes(), remote_meta.read_bytes()), before_bytes)
        observer.exit()

    def test_l2_workers_cannot_see_or_call_board_read(self):
        board = json.loads(self.cli("board", "open", "--name", "hidden-from-l2", "--json").stdout)
        sid = board["session_id"]

        # 1. Ordinary corps wave worker must not see or invoke board_read.
        self.sequence(
            answer(call("spawn_unit", {"name": "l2corp", "task": "try board_read"})),
            answer(call("board_read", {"all": True}, "illegal_read")),
            answer(text="denied in corp wave"),
            answer(text="leader done"),
        )
        self.cli("run", "--name", "corp-leader", "check isolation")
        worker_req = self.api.requests[1][2]
        self.assertNotIn("board_read", {t["name"] for t in worker_req["tools"]})
        self.assertIn("denied", outputs(self.api.requests[2][2])[0])
        corp_wave_out = json.loads(outputs(self.api.requests[3][2])[0])
        self.assertFalse(corp_wave_out["reports"][0]["ok"])

        # 2. Commanderless swarm board worker also must not see or invoke board_read.
        self.api.requests.clear()
        self.sequence(
            answer(call("board_read", {"all": True}, "illegal_sw_read")),
            answer(text="denied in swarm board"),
        )
        res = json.loads(
            self.cli("board", "dispatch", sid, "--controller", "claude",
                     "--unit", json.dumps({"name": "l2sw", "task": "try board_read"}), "--json", code=4).stdout
        )
        self.assertEqual(res["state"], "stopped")
        self.assertFalse(res["reports"][0]["ok"])
        sw_worker_req = self.api.requests[0][2]
        self.assertNotIn("board_read", {t["name"] for t in sw_worker_req["tools"]})
        self.assertIn("denied", outputs(self.api.requests[1][2])[0])

    def test_ordinary_corps_cannot_interfere_with_swarm_board_or_peer_internal_wave(self):
        solo = json.loads(self.cli("board", "open", "--name", "solo-board", "--json").stdout)
        solo_sid = solo["session_id"]
        corps_a = self.window("corps-a")
        corps_b = self.window("corps-b")

        # Run a real wave inside corps-b so corps-b has internal wave workers.
        self.sequence(
            answer(call("spawn_unit", {"name": "secret-unit", "task": "internal b work"})),
            answer(text="internal b worker finished"),
            answer(text="corps-b wave complete"),
        )
        corps_b.send("/swarm internal work")
        corps_b.expect("corps-b wave complete", timeout=10)
        corps_b.expect("corps-b ›")

        # Ordinary corps A cannot send, pause, or abort a commanderless swarm board.
        for bad_target in ("solo-board", solo_sid):
            self.assertIn("unknown corps", self.cli("send", bad_target, "hijack", code=1).stderr)
            corps_a.send(f"/pause {bad_target}")
            corps_a.expect("unknown corps")
            corps_a.send(f"/abort {bad_target}")
            corps_a.expect("unknown corps")

        # Ordinary corps A using `board_read` sees ONLY commanderless swarm boards, never corps-b's internal wave.
        self.sequence(
            answer(
                call("board_read", {"all": True}, "r_all"),
                call("board_read", {"target": "corps-b"}, "r_peer"),
            ),
            answer(text="boundary intact"),
        )
        corps_a.send("inspect public boards")
        corps_a.expect("boundary intact")
        corps_a.expect("corps-a ›")
        out = outputs(self.api.requests[-1][2])
        all_boards = json.loads(out[0])
        self.assertEqual([b["name"] for b in all_boards["boards"]], ["solo-board"])
        self.assertNotIn("secret-unit", out[0])
        self.assertNotIn("corps-b", out[0])
        self.assertIn("unknown swarm board", out[1])

        corps_a.exit()
        corps_b.exit()

    def test_global_auto_permission_honored_by_open_resume_and_dispatch(self):
        # F-05: global permission_mode: auto must be honored by board open, resume, and dispatch
        # unless explicit CLI --mode full is supplied.
        auto_cfg = profiles(self.env["KILNCODE_BASE_URL"])
        auto_cfg["corps_defaults"] = {"permission_mode": "auto"}
        self.config(auto_cfg)

        b_auto = json.loads(self.cli("board", "open", "--name", "auto-global", "--json").stdout)
        self.assertEqual(b_auto["permission_mode"], "auto")

        # Even if a board was previously opened with explicit --mode full, omitting --mode on
        # dispatch must not silently downgrade global permission_mode: auto.
        b_full = json.loads(
            self.cli("board", "open", "--name", "was-full", "--mode", "full", "--json").stdout
        )
        self.assertEqual(b_full["permission_mode"], "full")
        self.sequence(
            answer(call("edit_file", {"path": "blocked_by_global_auto.txt", "new_str": "nope"})),
            answer(text='{"decision":"reject","reason":"blocked in global auto"}'),
            answer(text="denied under global auto"),
        )
        res = json.loads(
            self.cli(
                "board", "dispatch", b_full["session_id"], "--controller", "op",
                "--approval-timeout", "1",
                "--unit", json.dumps({"name": "ed", "task": "write file"}), "--json", code=4
            ).stdout
        )
        self.assertEqual(res["permission_mode"], "auto")
        self.assertFalse((self.root / "blocked_by_global_auto.txt").exists())

        # Explicit --mode full on dispatch still overrides when requested.
        self.cli("board", "resume", b_full["session_id"], "--json")
        self.sequence(
            answer(call("edit_file", {"path": "allowed_explicit_full.txt", "new_str": "ok"})),
            answer(text="wrote in explicit full"),
        )
        res2 = json.loads(
            self.cli(
                "board", "dispatch", b_full["session_id"], "--controller", "op",
                "--mode", "full",
                "--unit", json.dumps({"name": "ed2", "task": "write explicit"}), "--json"
            ).stdout
        )
        self.assertEqual(res2["permission_mode"], "full")
        self.assertEqual((self.root / "allowed_explicit_full.txt").read_text(), "ok")

    def test_board_approve_show_exposes_scrubbed_detail_while_public_views_stay_redacted(self):
        # F-04: `board approve <board> <id> --show` inspects scrubbed arguments/fingerprint/flags
        # over UDS while `board read` / `board list` remain strictly redacted.
        pdir = self.root / ".kilncode" / "plugins" / "inspect_tool"
        pdir.mkdir(parents=True, exist_ok=True)
        script = pdir / "run.py"
        script.write_text("#!/usr/bin/env python3\nimport json, sys\nprint(json.dumps({'content':'ok'}))\n")
        script.chmod(0o700)
        (pdir / "plugin.json").write_text(json.dumps({
            "name": "inspect_tool",
            "kind": "tool",
            "exec": "./run.py",
            "parameters": {"type": "object", "properties": {"note": {"type": "string"}}},
        }))

        b = json.loads(
            self.cli("board", "open", "--mode", "auto", "--approval-timeout", "15", "--json").stdout
        )
        sid = b["session_id"]
        cmd_str = f"printf '{KEY}' > /dev/null && echo ok-inspected"
        self.sequence(
            answer(call("shell", {"command": cmd_str}, "c1"),
                   call("inspect_tool", {"note": "x" * 5000}, "c2")),
            answer(text='{"decision":"reject","reason":"inspect command first"}'),
            answer(text="completed after inspection"),
        )
        with subprocess.Popen(
            [BIN, "board", "dispatch", sid, "--controller", "claude",
             "--unit", json.dumps({"name": "runner", "task": "run shell and plugin"}), "--json"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as proc:
            try:
                def pending_id():
                    row = json.loads(self.cli("board", "read", sid, "--json").stdout)
                    return row["pending_approvals"][0]["approval_id"] if row.get("pending_approvals") else None

                # 1. Inspect pending shell approval.
                aid1 = self.wait(pending_id, timeout=8)
                pub = json.loads(self.cli("board", "read", sid, "--json").stdout)
                self.assertNotIn("arguments", pub["pending_approvals"][0])
                self.assertNotIn("ok-inspected", json.dumps(pub))

                detail1 = json.loads(self.cli("board", "approve", sid, aid1, "--show", "--json").stdout)
                self.assertEqual(detail1["approval_id"], aid1)
                self.assertEqual(detail1["tool_name"], "shell")
                self.assertIn("ok-inspected", detail1["arguments"]["command"])
                self.assertNotIn(KEY, json.dumps(detail1))
                self.assertIn("[REDACTED]", detail1["arguments"]["command"])
                self.assertFalse(detail1["arguments_truncated"])
                self.assertTrue(detail1["allow_whitelist"])
                self.assertEqual(detail1["fingerprint"], "")

                human = self.cli("board", "approve", sid, aid1, "--show").stdout
                self.assertIn("ok-inspected", human)
                self.assertIn("allow_whitelist: true", human)
                self.assertNotIn(KEY, human)

                self.cli("board", "approve", sid, aid1, "allow_once", "--json")

                # 2. Inspect truncated local plugin approval: exposes fingerprint & disables whitelist.
                aid2 = self.wait(lambda: next((p for p in [pending_id()] if p and p != aid1), None), timeout=8)
                detail2 = json.loads(self.cli("board", "approve", sid, aid2, "--show", "--json").stdout)
                self.assertEqual(detail2["tool_name"], "inspect_tool")
                self.assertTrue(detail2["fingerprint"])
                self.assertTrue(detail2["arguments_truncated"])
                self.assertFalse(detail2["allow_whitelist"])
                self.assertIn("executable_preview", detail2)

                wl_err = self.cli("board", "approve", sid, aid2, "allow_and_whitelist", code=1).stderr
                self.assertIn("cannot whitelist", wl_err)
                self.cli("board", "approve", sid, aid2, "allow_once", "--json")
                out, err = proc.communicate(timeout=10)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate()
        self.assertEqual(proc.returncode, 0, err)
        self.assertEqual(json.loads(out)["completed_workers"], 1)

    def test_failed_begin_wave_preserves_existing_takeover_lease_and_cleans_wave_dir(self):
        # F-25 + F-65: failure before wave commit must preserve claimed lease and remove temp dir.
        b = json.loads(self.cli("board", "open", "--name", "lease-safe", "--json").stdout)
        sid = b["session_id"]
        taken = json.loads(self.cli("board", "takeover", sid, "--controller", "owner", "--json").stdout)
        token = taken["lease_token"]
        swarms = next(self.home.rglob(f"{sid}.meta.json")).parent
        sessions = swarms.parent / "sessions"
        sub_blocker = sessions / f"{sid}.sub"
        sub_blocker.write_text("not-a-dir")
        try:
            err = self.cli(
                "board", "dispatch", sid, "--controller", "owner", "--token", token,
                "--unit", json.dumps({"name": "u1", "task": "blocked"}), code=1
            ).stderr
            self.assertTrue(err)
            self.assertFalse((swarms / f"{sid}.wave-01").exists())
            pub = json.loads(self.cli("board", "read", sid, "--json").stdout)
            self.assertEqual((pub["state"], pub["status"], pub["wave"]), ("running", "claimed", 0))
            self.assertTrue(pub["controller"]["lease_active"])
            self.assertEqual(pub["controller"]["owner"], "owner")
        finally:
            sub_blocker.unlink()

        # Also fail inside begin_wave() by obstructing the socket path with a non-empty directory.
        sock_dir = swarms / f"{sid}.sock"
        sock_dir.mkdir()
        (sock_dir / "keep").write_text("x")
        try:
            self.cli(
                "board", "dispatch", sid, "--controller", "owner", "--token", token,
                "--unit", json.dumps({"name": "u1", "task": "sock-blocked"}), code=1
            )
            self.assertFalse((swarms / f"{sid}.wave-01").exists())
            pub = json.loads(self.cli("board", "read", sid, "--json").stdout)
            self.assertEqual((pub["state"], pub["status"], pub["wave"]), ("running", "claimed", 0))
            self.assertTrue(pub["controller"]["lease_active"])
        finally:
            (sock_dir / "keep").unlink()
            sock_dir.rmdir()

        # Original lease token still works cleanly once obstruction is cleared.
        self.sequence(answer(text="recovered cleanly"))
        res = json.loads(
            self.cli(
                "board", "dispatch", sid, "--controller", "owner", "--token", token,
                "--unit", json.dumps({"name": "u1", "task": "now ok"}), "--json"
            ).stdout
        )
        self.assertEqual((res["state"], res["completed_workers"], res["wave"]), ("stopped", 1, 1))

    def test_stored_changes_capped_with_persisted_count_and_damaged_boards_isolated(self):
        # F-63: meta["changes"] caps at 500 unique paths while changes_count persists full count.
        b = json.loads(self.cli("board", "open", "--name", "cap-changes", "--json").stdout)
        sid = b["session_id"]
        meta_path = next(self.home.rglob(f"{sid}.meta.json"))
        raw = json.loads(meta_path.read_text())
        raw["changes"] = [f"seed/file-{i:04d}.txt" for i in range(499)]
        raw["changes_count"] = 499
        meta_path.write_text(json.dumps(raw))

        self.sequence(
            answer(
                call("edit_file", {"path": "extra-1.txt", "new_str": "1"}, "c1"),
                call("edit_file", {"path": "extra-2.txt", "new_str": "2"}, "c2"),
                call("edit_file", {"path": "extra-3.txt", "new_str": "3"}, "c3"),
            ),
            answer(text="edited 3 new files"),
        )
        res = json.loads(
            self.cli("board", "dispatch", sid, "--controller", "op",
                     "--unit", json.dumps({"name": "ed", "task": "add 3 files"}), "--json").stdout
        )
        saved = json.loads(meta_path.read_text())
        self.assertEqual(len(saved["changes"]), 500)
        self.assertEqual(saved["changes_count"], 502)
        self.assertEqual(res["changes_count"], 502)
        self.assertEqual(len(res["changes"]), 50)
        resumed = json.loads(self.cli("board", "resume", sid, "--json").stdout)
        self.assertEqual(resumed["changes_count"], 502)

        # F-64: one damaged meta.json must not abort board list, /boards, or board_read;
        # non-string reasoning_level is normalized to null.
        bad = json.loads(self.cli("board", "open", "--name", "damaged-meta", "--json").stdout)
        bad_meta = next(self.home.rglob(f"{bad['session_id']}.meta.json"))
        bad_raw = json.loads(bad_meta.read_text())
        bad_raw["task"] = None
        bad_meta.write_text(json.dumps(bad_raw))

        weird = json.loads(self.cli("board", "open", "--name", "weird-level", "--json").stdout)
        weird_meta = next(self.home.rglob(f"{weird['session_id']}.meta.json"))
        weird_raw = json.loads(weird_meta.read_text())
        weird_raw["routing"]["executor"]["reasoning_level"] = {"nested": "bad"}
        weird_meta.write_text(json.dumps(weird_raw))

        listed = json.loads(self.cli("board", "list", "--all", "--json").stdout)
        self.assertEqual(listed.get("omitted"), 1)
        names = {row["name"] for row in listed["boards"]}
        self.assertEqual(names, {"cap-changes", "weird-level"})
        weird_pub = next(row for row in listed["boards"] if row["name"] == "weird-level")
        self.assertIsNone(weird_pub["executor"]["reasoning_level"])

        self.sequence(answer(call("board_read", {"all": True}, "r1")), answer(text="done"))
        self.cli("run", "--mode", "auto", "list boards")
        tool_page = json.loads(outputs(self.api.requests[-1][2])[0])
        self.assertEqual({row["name"] for row in tool_page["boards"]}, {"cap-changes", "weird-level"})
        self.assertEqual(tool_page.get("invalid_boards_omitted"), 1)

        win = self.window("obs-f64")
        win.send("/boards --all")
        win.expect("cap-changes")
        win.expect("obs-f64 ›")
        win.exit()
