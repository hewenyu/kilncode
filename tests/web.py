"""Check the embedded dashboard over loopback with real socket-backed commanders."""
import http.client
import json
import subprocess
import unittest
import urllib.parse

from support import BIN, CLI, answer, call, profiles


class Console(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.web = subprocess.Popen([BIN, "ui"], cwd=self.root, env=self.env, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(self.stop_web)
        self.web.stdout.readline()
        url = urllib.parse.urlsplit(self.web.stdout.readline().strip())
        self.assertEqual(url.hostname, "127.0.0.1")
        self.address, self.token = url.netloc, url.fragment
        self.assertGreaterEqual(len(self.token), 32)

    def stop_web(self):
        self.web.terminate()
        self.web.communicate(timeout=6)

    def fetch(self, path, data=None, status=200, headers=None):
        conn = http.client.HTTPConnection(self.address, timeout=8)
        self.addCleanup(conn.close)
        h = {"X-Kiln-Token": self.token}
        h.update(headers or {})
        if data:
            h["Content-Type"] = "application/json"
        conn.request("POST" if data else "GET", path, json.dumps(data) if data else None, h)
        resp = conn.getresponse()
        self.assertEqual(resp.status, status, path)
        self.assertEqual(resp.getheader("Cache-Control"), "no-store")
        if path == "/api/events":
            self.addCleanup(resp.close)
            return resp
        body = resp.read().decode()
        self.assertNotIn(self.token, body)
        return json.loads(body) if path.startswith("/api") else body

    def test_embed_and_authenticate_every_control_request(self):
        self.assertIn("kilncode", self.fetch("/"))
        self.assertIn("resolve_approval", self.fetch("/app.js"))
        self.assertIn(".node", self.fetch("/style.css"))
        self.fetch("/api/corps", status=403, headers={"X-Kiln-Token": ""})
        self.fetch("/api/corps", status=403, headers={"Host": "untrusted.invalid"})
        self.fetch("/api/corps", status=403, headers={"Origin": "https://untrusted.invalid"})
        self.fetch("/api/corps/ci", {"op": "resume"}, 403, {"X-Kiln-Token": "wrong"})
        self.assertEqual(self.fetch("/api/corps")["corps"], [])

    def test_aggregator_physical_approval_and_live_updates(self):
        w = self.window("agent", "--mode", "auto", root=self.base / "subproject")
        api = "/api/corps/agent"
        self.assertEqual(self.fetch("/api/corps")["corps"][0]["corps_id"], "agent")
        stream = self.fetch("/api/events")

        def event(kind):
            for _ in range(100):
                line = stream.readline()
                if line.startswith(b"data: "):
                    e = json.loads(line[6:])
                    if e["type"] == kind:
                        return e
            self.fail("missing " + kind)

        self.assertEqual(event("subscribed")["corps_id"], "agent")
        self.fetch(api, {"op": "switch_model", "role": "commander", "profile": "locked"})
        self.assertEqual(event("model_switch")["payload"]["reasoning_level"], "high")
        self.fetch(api, {"op": "set_reasoning", "role": "commander", "reasoning_level": "max"}, 409)
        self.assertEqual(self.api.requests, [])
        self.sequence(answer(call("edit_file", {"path": "result", "new_str": "verified"})),
                      answer(text='{"decision":"reject","reason":"requires permission"}'),
                      answer(text="approved from web"))
        w.send("write a file")
        msg = event("approval_requested")["payload"]
        w.expect("裁决 [1/2/3]")
        self.fetch(api, {"op": "resolve_approval", "approval_id": msg["approval_id"], "decision": "allow_once"})
        w.expect("approved from web")
        self.assertEqual(event("approval_resolved")["payload"]["decision"], "allow_once")
        self.assertEqual(self.fetch(api, {"op": "journal"})["changes"][-1]["path"], "result")
        self.assertEqual((self.base / "subproject/result").read_text(), "verified")

    def test_resume_run_and_stop_headless(self):
        self.cli("--name", "ci", "first")
        path = "/api/corps/ci"
        self.assertEqual(self.fetch(path, {"op": "tail_turns"})["turns"][0]["task"], "first")
        self.assertTrue(self.fetch(path, {"op": "resume"})["online"])
        self.addCleanup(self.close_headless)
        self.fetch(path, {"op": "resume"}, 409)
        self.fetch(path, {"op": "control", "action": "pause"})
        self.fetch(path, {"op": "send_msg", "content": "second"})
        self.assertEqual(len(self.api.requests), 1)
        self.fetch(path, {"op": "control", "action": "resume"})
        self.wait(lambda: len(self.api.requests) == 2 and self.rows("ci")[0]["status"] == "idle")
        self.assertIn("second", self.fetch(path, {"op": "tail_turns"})["turns"][-1]["task"])
        self.assertEqual(self.fetch(path, {"op": "board"})["entries"], [])
        self.fetch(path, {"op": "control", "action": "shutdown"})
        self.wait(lambda: not self.rows("ci")[0]["online"])

    def close_headless(self):
        if self.rows("ci")[0]["online"]:
            self.rpc("ci", "control", action="shutdown")

    def test_multiline_full_text_and_concurrent_sse_streams(self):
        self.sequence(answer(text="line one\nline two\nline three"))
        self.cli("--name", "multi", "task line 1\ntask line 2")
        turn = self.fetch("/api/corps/multi", {"op": "tail_turns"})["turns"][0]
        self.assertNotIn("\n", turn["summary"])
        self.assertIn("line one\nline two\nline three", turn["full_text"])
        self.assertIn("task line 1\ntask line 2", turn["full_task"])
        streams = [self.fetch("/api/events") for _ in range(10)]
        for s in streams:
            self.assertEqual(s.readline(), b": connected\n")
        # Control plane remains responsive despite 10 active SSE streams (ThreadPool(32)).
        corps = self.fetch("/api/corps")["corps"]
        self.assertEqual(corps[0]["corps_id"], "multi")


if __name__ == "__main__":
    unittest.main()
