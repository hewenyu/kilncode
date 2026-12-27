"""Exercise the installed CLI against a local model endpoint."""
import contextlib
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest

BIN = str(Path(sys.argv.pop(1)).resolve())
KEY = "local-mock-credential"


def call(name, args, id="call_1"):
    return {"type": "function_call", "call_id": id, "name": name, "arguments": json.dumps(args)}


def answer(*items, text=""):
    items = list(items)
    if text:
        items.append({"type": "message", "content": [{"type": "output_text", "text": text}]})
    return {"object": "response", "status": "completed", "output": items,
            "usage": {"input_tokens": 7, "output_tokens": 3}}


def stream(*events):
    return "".join("data: " + json.dumps(e, ensure_ascii=False) + "\r\n\r\n" for e in events).encode()


def completed(*items, text=""):
    return stream({"type": "response.completed", "response": answer(*items, text=text)})


def outputs(body):
    return [i["output"] for i in body["input"] if i.get("type") == "function_call_output"]


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        api = self.server
        api.requests.append((self.path, self.headers, body))
        try:
            reply = api.respond(body)
            status = 200
            if isinstance(reply, tuple):
                status, reply = reply
        except Exception as e:
            api.errors.append(repr(e))
            status, reply = 500, {"message": str(e)}
        sse = isinstance(reply, bytes)
        if not sse:
            reply = json.dumps(reply, ensure_ascii=False).encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/event-stream" if sse else "application/json")
        self.send_header("Content-Length", str(len(reply)))
        self.end_headers()
        with contextlib.suppress(BrokenPipeError, ConnectionResetError):
            for i in range(0, len(reply), 19 if sse else 4096):
                self.wfile.write(reply[i:i + (19 if sse else 4096)])


class CLI(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="kiln_test_")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name)
        self.root = self.base / "项目 with spaces"
        self.root.mkdir()
        self.home = self.base / "state"
        self.api = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.api.requests = []
        self.api.errors = []
        self.api.respond = lambda body: answer(text="成功")
        thread = threading.Thread(target=self.api.serve_forever, args=(0.02,), daemon=True)
        thread.start()
        self.addCleanup(self.api.server_close)
        self.addCleanup(self.api.shutdown)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("KILNCODE_")}
        self.env.update(KILNCODE_HOME=str(self.home), KILNCODE_API_KEY=KEY,
                        KILNCODE_BASE_URL=f"http://127.0.0.1:{self.api.server_port}")

    def tearDown(self):
        self.assertEqual([], self.api.errors)

    def sequence(self, *replies):
        replies = iter(replies)
        self.api.respond = lambda body: next(replies)

    def cli(self, *args, code=0, input="", env=None, cwd=None):
        p = subprocess.run([BIN, *args], cwd=cwd or self.root, input=input, text=True,
                           capture_output=True, env={**self.env, **(env or {})}, timeout=15)
        self.assertEqual(code, p.returncode, (args, p.stdout, p.stderr))
        self.assertNotIn(KEY, p.stdout + p.stderr)
        return p

    def events(self, id="last"):
        return [json.loads(line) for line in self.cli("show", id, "--json").stdout.splitlines()]

    def test_config_and_missing_credentials(self):
        self.assertIn("kilncode 0.", self.cli("--version").stdout)
        self.assertIn("KILNCODE_API_KEY", self.cli("hello", code=1, env={"KILNCODE_API_KEY": ""}).stderr)
        self.assertIn("must use HTTPS", self.cli("--no-save", "test", code=1,
                      env={"KILNCODE_BASE_URL": "http://example.org"}).stderr)
        self.cli("--protocol", "other", code=2)
        self.cli("--read-only", "--yes", "hello", code=2)
        self.cli("--max-steps", "0", "hello", code=2)
        self.assertFalse(self.home.exists())
        self.assertEqual(self.api.requests, [])

    def test_responses_tools_resume_and_context(self):
        (self.root / "AGENTS.md").write_text("使用中文")
        target = self.root / "sample.txt"
        target.write_text("first\n残缺\n")
        self.sequence(completed(call("list_files", {}), call("search", {"query": "残缺"}, "c2"),
                                call("read_file", {"path": "sample.txt", "offset": 2}, "c3")),
                      answer(call("edit_file", {"path": "sample.txt", "old_text": "残缺",
                                                "new_text": "完整"}, "c4")),
                      completed(call("write_file", {"path": "sub/n.txt", "content": "ok"}, "c5"),
                                call("shell", {"command": "cat sub/n.txt"}, "c6")),
                      stream({"type": "response.output_text.delta", "delta": "完"},
                             {"type": "response.completed", "response": answer(text="完成")}))
        result = self.cli("--yes", input="fix this")
        self.assertEqual(result.stdout, "完成\n")
        self.assertEqual(target.read_text(), "first\n完整\n")
        path, headers, first = self.api.requests[0]
        self.assertEqual(path, "/v1/responses")
        self.assertEqual(headers["Authorization"], "Bearer " + KEY)
        self.assertNotIn("x-api-key", headers)
        self.assertIn("使用中文", first["instructions"])
        self.assertEqual(first["model"], "deepseek-v4.1-flash")
        self.assertFalse(first["store"])
        self.assertTrue(all(t["type"] == "function" for t in first["tools"]))
        last = self.api.requests[-1][2]
        self.assertEqual(last, json.loads(self.cli("context").stdout))
        self.assertEqual(first, json.loads(self.cli("context", "last", "--step", "1").stdout))
        self.cli("context", "--step", "0", code=2)
        self.cli("context", "--step", "8", code=1)
        seen = outputs(last)
        self.assertIn("sample.txt", seen[0])
        self.assertIn("sample.txt:2:", seen[1])
        self.assertEqual(seen[2], "2: 残缺\n")
        self.assertEqual(seen[-1], "exit 0\nok")
        self.assertEqual([e["status"] for e in self.events() if e["type"] == "tool"], ["ok"] * 6)
        self.sequence({"type": "message", "content": [{"type": "text", "text": "继续"}]})
        self.cli("--protocol", "anthropic", "--resume", "last", "continue")
        messages = self.api.requests[-1][2]["messages"]
        self.assertEqual(messages[0]["content"][0]["text"], "fix this")
        self.assertEqual(messages[-1]["content"][0]["text"], "continue")
        files = list((self.home / "sessions").glob("*.jsonl"))
        self.assertEqual(len(files), 1)
        self.assertEqual(files[0].stat().st_mode & 0o777, 0o600)
        self.assertNotIn(KEY, files[0].read_text())
        self.assertEqual(self.cli("sessions", "--json", cwd=self.base).stdout, "[]\n")
        self.cli("--resume", "last", "hello", cwd=self.base, code=1)

    def test_anthropic_sse(self):
        (self.root / "a").write_text("line")
        self.sequence(
            stream({"type": "message_start", "message": {"usage": {"input_tokens": 9}}},
                   {"type": "content_block_start", "index": 1, "content_block": {
                       "type": "tool_use", "id": "c", "name": "read_file", "input": {}}},
                   *[{"type": "content_block_delta", "index": 1,
                      "delta": {"type": "input_json_delta", "partial_json": part}}
                     for part in ['{"path":', '"a"}']],
                   {"type": "content_block_stop", "index": 1},
                   {"type": "message_delta", "delta": {"stop_reason": "tool_use"}, "usage": {"output_tokens": 3}},
                   {"type": "message_stop"}),
            stream({"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}},
                   {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "读到了"}},
                   {"type": "content_block_stop", "index": 0}, {"type": "message_stop"}))
        p = self.cli("--protocol", "anthropic", "read", env={"KILNCODE_BASE_URL": self.env["KILNCODE_BASE_URL"] + "/v1/"})
        self.assertEqual(p.stdout, "读到了\n")
        path, headers, body = self.api.requests[-1]
        self.assertEqual(path, "/v1/messages")
        self.assertEqual(headers["x-api-key"], KEY)
        self.assertNotIn("Authorization", headers)
        self.assertEqual(headers["anthropic-version"], "2023-06-01")
        self.assertIn("input_schema", body["tools"][0])
        self.assertEqual(body["messages"][-1]["content"][0],
                         {"type": "tool_result", "tool_use_id": "c", "content": "1: line\n", "is_error": False})
        self.assertEqual(body, json.loads(self.cli("context").stdout))
        self.assertEqual(json.loads(self.cli("stats", "--json").stdout)["input_tokens"], 9)

    def test_approval_and_read_only(self):
        bad = answer(call("write_file", {"path": "unexpected", "content": "bad"}),
                     call("shell", {"command": "touch shell-file"}, "bad"))
        for flags in [[], ["--read-only"]]:
            self.sequence(bad, answer(text="denied"))
            self.cli(*flags, "request")
            self.assertEqual([e["status"] for e in self.events() if e["type"] == "tool"], ["denied", "denied"])
            self.assertFalse((self.root / "unexpected").exists())
            self.assertFalse((self.root / "shell-file").exists())
        self.assertEqual({t["name"] for t in self.api.requests[-1][2]["tools"]},
                         {"list_files", "read_file", "search"})

    def test_workspace_boundaries_and_stale_writes(self):
        target = self.root / "target.txt"
        target.write_text("same same")
        other = self.base / "private"
        other.write_text("not for the model")
        (self.root / "link").symlink_to(other)
        (self.root / ".env").write_text("not for the model")
        (self.root / "directory").symlink_to(self.base)
        first = answer(call("read_file", {"path": "../private"}),
                       call("read_file", {"path": "link"}, "link"),
                       call("read_file", {"path": ".env"}, "env"),
                       call("write_file", {"path": "directory/private", "content": "x"}, "write"),
                       call("write_file", {"path": "target.txt", "content": "x"}, "unread"),
                       call("read_file", {"path": "target.txt"}, "read"),
                       call("edit_file", {"path": "target.txt", "old_text": "same", "new_text": "X"}, "dupe"))

        def respond(body):
            if len(self.api.requests) == 1:
                return first
            if len(self.api.requests) == 2:
                target.write_text("someone else's change")
                return answer(call("write_file", {"path": "target.txt", "content": "lost update"}))
            return answer(text="done")

        self.api.respond = respond
        self.cli("--yes", "test")
        seen = outputs(self.api.requests[-1][2])
        self.assertEqual(sum(s.startswith("error:") for s in seen), 7)
        self.assertIn("exactly once", seen[-2])
        self.assertIn("changed since", seen[-1])
        self.assertNotIn("not for the model", str(seen))
        self.assertEqual(other.read_text(), "not for the model")
        self.assertEqual(target.read_text(), "someone else's change")

    def test_shell_timeout_output_limit_and_scripts(self):
        script = "python3 - <<'PY'\nimport csv\nprint(5)\nPY"
        self.sequence(answer(call("shell", {"command": script}),
                             call("shell", {"command": 'test -z "$KILNCODE_API_KEY" && echo good'}, "c2"),
                             call("shell", {"command": "sleep 3; touch overdue", "timeout_seconds": 1}, "c3"),
                             call("shell", {"command": "head -c 90000 /dev/zero | tr '\\0' x"}, "c4")),
                      answer(text="done"))
        self.cli("--yes", "sum")
        seen = outputs(self.api.requests[-1][2])
        self.assertIn("good", seen[1])
        self.assertIn("timed out", seen[2])
        self.assertIn("truncated", seen[3])
        self.assertLess(len(seen[3]), 25000)
        stats = json.loads(self.cli("stats", "--json").stdout)
        self.assertEqual(stats["tools"][0]["count"], 4)
        self.assertEqual(stats["tools"][0]["error"], 1)
        record = json.loads(self.cli("scripts", "csv", "--json").stdout)
        self.assertEqual(record["code"], script)
        self.assertEqual(record["step"], 1)
        self.assertEqual(record["prompt"], "sum")
        self.assertFalse((self.root / "overdue").exists())

    def test_redaction_no_save_and_limits(self):
        self.sequence(stream({"type": "response.output_text.delta", "delta": KEY[:5]},
                             {"type": "response.output_text.delta", "delta": KEY[5:]},
                             {"type": "response.completed", "response": answer(text=KEY)}))
        self.cli("--no-save", "hide " + KEY)
        self.assertNotIn(KEY, str(self.api.requests[0][2]))
        self.assertFalse(self.home.exists())
        self.sequence((401, {"error": {"message": "bad credential " + KEY}}))
        self.assertIn("HTTP 401", self.cli("test", code=1).stderr)
        self.assertNotIn(KEY, self.cli("show", "--json").stdout)
        self.sequence(answer(call("list_files", {})))
        self.assertIn("max-steps", self.cli("--max-steps", "1", "test", code=1).stderr)

    def test_incomplete_stream_never_executes_and_recovers(self):
        item = call("shell", {"command": "touch unexpected"})
        self.sequence(stream({"type": "response.output_item.done", "item": item}))
        self.assertIn("incomplete", self.cli("--yes", "try", code=1).stderr)
        self.assertFalse((self.root / "unexpected").exists())
        self.sequence(answer(text="ok"))
        self.cli("--resume", "last", "continue")
        self.assertFalse((self.root / "unexpected").exists())

    def test_resume_pairs_unfinished_calls_without_repeating_them(self):
        self.cli("initial")
        file = next((self.home / "sessions").glob("*.jsonl"))
        rows = self.events()
        last = rows[-1]
        last["text"] = ""
        last["calls"] = [{"name": "shell", "id": "pending", "arguments": {"command": "touch duplicated"}}]
        file.write_text("".join(json.dumps(row) + "\n" for row in rows))
        self.cli("--yes", "--resume", "last", "continue")
        self.assertIn("unknown", outputs(self.api.requests[-1][2])[0])
        self.assertFalse((self.root / "duplicated").exists())

    def test_setup_updates_are_append_only(self):
        (self.root / "AGENTS.md").write_text("local rules A")
        self.cli("first")
        rows = self.events()
        file = next((self.home / "sessions").glob("*.jsonl"))
        rows[0]["tools"] = rows[0]["tools"][:3]
        file.write_text("".join(json.dumps(row) + "\n" for row in rows))
        self.assertEqual(len(json.loads(self.cli("context").stdout)["tools"]), 3)
        (self.root / "AGENTS.md").write_text("local rules B")
        self.cli("--resume", "last", "second")
        body = self.api.requests[-1][2]
        self.assertIn("local rules B", body["instructions"])
        self.assertEqual(len(body["tools"]), 6)
        before = json.loads(self.cli("context", "--step", "1").stdout)
        self.assertIn("local rules A", before["instructions"])
        self.assertEqual(len(before["tools"]), 3)
        self.assertEqual(self.events()[:len(rows)], rows)
        self.assertEqual(self.events()[len(rows)]["type"], "setup")
        self.assertEqual(body, json.loads(self.cli("context").stdout))

    def test_bad_tail_does_not_hide_other_sessions(self):
        self.cli("first")
        file = next((self.home / "sessions").glob("*.jsonl"))
        with file.open("a") as log:
            log.write('{"type":"ass')
        self.cli("second")
        for cmd in ("sessions", "scripts", "stats"):
            self.assertIn("complete records only", self.cli(cmd, "--json").stderr)
        self.assertEqual(len(json.loads(self.cli("sessions", "--json").stdout)), 2)
        original = file.read_bytes()
        self.assertIn("incomplete", self.cli("--resume", file.stem, "continue", code=1).stderr)
        self.assertEqual(original, file.read_bytes())

    def test_budget_drops_whole_older_turns_but_preserves_history(self):
        self.cli("one" * 33000)
        self.cli("--resume", "last", "two" * 33000)
        self.cli("--resume", "last", "three" * 20000)
        body = self.api.requests[-1][2]
        self.assertEqual([i["role"] for i in body["input"]], ["user", "assistant", "user"])
        self.assertTrue(body["input"][0]["content"].startswith("two"))
        self.assertEqual(len([e for e in self.events() if e["type"] == "user"]), 3)
        self.assertEqual(body, json.loads(self.cli("context").stdout))

    def test_malformed_and_failed_events(self):
        cases = [
            stream({"type": "response.incomplete", "response": {"incomplete_details": {"reason": "limit"}}}),
            stream({"type": "error", "error": {"message": "invalid request"}}),
            answer(call("write_file", {"path": "forbidden", "content": "x"}),
                   call("write_file", {"path": "forbidden", "content": "x"})),
            b"data: {malformed}\n\n",
        ]
        for case in cases:
            self.sequence(case)
            self.cli("--yes", "handle", code=1)
            self.assertFalse((self.root / "forbidden").exists())

    def test_invalid_calls_are_reported(self):
        malformed = call("shell", {}, "no")
        malformed["arguments"] = '{"command":'
        self.sequence(answer(malformed, call("bogus", {}, "unknown"),
                             call("shell", {"command": "true", "timeout_seconds": 0}, "range")),
                      answer(text="ok"))
        self.cli("--yes", "try")
        seen = outputs(self.api.requests[-1][2])
        self.assertIn("JSON object", seen[0])
        self.assertIn("unknown tool", seen[1])
        self.assertIn("range", seen[2])


if __name__ == "__main__":
    unittest.main(verbosity=2)
