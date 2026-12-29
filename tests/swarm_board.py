"""Commanderless swarm board lifecycle, exclusivity, safety harness, and CLI integration."""
import fcntl
import json
from pathlib import Path
import re
import signal
import subprocess
import threading
import time
import unittest

from support import BIN, CLI, KEY, answer, call, outputs, profiles


class SwarmBoard(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))

    def test_multi_repo_preopen_auto_and_explicit_naming_without_commander(self):
        repo_a = self.base / "repo-a"
        repo_b = self.base / "repo-b"
        repo_a.mkdir()
        repo_b.mkdir()

        opened = json.loads(
            self.cli(
                "board",
                "open",
                "--repo",
                str(repo_a),
                "--repo",
                str(repo_b),
                "--task",
                "Coordinate release across two repos",
                "--json",
            ).stdout
        )
        boards = opened["boards"]
        self.assertEqual(len(boards), 2)
        self.assertNotEqual(boards[0]["session_id"], boards[1]["session_id"])
        self.assertNotEqual(boards[0]["name"], boards[1]["name"])
        for b, expected_root in zip(boards, (repo_a.resolve(), repo_b.resolve())):
            self.assertEqual(b["state"], "open")
            self.assertEqual(b["status"], "open")
            self.assertTrue(b["active"])
            self.assertFalse(b["online"])
            self.assertEqual(b["permission_mode"], "full")
            self.assertEqual(Path(b["root"]).resolve(), expected_root)
            self.assertEqual(b["controller"], {"taken_over": False, "owner": "", "lease_active": False})
        # Pre-opening starts zero commander sessions and makes zero LLM calls.
        self.assertEqual(self.api.requests, [])
        self.assertEqual(self.rows("--all"), [])

        # Single --name is rejected when opening multiple repos at once.
        err = self.cli("board", "open", "--repo", str(repo_a), "--repo", str(repo_b),
                       "--name", "shared-name", code=1).stderr
        self.assertIn("--name", err)

        # Explicit naming works for a single repo and rejects duplicates.
        named = json.loads(
            self.cli("board", "open", "--repo", str(repo_a), "--name", "alpha-board", "--json").stdout
        )
        self.assertEqual(named["name"], "alpha-board")
        self.assertIn("already assigned",
                      self.cli("board", "open", "--repo", str(repo_b), "--name", "alpha-board", code=1).stderr)

        # Machine-wide public listing sees all 3 boards; local listing sees only repo_a (2 boards).
        all_boards = json.loads(self.cli("board", "list", "--all", "--json").stdout)["boards"]
        self.assertEqual(len(all_boards), 3)
        local_a = json.loads(self.cli("-C", str(repo_a), "board", "list", "--json").stdout)["boards"]
        self.assertEqual(len(local_a), 2)

        # Pre-opening also works without configured providers; dispatch requires configured executor.
        self.config({})
        blank = json.loads(self.cli("board", "open", "--name", "unconfigured-board", "--json").stdout)
        self.assertEqual(blank["state"], "open")
        self.assertIn("尚未配置提供商",
                      self.cli("board", "dispatch", blank["session_id"], "--controller", "claude",
                               "--unit", json.dumps({"task": "check"}), code=1).stderr)

    def test_single_wave_auto_stop_zero_history_and_executor_routing_lock(self):
        board = json.loads(
            self.cli("board", "open", "--name", "route-board",
                     "--executor", "pair", "--executor-effort", "max", "--json").stdout
        )
        sid = board["session_id"]

        def respond(body):
            self.assertEqual((body["model"], body["reasoning"]["effort"]), ("two", "xhigh"))
            names = {t["name"] for t in body["tools"]}
            # L2 workers have zero commander/delegation tools.
            self.assertTrue({"spawn_unit", "corps_send", "corps_list", "corps_inspect"}.isdisjoint(names))
            prompt = body["input"][0]["content"]
            out = outputs(body)
            if "worker-one" in prompt:
                self.assertNotIn("SECRET-CONTEXT-TWO", json.dumps(body))
                if not out:
                    return answer(call("edit_file", {"path": "one.txt", "new_str": "1\n"}))
                return answer(text="one finished cleanly")
            self.assertNotIn("SECRET-CONTEXT-ONE", json.dumps(body))
            if not out:
                return answer(call("edit_file", {"path": "two.txt", "new_str": "2\n"}))
            return answer(text="two finished cleanly")

        self.api.respond = respond
        units = [
            {"name": "w1", "task": "worker-one", "context": "SECRET-CONTEXT-ONE",
             "files": ["one.txt"], "profile": "missing", "reasoning_level": "wrong"},
            {"name": "w2", "task": "worker-two", "context": "SECRET-CONTEXT-TWO",
             "files": ["two.txt"], "profile": "fast", "reasoning_level": "low"},
        ]
        res = json.loads(
            self.cli("board", "dispatch", sid, "--controller", "claude-main",
                     "--units-json", json.dumps(units), "--json").stdout
        )
        # Task completion automatically stops the board with no resident process.
        self.assertEqual(res["state"], "stopped")
        self.assertEqual(res["status"], "stopped")
        self.assertFalse(res["active"])
        self.assertFalse(res["online"])
        self.assertEqual(res["last_controller"], "claude-main")
        self.assertEqual(res["controller"]["taken_over"], False)
        self.assertEqual(res["completed_workers"], 2)
        self.assertEqual(res["failed_workers"], 0)
        self.assertEqual(res["wave"], 1)
        self.assertEqual((self.root / "one.txt").read_text(), "1\n")
        self.assertEqual((self.root / "two.txt").read_text(), "2\n")
        self.assertNotIn("lease_token", res)

        # Cannot dispatch again on an auto-stopped board until explicitly resumed.
        err = self.cli("board", "dispatch", sid, "--controller", "claude-main",
                       "--unit", json.dumps({"task": "again"}), code=1).stderr
        self.assertIn("stopped", err)

        # Negative control: worker attempting forbidden grandchildren / cross-corps tools is denied.
        board2 = json.loads(self.cli("board", "open", "--json").stdout)
        self.sequence(
            answer(call("spawn_unit", {"task": "nested"}, "c1"),
                   call("corps_send", {"to": "other", "content": "hi"}, "c2")),
            answer(text="cannot delegate"),
        )
        res2 = json.loads(
            self.cli("board", "dispatch", board2["session_id"], "--controller", "claude-main",
                     "--unit", json.dumps({"name": "guard", "task": "try illegal"}), "--json", code=4).stdout
        )
        self.assertEqual(res2["state"], "stopped")
        tool_out = outputs(self.api.requests[-1][2])
        self.assertEqual(len(tool_out), 2)
        self.assertTrue(all("denied" in r for r in tool_out))
        self.assertFalse(list((self.home / "workspaces").rglob("*.wave-*")))

    def test_exclusive_takeover_rejects_competing_controller_while_public_read_works(self):
        # Part A: explicit takeover + multi-wave --keep-open + complete
        board = json.loads(self.cli("board", "open", "--name", "exclusive-a", "--json").stdout)
        sid = board["session_id"]
        taken = json.loads(
            self.cli("board", "takeover", sid, "--controller", "claude-a", "--json").stdout
        )
        token = taken["lease_token"]
        self.assertTrue(len(token) >= 32)
        self.assertEqual(taken["state"], "running")
        self.assertEqual(taken["status"], "claimed")
        self.assertEqual(taken["controller"],
                         {"taken_over": True, "owner": "claude-a", "lease_active": True})

        # Competing controllers and wrong/missing tokens are strictly rejected.
        for bad_args in (
            ["board", "takeover", sid, "--controller", "codex-b"],
            ["board", "dispatch", sid, "--controller", "codex-b", "--unit", json.dumps({"task": "hijack"})],
            ["board", "dispatch", sid, "--controller", "claude-a", "--token", "wrong", "--unit", json.dumps({"task": "bad-tok"})],
            ["board", "complete", sid, "--controller", "codex-b", "--token", token],
        ):
            self.assertIn("already taken over", self.cli(*bad_args, code=1).stderr)

        # Public read-only access succeeds for anyone and never leaks lease secrets.
        pub = json.loads(self.cli("board", "read", sid, "--json").stdout)
        self.assertEqual(pub["controller"]["owner"], "claude-a")
        self.assertNotIn(token, json.dumps(pub))
        self.assertNotIn("lease_token_hash", json.dumps(pub))

        # Owner dispatches wave 1 (--keep-open) and wave 2 (--keep-open), then completes.
        self.sequence(answer(text="wave 1 done"), answer(text="wave 2 done"))
        r1 = json.loads(
            self.cli("board", "dispatch", sid, "--controller", "claude-a", "--token", token,
                     "--keep-open", "--unit", json.dumps({"name": "w1", "task": "step 1"}), "--json").stdout
        )
        self.assertEqual((r1["state"], r1["status"], r1["wave"]), ("running", "claimed", 1))
        r2 = json.loads(
            self.cli("board", "dispatch", sid, "--controller", "claude-a", "--token", token,
                     "--keep-open", "--unit", json.dumps({"name": "w2", "task": "step 2"}), "--json").stdout
        )
        self.assertEqual((r2["state"], r2["status"], r2["wave"]), ("running", "claimed", 2))
        done = json.loads(
            self.cli("board", "complete", sid, "--controller", "claude-a", "--token", token, "--json").stdout
        )
        self.assertEqual((done["state"], done["completed_workers"]), ("stopped", 2))

        # Part B: live running dispatch rejects concurrent takeover/dispatch while public read succeeds.
        live_board = json.loads(self.cli("board", "open", "--name", "exclusive-live", "--json").stdout)
        lsid = live_board["session_id"]
        entered = threading.Event()
        release = threading.Event()
        self.addCleanup(release.set)

        def slow_respond(_):
            entered.set()
            release.wait(10)
            return answer(text="slow worker finished")

        self.api.respond = slow_respond
        with subprocess.Popen(
            [BIN, "board", "dispatch", lsid, "--controller", "claude-a",
             "--unit", json.dumps({"name": "slow", "task": "wait"}), "--json"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as proc:
            try:
                self.assertTrue(entered.wait(8))
                self.wait(lambda: json.loads(self.cli("board", "read", lsid, "--json").stdout)["online"])
                self.assertIn("already taken over",
                              self.cli("board", "takeover", lsid, "--controller", "codex-b", code=1).stderr)
                self.assertIn("already taken over",
                              self.cli("board", "dispatch", lsid, "--controller", "codex-b",
                                       "--unit", json.dumps({"task": "race"}), code=1).stderr)
                # Public read succeeds concurrently and shows live running state.
                live_view = json.loads(self.cli("board", "read", lsid, "--json").stdout)
                self.assertTrue(live_view["online"])
                self.assertEqual(live_view["active_workers"], 1)
                self.assertEqual(live_view["controller"]["owner"], "claude-a")
            finally:
                release.set()
                out, err = proc.communicate(timeout=10)
        self.assertEqual(proc.returncode, 0, err)
        final = json.loads(out)
        self.assertEqual(final["state"], "stopped")
        self.assertEqual(final["completed_workers"], 1)

    def test_worker_failure_preserves_files_and_reports_reason(self):
        board = json.loads(self.cli("board", "open", "--json").stdout)
        sid = board["session_id"]
        self.sequence(
            answer(call("edit_file", {"path": "partial.txt", "new_str": "kept\n"})),
            *[(503, {"error": "upstream down"})] * 5,
        )
        res = json.loads(
            self.cli("board", "dispatch", sid, "--controller", "claude",
                     "--unit", json.dumps({"name": "flaky", "task": "edit then fail"}), "--json", code=4).stdout
        )
        self.assertEqual(res["state"], "stopped")
        self.assertEqual(res["failed_workers"], 1)
        self.assertEqual(res["completed_workers"], 0)
        self.assertFalse(res["reports"][0]["ok"])
        self.assertTrue(res["reports"][0]["risks"])
        # Modified file stays on disk (no silent rollback).
        self.assertEqual((self.root / "partial.txt").read_text(), "kept\n")

    def test_one_command_stop_all_aborts_active_swarms_without_touching_corps(self):
        ordinary = self.window("ordinary")
        repo_b = self.base / "repo-stop-b"
        repo_b.mkdir()
        b_run = json.loads(self.cli("board", "open", "--name", "run-a", "--json").stdout)
        b_open = json.loads(self.cli("board", "open", "--repo", str(repo_b), "--name", "open-b", "--json").stdout)
        b_done = json.loads(self.cli("board", "open", "--repo", str(repo_b), "--name", "done-b", "--json").stdout)

        # Finish b_done so it is already in "stopped" state.
        self.sequence(answer(text="done already"))
        self.cli("board", "dispatch", b_done["session_id"], "--controller", "c1",
                 "--unit", json.dumps({"task": "finish fast"}), "--json")
        self.assertEqual(
            json.loads(self.cli("board", "read", b_done["session_id"], "--json").stdout)["state"],
            "stopped",
        )

        # Launch a long-running shell worker on b_run.
        self.sequence(
            answer(call("shell", {"command": "touch swarm-running; sleep 10; touch swarm-leaked"})),
            answer(text="should not finish"),
        )
        with subprocess.Popen(
            [BIN, "board", "dispatch", b_run["session_id"], "--controller", "c1",
             "--unit", json.dumps({"name": "long", "task": "sleep"}), "--json"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as proc:
            try:
                self.wait(lambda: (self.root / "swarm-running").exists())
                stopped = json.loads(self.cli("board", "stop", "--all", "--json").stdout)
                self.assertEqual(stopped["count"], 2)
                stopped_ids = {b["session_id"] for b in stopped["stopped"]}
                self.assertEqual(stopped_ids, {b_run["session_id"], b_open["session_id"]})
                proc.communicate(timeout=10)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate()

        self.assertEqual(
            json.loads(self.cli("board", "read", b_run["session_id"], "--json").stdout)["state"],
            "closed",
        )
        self.assertEqual(
            json.loads(self.cli("board", "read", b_open["session_id"], "--json").stdout)["state"],
            "closed",
        )
        self.assertEqual(
            json.loads(self.cli("board", "read", b_done["session_id"], "--json").stdout)["state"],
            "stopped",
        )
        time.sleep(0.3)
        self.assertFalse((self.root / "swarm-leaked").exists())
        # Ordinary corps must remain online and completely unaffected.
        self.assertTrue(self.rpc("ordinary")["online"])
        ordinary.exit()

    def test_resume_by_session_id_single_and_batch_validates_route_without_rerunning(self):
        repo_b = self.base / "repo-res-b"
        repo_b.mkdir()
        opened = json.loads(
            self.cli("board", "open", "--repo", str(self.root), "--repo", str(repo_b), "--json").stdout
        )["boards"]
        sid_a, sid_b = opened[0]["session_id"], opened[1]["session_id"]

        self.sequence(answer(text="wave 1 a"), answer(text="wave 1 b"))
        self.cli("board", "dispatch", sid_a, "--controller", "c1",
                 "--unit", json.dumps({"name": "a1", "task": "first a"}), "--json")
        self.cli("board", "dispatch", sid_b, "--controller", "c1",
                 "--unit", json.dumps({"name": "b1", "task": "first b"}), "--json")
        self.cli("board", "close", sid_a, "--json")
        self.cli("board", "close", sid_b, "--json")

        # Changing the executor model requires explicit --executor confirmation on resume.
        changed = profiles(self.env["KILNCODE_BASE_URL"])
        changed["profiles"]["fast"]["model"] = "replaced-model"
        self.config(changed)
        self.assertIn("--executor", self.cli("resume", sid_a, code=1).stderr)
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))

        # Resume sid_a via unified `kilncode resume <session_id>` (zero LLM calls, preserves wave 1).
        before_reqs = len(self.api.requests)
        res_a = json.loads(self.cli("resume", sid_a, "--json").stdout)
        self.assertEqual(len(self.api.requests), before_reqs)
        self.assertEqual((res_a["session_id"], res_a["state"], res_a["wave"]), (sid_a, "open", 1))
        self.assertEqual(len(res_a["reports"]), 1)

        # Cannot resume an already open board.
        self.assertIn("already active", self.cli("resume", sid_a, code=1).stderr)

        # Batch resume sid_b via `kilncode board resume` with new task.
        res_b = json.loads(
            self.cli("board", "resume", sid_b, "--task", "phase two", "--json").stdout
        )
        self.assertEqual((res_b["state"], res_b["goal"], res_b["wave"]), ("open", "phase two", 1))

        # Dispatch wave 2 on resumed board A; wave counter increments and history stays intact.
        self.sequence(answer(text="wave 2 a"))
        after = json.loads(
            self.cli("board", "dispatch", sid_a, "--controller", "c2",
                     "--unit", json.dumps({"name": "a2", "task": "second a"}), "--json").stdout
        )
        self.assertEqual((after["state"], after["wave"], len(after["reports"])), ("stopped", 2, 2))

    def test_same_repo_cas_conflict_rollback_and_clean_preservation(self):
        shared = self.root / "shared.txt"
        shared.write_text("original\n")
        board = json.loads(self.cli("board", "open", "--name", "coexist-board", "--json").stdout)
        sid = board["session_id"]

        barrier = threading.Barrier(2, timeout=10)
        edit_outputs = {}

        def respond(body):
            prompt = body["input"][0]["content"]
            out = outputs(body)
            who = "corps" if "corps-edit" in prompt else "swarm"
            if not out:
                return answer(call("read_file", {"path": "shared.txt"}))
            if len(out) == 1:
                barrier.wait()
                return answer(call("edit_file", {
                    "path": "shared.txt", "old_str": "original", "new_str": who
                }, "edit"))
            edit_outputs[who] = out[-1]
            return answer(text=who + " done")

        self.api.respond = respond
        with subprocess.Popen(
            [BIN, "run", "--name", "coexist-corps", "corps-edit"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as corp_proc, subprocess.Popen(
            [BIN, "board", "dispatch", sid, "--controller", "claude",
             "--unit", json.dumps({"name": "sw", "task": "swarm-edit", "files": ["shared.txt"]}),
             "--json"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as board_proc:
            c_out, c_err = corp_proc.communicate(timeout=15)
            b_out, b_err = board_proc.communicate(timeout=15)
        self.assertIn(corp_proc.returncode, (0, 1), c_err)
        expected = 4 if "CAS conflict" in edit_outputs["swarm"] else 0
        self.assertEqual(board_proc.returncode, expected, b_err)
        self.assertEqual(json.loads(b_out)["wave_result"]["ok"], expected == 0)

        # Exactly one succeeded and one hit CAS conflict with last_actor + diff (zero silent overwrite).
        conflicts = [w for w, msg in edit_outputs.items() if "CAS conflict" in msg]
        updated = [w for w, msg in edit_outputs.items() if "Updated shared.txt" in msg]
        self.assertEqual(len(conflicts), 1, edit_outputs)
        self.assertEqual(len(updated), 1, edit_outputs)
        self.assertIn("last_actor=", edit_outputs[conflicts[0]])
        self.assertIn(shared.read_text(), ("corps\n", "swarm\n"))

        # Two concurrent unrestricted workers in the same swarm board (full mode) also enforce CAS.
        peer_file = self.root / "peer_race.txt"
        peer_file.write_text("v0\n")
        self.cli("board", "resume", sid, "--json")
        peer_barrier = threading.Barrier(2, timeout=10)
        peer_outputs = {}

        def peer_respond(body):
            prompt = body["input"][0]["content"]
            out = outputs(body)
            who = "alpha" if "peer-alpha" in prompt else "beta"
            if not out:
                return answer(call("read_file", {"path": "peer_race.txt"}))
            if len(out) == 1:
                peer_barrier.wait()
                return answer(call("edit_file", {
                    "path": "peer_race.txt", "old_str": "v0", "new_str": who
                }, "edit"))
            peer_outputs[who] = out[-1]
            return answer(text=who + " finished")

        self.api.respond = peer_respond
        race_res = json.loads(
            self.cli("board", "dispatch", sid, "--controller", "claude",
                     "--unit", json.dumps({"name": "alpha", "task": "peer-alpha"}),
                     "--unit", json.dumps({"name": "beta", "task": "peer-beta"}),
                     "--json", code=4).stdout
        )
        self.assertEqual(race_res["state"], "stopped")
        self.assertEqual(sum("CAS conflict" in v for v in peer_outputs.values()), 1, peer_outputs)
        self.assertEqual(sum("Updated peer_race.txt" in v for v in peer_outputs.values()), 1, peer_outputs)

        # Now make a clean swarm-owned edit to test per-worker rollback + `kilncode clean --all` preservation.
        self.cli("board", "resume", sid, "--json")
        self.sequence(
            answer(call("edit_file", {"path": "owned.txt", "new_str": "by-swarm\n"})),
            answer(text="created owned.txt"),
        )
        wave3 = json.loads(
            self.cli("board", "dispatch", sid, "--controller", "claude",
                     "--unit", json.dumps({"name": "creator", "task": "create owned.txt"}),
                     "--json").stdout
        )
        worker_actor = wave3["reports"][-1]["unit_id"]
        self.assertEqual((self.root / "owned.txt").read_text(), "by-swarm\n")
        jrows = json.loads(self.cli("journal", worker_actor, "--json").stdout)
        self.assertEqual([r["path"] for r in jrows], ["owned.txt"])

        # Cleaning offline ordinary corps MUST NOT delete swarm logs, metadata, or rollback objects.
        cleaned = json.loads(self.cli("clean", "--all", "--json").stdout)["cleaned"]
        self.assertIn("coexist-corps", cleaned)
        self.assertNotIn(sid, cleaned)
        self.assertTrue(json.loads(self.cli("board", "read", sid, "--json").stdout)["session_id"] == sid)

        # Per-worker rollback still succeeds after `kilncode clean --all`.
        rb = self.cli("rollback", worker_actor).stdout
        self.assertIn("rolled back 1 files", rb)
        self.assertFalse((self.root / "owned.txt").exists())

    def test_auto_mode_cli_approval_and_unanswered_approval_timeout(self):
        # Part A: CLI `board approve` resolves pending approval cleanly and holds NO heavy lease while waiting.
        b_ok = json.loads(
            self.cli("board", "open", "--mode", "auto", "--approval-timeout", "15", "--json").stdout
        )
        sid_ok = b_ok["session_id"]
        reject_audit = answer(text='{"decision":"reject","reason":"requires human approval"}')
        self.sequence(
            answer(call("shell", {"command": "printf approved > guarded.txt", "lease": "build-test"})),
            reject_audit,
            answer(text="wrote guarded file"),
        )
        with subprocess.Popen(
            [BIN, "board", "dispatch", sid_ok, "--controller", "claude",
             "--unit", json.dumps({"name": "editor", "task": "write guarded.txt"}), "--json"],
            cwd=self.root, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as proc:
            try:
                def pending_id():
                    row = json.loads(self.cli("board", "read", sid_ok, "--json").stdout)
                    return row["pending_approvals"][0]["approval_id"] if row.get("pending_approvals") else None

                aid = self.wait(pending_id, timeout=8)
                snap = json.loads(self.cli("board", "read", sid_ok, "--json").stdout)
                self.assertEqual(snap["status"], "awaiting_approval")
                self.assertFalse((self.root / "guarded.txt").exists())
                # Approval MUST occur before acquiring any heavy resource lease (build-test.lock is free).
                lease_path = next((self.home / "workspaces").rglob("run/leases")) / "build-test.lock"
                with lease_path.open("a+") as lf:
                    fcntl.flock(lf.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                    fcntl.flock(lf.fileno(), fcntl.LOCK_UN)
                self.cli("board", "approve", sid_ok, aid, "allow_once", "--json")
                out, err = proc.communicate(timeout=10)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate()
        self.assertEqual(proc.returncode, 0, err)
        res_ok = json.loads(out)
        self.assertEqual((res_ok["state"], res_ok["completed_workers"]), ("stopped", 1))
        self.assertEqual((self.root / "guarded.txt").read_text(), "approved")

        # Part B (Negative control): unanswered approval auto-rejects cleanly on timeout (never hangs).
        b_to = json.loads(
            self.cli("board", "open", "--mode", "auto", "--approval-timeout", "1", "--json").stdout
        )
        sid_to = b_to["session_id"]
        self.sequence(
            answer(call("edit_file", {"path": "blocked.txt", "new_str": "should-not-exist\n"})),
            reject_audit,
            answer(text="denied by approval timeout"),
        )
        t0 = time.monotonic()
        res_to = json.loads(
            self.cli("board", "dispatch", sid_to, "--controller", "claude",
                     "--unit", json.dumps({"name": "timed", "task": "write blocked.txt"}), "--json", code=4).stdout
        )
        elapsed = time.monotonic() - t0
        self.assertLess(elapsed, 8.0)
        self.assertEqual(res_to["state"], "stopped")
        self.assertFalse((self.root / "blocked.txt").exists())
        self.assertEqual(res_to["failed_workers"], 1)
        self.assertIn("approval timed out", outputs(self.api.requests[-1][2])[0])

    def test_public_board_redacts_secrets_and_hides_private_fields(self):
        board = json.loads(
            self.cli("board", "open", "--task", f"rotate {KEY}", "--json").stdout
        )
        sid = board["session_id"]
        self.sequence(answer(text=f"leaked token {KEY}"))
        self.cli("board", "dispatch", sid, "--controller", "claude",
                 "--unit", json.dumps({"name": "sec", "task": f"check {KEY}"}), "--json")
        meta = next((self.home / "workspaces").rglob(f"swarms/{sid}.meta.json"))
        before_mtime = meta.stat().st_mtime_ns
        pub = json.loads(self.cli("board", "read", sid, "--json").stdout)
        listed = json.loads(self.cli("board", "list", "--all", "--json").stdout)
        # Public read performs zero disk writes.
        self.assertEqual(meta.stat().st_mtime_ns, before_mtime)
        for payload in (pub, listed):
            raw = json.dumps(payload)
            self.assertNotIn(KEY, raw)
            self.assertIn("[REDACTED]", raw)
            self.assertNotIn("lease_token_hash", raw)
            self.assertNotIn("provider_opaque", raw)
            self.assertNotIn('"socket"', raw)
            self.assertNotIn('"pid"', raw)

    def test_cli_validation_and_units_file_input(self):
        self.assertIn("permission mode must be full or auto",
                      self.cli("board", "open", "--mode", "invalid", code=1).stderr)
        self.assertIn("expected integer 1..32",
                      self.cli("board", "open", "--max-concurrent-units", "0", code=1).stderr)
        self.assertIn("unknown swarm board",
                      self.cli("board", "read", "nonexistent-board", code=1).stderr)
        self.assertIn("decision must be",
                      self.cli("board", "approve", "b1", "apr_1", "bad", code=1).stderr)

        board = json.loads(self.cli("board", "open", "--name", "file-units", "--json").stdout)
        sid = board["session_id"]
        # Validation errors leave board state intact ("open") without leaking a stuck lock.
        self.assertIn("unknown argument",
                      self.cli("board", "dispatch", sid, "--controller", "c1",
                               "--unit", json.dumps({"task": "ok", "bogus": 1}), code=1).stderr)
        self.assertEqual(json.loads(self.cli("board", "read", sid, "--json").stdout)["state"], "open")

        units_file = self.base / "units.json"
        units_file.write_text(json.dumps({"units": [{"name": "from-file", "task": "hello"}]}))
        self.sequence(answer(text="ran from file"))
        res = json.loads(
            self.cli("board", "dispatch", sid, "--controller", "c1",
                     "--units-file", str(units_file), "--json").stdout
        )
        self.assertEqual((res["state"], res["completed_workers"]), ("stopped", 1))
        self.assertEqual(res["reports"][0]["name"], "from-file")

    def test_cross_namespace_name_collision_and_resume_priority(self):
        board = json.loads(self.cli("board", "open", "--name", "shared-id", "--json").stdout)
        sid = board["session_id"]
        # Ordinary corps cannot collide with a swarm board's display name or session_id.
        self.assertIn("already assigned to a swarm board",
                      self.cli("run", "--name", "shared-id", "say hi", code=1).stderr)
        self.assertIn("already assigned to a swarm board",
                      self.cli("run", "--name", sid, "say hi", code=1).stderr)
        # Another swarm board cannot claim an existing board's session_id as its --name.
        self.assertIn("already assigned to a swarm board",
                      self.cli("board", "open", "--name", sid, code=1).stderr)
        # Conversely, a swarm board cannot claim an ordinary corps's ID.
        self.sequence(answer(text="corps hi"), answer(text="corps resumed"))
        self.cli("run", "--name", "corp-only", "init")
        self.assertIn("already assigned to a corps",
                      self.cli("board", "open", "--name", "corp-only", code=1).stderr)
        # Resuming the ordinary corps works normally and is never hijacked by swarm board lookup.
        self.assertIn("corps resumed", self.cli("resume", "corp-only", "continue").stdout)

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


if __name__ == "__main__":
    unittest.main()
