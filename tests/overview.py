"""Verify the embedded global read-only overview server, strict 405 isolation, SSE, and zero disk writes."""
import hashlib
import http.client
import json
from pathlib import Path
import subprocess
import threading
import time
import unittest
import urllib.parse

from support import BIN, CLI, KEY, answer, call, outputs, profiles, wire_user_prompts


def tree_fingerprint(root: Path):
    snap = {}
    if not root.exists():
        return snap
    for p in sorted(root.rglob("*")):
        rel = str(p.relative_to(root))
        st = p.lstat()
        if p.is_file() and not p.is_symlink():
            digest = hashlib.sha256(p.read_bytes()).hexdigest()
            snap[rel] = ("file", st.st_size, st.st_mtime_ns, digest)
        elif p.is_dir():
            snap[rel] = ("dir",)
        else:
            snap[rel] = ("other", st.st_mode)
    return snap


def has_forbidden_key(obj, forbidden):
    if isinstance(obj, dict):
        for k, v in obj.items():
            if k in forbidden:
                return k
            found = has_forbidden_key(v, forbidden)
            if found:
                return found
    elif isinstance(obj, list):
        for item in obj:
            found = has_forbidden_key(item, forbidden)
            if found:
                return found
    return None


class Overview(CLI):
    def start_overview(self, cwd=None, home=None, extra_env=None):
        run_cwd = cwd or self.root
        run_home = home or self.home
        env = {**self.env, "KILNCODE_HOME": str(run_home)}
        if extra_env:
            env.update(extra_env)
        proc = subprocess.Popen(
            [BIN, "overview"],
            cwd=run_cwd,
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.addCleanup(self.stop_overview, proc)
        banner = proc.stdout.readline().strip()
        url_line = proc.stdout.readline().strip()
        self.assertIn("只读", banner)
        parsed = urllib.parse.urlsplit(url_line)
        self.assertEqual(parsed.hostname, "127.0.0.1", url_line)
        self.assertGreaterEqual(len(parsed.fragment), 32)
        return proc, parsed.netloc, parsed.fragment

    def stop_overview(self, proc):
        if proc.poll() is None:
            proc.terminate()
        proc.communicate(timeout=6)

    def req(self, address, token, method, path, body=None, status=200, headers=None, stream=False):
        conn = http.client.HTTPConnection(address, timeout=8)
        self.addCleanup(conn.close)
        h = {"X-Kiln-Token": token}
        if body is not None:
            h["Content-Type"] = "application/json"
        if headers:
            h.update(headers)
        payload = json.dumps(body) if isinstance(body, (dict, list)) else body
        conn.request(method, path, payload, h)
        resp = conn.getresponse()
        self.assertEqual(resp.status, status, f"{method} {path} -> {resp.status}")
        self.assertEqual(resp.getheader("Cache-Control"), "no-store")
        self.assertEqual(resp.getheader("X-Content-Type-Options"), "nosniff")
        self.assertEqual(resp.getheader("Referrer-Policy"), "no-referrer")
        csp = resp.getheader("Content-Security-Policy") or ""
        self.assertIn("frame-ancestors 'none'", csp)
        self.assertIn("default-src 'self'", csp)
        if stream:
            self.addCleanup(resp.close)
            return resp
        raw = resp.read().decode("utf-8", errors="replace")
        if token:
            self.assertNotIn(token, raw)
        if method == "HEAD":
            return resp, raw
        if path.startswith("/api/") or status in (403, 405, 429):
            return resp, json.loads(raw) if raw else {}
        return resp, raw

    def test_unconfigured_launch_embedded_assets_and_cli_negative_controls(self):
        self.config({})
        bad_port = self.cli("overview", "--port", "99999", code=1)
        self.assertIn("expected integer 0..65535", bad_port.stderr)
        bad_json = self.cli("overview", "--json", code=1)
        self.assertIn("--json is not supported with overview", bad_json.stderr)
        bad_arg = self.cli("overview", "unexpected", code=1)
        self.assertIn("no positional arguments", bad_arg.stderr)

        _, addr, tok = self.start_overview()
        _, html = self.req(addr, tok, "GET", "/")
        _, css = self.req(addr, tok, "GET", "/overview.css")
        _, js = self.req(addr, tok, "GET", "/overview.js")
        self.assertIn("全局只读态势总览", html)
        self.assertIn("只读视图 · 无写控制", html)
        self.assertNotIn("<form", html.lower())
        self.assertNotIn("<textarea", html.lower())
        self.assertNotIn("<select", html.lower())
        self.assertIn(".kpi-card", css)
        self.assertIn("kiln-overview-token", js)
        self.assertIn("kiln-overview-events:", js)
        self.assertNotIn("innerHTML", js)

        self.req(addr, tok, "HEAD", "/", status=200)
        self.req(addr, tok, "HEAD", "/api/overview", status=200)
        _, data = self.req(addr, tok, "GET", "/api/overview")
        self.assertEqual(data["summary"]["active_corps"], 0)
        self.assertEqual(data["summary"]["active_swarms"], 0)
        self.assertEqual(data["summary"]["modes"], {
            "corps_active": False,
            "multi_corps_active": False,
            "commanderless_swarm_active": False,
        })
        self.assertEqual(data["corps"], [])
        self.assertEqual(data["swarms"], [])

    def test_auth_origin_and_capability_level_405_read_only_isolation(self):
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.window("iron-fox")
        opened = json.loads(self.cli("board", "open", "--name", "guard-board", "--json").stdout)
        sid = opened["session_id"]

        _, addr, tok = self.start_overview()

        # Auth / origin / fetch-site negative controls -> 403.
        self.req(addr, "", "GET", "/api/overview", status=403)
        self.req(addr, "wrong-token", "GET", "/api/overview", status=403)
        self.req(addr, tok, "GET", "/api/overview", status=403, headers={"Host": "untrusted.invalid"})
        self.req(addr, tok, "GET", "/api/overview", status=403, headers={"Origin": "https://untrusted.invalid"})
        self.req(addr, tok, "GET", "/api/overview", status=403, headers={"Sec-Fetch-Site": "cross-site"})
        self.req(addr, "wrong-token", "POST", "/api/corps/iron-fox",
                 body={"op": "control", "action": "pause"}, status=403)

        # Valid same-origin / none Sec-Fetch-Site works.
        self.req(addr, tok, "GET", "/api/overview", status=200, headers={"Sec-Fetch-Site": "same-origin"})
        self.req(addr, tok, "GET", "/api/overview", status=200, headers={"Sec-Fetch-Site": "none"})

        # Interactive dashboard routes are NOT mounted on overview server.
        self.req(addr, tok, "GET", "/api/corps", status=404)
        self.req(addr, tok, "GET", "/app.js", status=404)

        # Capability-level read-only isolation: even WITH valid token, every mutating method returns 405.
        before_corps = self.rpc("iron-fox")
        before_board = json.loads(self.cli("board", "read", sid, "--json").stdout)
        before_disk = tree_fingerprint(self.home)

        for method, path, body in (
            ("POST", "/api/overview", {}),
            ("PUT", "/api/overview", {}),
            ("PATCH", "/api/overview", {}),
            ("DELETE", "/api/overview", None),
            ("OPTIONS", "/api/overview", None),
            ("POST", "/api/corps/iron-fox", {"op": "control", "action": "pause"}),
            ("POST", "/api/corps/iron-fox", {"op": "send_msg", "content": "should fail"}),
            ("POST", "/api/corps/iron-fox", {"op": "resume"}),
            ("POST", "/", {}),
        ):
            with self.subTest(method=method, path=path):
                resp, err = self.req(addr, tok, method, path, body=body, status=405)
                self.assertIn("GET", resp.getheader("Allow") or "")
                self.assertIn("read-only", err.get("error", ""))

        after_corps = self.rpc("iron-fox")
        after_board = json.loads(self.cli("board", "read", sid, "--json").stdout)
        self.assertEqual(before_corps["status"], after_corps["status"])
        self.assertEqual(before_corps["revision"], after_corps["revision"])
        self.assertEqual(before_corps["seq"], after_corps["seq"])
        self.assertEqual(before_board["revision"], after_board["revision"])
        self.assertEqual(self.api.requests, [])
        self.assertEqual(before_disk, tree_fingerprint(self.home))

    def test_aggregates_multi_repo_modes_coexistence_and_redaction(self):
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        repo_coexist = self.base / "coexist-repo"
        repo_delivery = self.base / "delivery-repo"
        repo_swarms = self.base / "swarms-repo"
        for d in (repo_coexist, repo_delivery, repo_swarms):
            d.mkdir()

        # Historical offline corps in repo_delivery.
        self.sequence(answer(text="archive check complete"))
        self.cli("run", "-C", str(repo_delivery), "--name", "hist-owl", "historical check")

        # Two online corps (multi-corps mode): iron-fox in coexist-repo, review in delivery-repo (--mode auto).
        self.window("iron-fox", root=repo_coexist)
        w_review = self.window("review", "--mode", "auto", root=repo_delivery)

        # Trigger a real pending approval on review (read-only count only in overview, no approval_id).
        self.sequence(
            answer(call("edit_file", {"path": "gate.txt", "new_str": "pending"})),
            answer(text='{"decision":"reject","reason":"requires human confirmation"}'),
            answer(text="done"),
        )
        w_review.send("update deployment gate with secret " + KEY)
        w_review.expect("裁决 [1/2/3]")

        # Active running swarm in repo_coexist (same-repo coexistence with iron-fox!).
        coexist_board = json.loads(
            self.cli("board", "open", "--repo", str(repo_coexist), "--name", "amber-kite",
                     "--task", "coexist work " + KEY, "--json").stdout
        )
        taken = json.loads(
            self.cli("board", "takeover", coexist_board["session_id"],
                     "--controller", "claude-main", "--json").stdout
        )
        self.assertIn("lease_token", taken)

        # Open (waiting for takeover) swarm in repo_swarms.
        open_board = json.loads(
            self.cli("board", "open", "--repo", str(repo_swarms), "--name", "open-board",
                     "--mode", "auto", "--task", "awaiting controller", "--json").stdout
        )

        # Stopped swarm with 1 ok worker + 1 failed worker preserving failure risks & redacting KEY.
        stopped_board = json.loads(
            self.cli("board", "open", "--repo", str(repo_swarms), "--name", "stopped-board",
                     "--task", "report check", "--json").stdout
        )

        def swarm_respond(body):
            prompt = wire_user_prompts(body)[0]
            out = outputs(body)
            if "failing shell" in prompt:
                if not out:
                    return answer(call("shell", {"command": "echo 'boom " + KEY + "' >&2; exit 2"}))
                return answer(text="failed with secret " + KEY)
            if not out:
                return answer(call("edit_file", {"path": "ok.txt", "new_str": "ok\n"}))
            return answer(text="finished cleanly with " + KEY)

        self.api.respond = swarm_respond
        self.cli(
            "board", "dispatch", stopped_board["session_id"], "--controller", "codex-op",
            "--units-json", json.dumps([
                {"name": "ok-unit", "task": "write ok file", "files": ["ok.txt"]},
                {"name": "fail-unit", "task": "run failing shell check"},
            ]),
            "--json", code=4,
        )

        # Closed swarm in repo_swarms.
        closed_board = json.loads(
            self.cli("board", "open", "--repo", str(repo_swarms), "--name", "closed-board", "--json").stdout
        )
        self.cli("board", "close", closed_board["session_id"], "--json")

        _, addr, tok = self.start_overview()
        _, data = self.req(addr, tok, "GET", "/api/overview")
        raw_text = json.dumps(data, ensure_ascii=False)

        # Secret redaction & forbidden-key omission check.
        self.assertNotIn(KEY, raw_text)
        self.assertNotIn(taken["lease_token"], raw_text)
        forbidden = {"socket", "pid", "lease_token_hash", "provider_opaque", "auth_source", "approval_id"}
        self.assertIsNone(has_forbidden_key(data, forbidden))

        # Summary & mode flags.
        s = data["summary"]
        self.assertEqual(s["active_corps"], 2)
        self.assertEqual(s["total_corps"], 3)
        self.assertEqual(s["running_swarms"], 1)
        self.assertEqual(s["open_swarms"], 1)
        self.assertEqual(s["active_swarms"], 2)
        self.assertEqual(s["stopped_swarms"], 1)
        self.assertEqual(s["closed_swarms"], 1)
        self.assertEqual(s["total_swarms"], 4)
        self.assertEqual(s["coexisting_projects"], 1)
        self.assertEqual(s["active_projects"], 3)
        self.assertEqual(s["modes"], {
            "corps_active": True,
            "multi_corps_active": True,
            "commanderless_swarm_active": True,
        })

        corps_by_id = {c["corps_id"]: c for c in data["corps"]}
        self.assertTrue(corps_by_id["iron-fox"]["multi_corps"])
        self.assertTrue(corps_by_id["iron-fox"]["coexisting"])
        self.assertTrue(corps_by_id["review"]["multi_corps"])
        self.assertFalse(corps_by_id["review"]["coexisting"])
        self.assertEqual(corps_by_id["review"]["pending_approvals_count"], 1)
        self.assertNotIn("pending_approvals", corps_by_id["review"])
        self.assertFalse(corps_by_id["hist-owl"]["online"])
        self.assertFalse(corps_by_id["hist-owl"]["multi_corps"])

        swarms_by_sid = {b["session_id"]: b for b in data["swarms"]}
        kite = swarms_by_sid[coexist_board["session_id"]]
        self.assertEqual(kite["state"], "running")
        self.assertTrue(kite["coexisting"])
        self.assertEqual(kite["controller"], {"taken_over": True, "owner": "claude-main", "lease_active": True})
        self.assertEqual(swarms_by_sid[open_board["session_id"]]["state"], "open")
        self.assertFalse(swarms_by_sid[open_board["session_id"]]["coexisting"])
        stopped_view = swarms_by_sid[stopped_board["session_id"]]
        self.assertEqual(stopped_view["state"], "stopped")
        self.assertEqual(stopped_view["completed_workers"], 1)
        self.assertEqual(stopped_view["failed_workers"], 1)
        self.assertEqual(len(stopped_view["reports"]), 2)
        failed_rep = next(r for r in stopped_view["reports"] if not r["ok"])
        self.assertTrue(failed_rep["risks"], "failed worker must preserve failure risks")
        self.assertEqual(swarms_by_sid[closed_board["session_id"]]["state"], "closed")

        # Clean up pending approval so review exits cleanly during teardown.
        pending = self.rpc("review")["pending_approvals"]
        if pending:
            self.rpc("review", "resolve_approval",
                     approval_id=pending[0]["approval_id"], decision="reject")

    def test_live_sse_updates_and_16_stream_429_cap(self):
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.window("watch-corps")
        _, addr, tok = self.start_overview()

        stream = self.req(addr, tok, "GET", "/api/overview/events", stream=True)
        self.assertEqual(stream.readline(), b": connected\n")

        def wait_sse_update():
            for _ in range(120):
                line = stream.readline()
                if line.startswith(b"data: "):
                    ev = json.loads(line[6:].decode("utf-8"))
                    if ev.get("type") == "overview_update":
                        self.assertNotIn("approval_id", ev)
                        self.assertNotIn("socket", ev)
                        self.assertNotIn("pid", ev)
                        return ev
            self.fail("did not receive overview_update over SSE")

        # Trigger swarm board discovery change -> SSE overview_update.
        self.cli("board", "open", "--name", "sse-live-board", "--json")
        ev1 = wait_sse_update()
        self.assertGreaterEqual(ev1["revision"], 2)

        # Trigger corps UDS state change -> SSE overview_update.
        self.rpc("watch-corps", "control", action="pause")
        ev2 = wait_sse_update()
        self.assertGreater(ev2["revision"], ev1["revision"])

        # 16 concurrent SSE streams cap (1 already open + 15 more -> 17th returns 429).
        streams = [stream] + [self.req(addr, tok, "GET", "/api/overview/events", stream=True)
                              for _ in range(15)]
        for s in streams[1:]:
            self.assertEqual(s.readline(), b": connected\n")
        _, err = self.req(addr, tok, "GET", "/api/overview/events", status=429)
        self.assertIn("too many", err.get("error", ""))

        # Control/read plane remains responsive with all 16 SSE streams occupied.
        _, data = self.req(addr, tok, "GET", "/api/overview", status=200)
        self.assertEqual(data["summary"]["active_corps"], 1)
        self.assertEqual(data["summary"]["active_swarms"], 1)

    def test_zero_disk_writes_on_stale_crashed_corps_and_swarms(self):
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.sequence(answer(text="done"))
        self.cli("run", "--name", "crashed-corps", "seed")
        opened = json.loads(self.cli("board", "open", "--name", "crashed-swarm", "--json").stdout)
        sid = opened["session_id"]

        # Simulate stale crashed metadata on disk (dead PID 999999, no lock held).
        corps_meta_path = next(self.home.rglob("crashed-corps.meta.json"))
        corps_meta = json.loads(corps_meta_path.read_text())
        corps_meta.update({"online": True, "pid": 999999, "status": "thinking"})
        corps_meta_path.write_text(json.dumps(corps_meta))

        swarm_meta_path = next(self.home.rglob(f"{sid}.meta.json"))
        swarm_meta = json.loads(swarm_meta_path.read_text())
        swarm_meta.update({
            "online": True,
            "pid": 999999,
            "board_state": "running",
            "status": "closing",
            "controller": "ghost-controller",
            "lease_token_hash": "deadbeef" * 8,
        })
        swarm_meta_path.write_text(json.dumps(swarm_meta))

        before_disk = tree_fingerprint(self.home)
        _, addr, tok = self.start_overview()
        for _ in range(3):
            _, data = self.req(addr, tok, "GET", "/api/overview")
            self.assertEqual(data["summary"]["active_corps"], 0)
            self.assertEqual(data["summary"]["active_swarms"], 0)
            self.assertEqual(data["corps"][0]["online"], False)
            self.assertEqual(data["corps"][0]["status"], "offline")
            self.assertEqual(data["swarms"][0]["state"], "stopped")
            self.assertEqual(data["swarms"][0]["active"], False)
            self.assertEqual(data["swarms"][0]["controller"]["taken_over"], False)

        stream = self.req(addr, tok, "GET", "/api/overview/events", stream=True)
        self.assertEqual(stream.readline(), b": connected\n")
        time.sleep(0.5)
        self.assertEqual(before_disk, tree_fingerprint(self.home),
                         "overview discovery/SSE with reap=false must perform strictly zero disk writes")

    def test_uds_update_advances_revision_once_without_double_increment(self):
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.window("rev-corps")
        _, addr, tok = self.start_overview()

        stream = self.req(addr, tok, "GET", "/api/overview/events", stream=True)
        self.assertEqual(stream.readline(), b": connected\n")
        _, initial = self.req(addr, tok, "GET", "/api/overview")
        rev0 = initial["revision"]

        self.rpc("rev-corps", "control", action="pause")
        ev = None
        for _ in range(120):
            line = stream.readline()
            if line.startswith(b"data: "):
                parsed = json.loads(line[6:].decode("utf-8"))
                if parsed.get("type") == "overview_update":
                    ev = parsed
                    break
        self.assertIsNotNone(ev, "expected SSE overview_update after pause")
        self.assertGreater(ev["revision"], rev0)

        # Follow-up GETs with unchanged state must keep the exact same revision (no bump double-increment).
        _, after1 = self.req(addr, tok, "GET", "/api/overview")
        _, after2 = self.req(addr, tok, "GET", "/api/overview")
        self.assertEqual(after1["revision"], ev["revision"])
        self.assertEqual(after2["revision"], ev["revision"])
        self.assertEqual(after1["corps"][0]["status"], "paused")

    def test_trusted_workspace_custom_env_secret_is_redacted(self):
        trusted_repo = self.base / "trusted-secret-repo"
        trusted_repo.mkdir()
        (trusted_repo / ".kilncode").mkdir()
        custom_secret = "sk-trusted-ws-secret-445566"
        cfg = profiles(self.env["KILNCODE_BASE_URL"])
        cfg["trusted_workspaces"] = [str(trusted_repo.resolve())]
        self.config(cfg)
        (trusted_repo / ".kilncode" / "config.yaml").write_text(
            "profiles:\n"
            "  trusted_custom:\n"
            "    protocol: openai_responses\n"
            "    model: custom-m\n"
            f"    base_url: {self.env['KILNCODE_BASE_URL']}\n"
            "    api_key_env: CUSTOM_TRUSTED_OVERVIEW_KEY\n",
            encoding="utf-8",
        )
        self.cli("board", "open", "--repo", str(trusted_repo), "--name", "secret-board",
                 "--task", "secret payload " + custom_secret, "--json")

        _, addr, tok = self.start_overview(
            cwd=self.root,
            extra_env={"CUSTOM_TRUSTED_OVERVIEW_KEY": custom_secret},
        )
        _, data = self.req(addr, tok, "GET", "/api/overview")
        raw = json.dumps(data, ensure_ascii=False)
        self.assertNotIn(custom_secret, raw)
        self.assertIn("[REDACTED]", raw)


if __name__ == "__main__":
    unittest.main()
