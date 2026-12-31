"""Exercise the installed CLI against a local model endpoint."""
import contextlib
import errno
import fcntl
import struct
import termios
import http.server
import json
import pty
import select
import socket
import time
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


def resp_msg(role, text, **extra):
    part = "output_text" if role == "assistant" else "input_text"
    return {"type": "message", "role": role, "content": [{"type": part, "text": text}], **extra}


def item_text(item):
    content = item.get("content", "")
    if isinstance(content, str):
        return content
    if isinstance(content, list):
        return "\n".join(p.get("text", "") for p in content if isinstance(p, dict) and "text" in p)
    return ""


def wire_prefix_len(body):
    items = body.get("input", [])
    i = 0
    if i < len(items) and items[i].get("role") == "developer" and str(items[i].get("id", "")).startswith("msg_"):
        i += 1
    if i < len(items) and items[i].get("role") == "developer":
        i += 1
    if i < len(items) and items[i].get("role") == "user" and item_text(items[i]).lstrip().startswith("<environment_context>"):
        i += 1
    return i


def wire_conv(body):
    return body["input"][wire_prefix_len(body):]


def wire_dev_texts(body):
    if "messages" in body:
        sys_val = body.get("system", [])
        if isinstance(sys_val, str):
            return [sys_val]
        return [b.get("text", "") for b in sys_val if isinstance(b, dict) and "text" in b]
    return [item_text(i) for i in body.get("input", []) if i.get("role") == "developer"]


def wire_system_text(body):
    return "\n\n".join(wire_dev_texts(body))


def wire_user_prompts(body):
    if "messages" in body:
        out = []
        for msg in body["messages"]:
            if msg.get("role") != "user":
                continue
            for part in msg.get("content", []):
                if isinstance(part, dict) and part.get("type") == "text":
                    text = part.get("text", "")
                    if not text.lstrip().startswith("<environment_context>"):
                        out.append(text)
        return out
    return [
        item_text(item) for item in wire_conv(body)
        if item.get("role") == "user" and not item_text(item).lstrip().startswith("<environment_context>")
    ]


def wire_all_texts(body):
    if "messages" in body:
        return wire_dev_texts(body) + [item_text(m) for m in body["messages"] if item_text(m)]
    return [item_text(i) for i in body.get("input", []) if i.get("type") == "message" or "content" in i]


def wire_find_message(body, role, substr):
    items = body["messages"] if "messages" in body else body.get("input", [])
    for item in items:
        if item.get("role") == role and substr in item_text(item):
            return item
    return None


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        api = self.server
        api.requests.append((self.path, self.headers, None))
        fn = getattr(api, "get_respond", None)
        status, reply = fn(self.path, self.headers) if fn else (404, {"error": "not found"})
        data = json.dumps(reply, ensure_ascii=False).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        with contextlib.suppress(BrokenPipeError, ConnectionResetError):
            self.wfile.write(data)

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


class Window:
    def __init__(self, env, root, name, *options, dimensions=None):
        self.master, slave = pty.openpty()
        if dimensions:
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("hhhh", *dimensions, 0, 0))
        self.p = subprocess.Popen([BIN, *options] if options[:1] == ("resume",) else [BIN, "--name", name, *options], stdin=slave, stdout=slave, stderr=slave,
                                  cwd=root, env=env, start_new_session=True)
        os.close(slave)
        self.buf = b""
        self.name = name
        self.changed = threading.Condition()
        self.stopping = threading.Event()
        self.closed = False
        self.reader = threading.Thread(target=self.drain, daemon=True)
        self.reader.start()

    def drain(self):
        # Emulate a real terminal even while the test is listening on UDS, HTTP
        # or another window. Darwin's PTY can fill after a single status panel.
        try:
            while not self.stopping.is_set():
                if not select.select([self.master], [], [], 0.1)[0]:
                    continue
                try:
                    chunk = os.read(self.master, 65536)
                except OSError as error:
                    if error.errno != errno.EIO:
                        raise
                    break  # Linux signals the last slave closing with EIO.
                if not chunk:
                    break
                with self.changed:
                    self.buf += chunk
                    self.changed.notify_all()
        finally:
            with self.changed:
                self.closed = True
                self.changed.notify_all()

    def expect(self, needle, timeout=6):
        token = needle.encode()
        with self.changed:
            self.changed.wait_for(lambda: token in self.buf or self.closed, timeout)
            if token not in self.buf:
                raise AssertionError(f"{self.name}: no {needle!r} in {self.buf.decode(errors='replace')!r}")
            head, self.buf = self.buf.split(token, 1)
            return head.decode(errors="replace")

    def send(self, line):
        os.write(self.master, (line + "\r").encode())

    def exit(self):
        if self.p.poll() is None:
            self.send("/exit")
            try:
                self.p.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
        if self.master >= 0:
            self.stopping.set()
            self.reader.join(timeout=2)
            os.close(self.master)
            self.master = -1


class CLI(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="kc", dir="/tmp")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name)
        self.root = self.base / "项目 with spaces"
        self.root.mkdir()
        self.home = self.base / "state"
        self.home.mkdir()
        self.api = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.api.requests = []
        self.api.errors = []
        self.api.respond = lambda body: answer(text="成功")
        thread = threading.Thread(target=self.api.serve_forever, args=(0.02,), daemon=True)
        thread.start()
        self.addCleanup(self.api.server_close)
        self.addCleanup(self.api.shutdown)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("KILNCODE_")}
        self.env.update(TERM="xterm-256color", KILNCODE_HOME=str(self.home), KILNCODE_API_KEY=KEY,
                        KILNCODE_BASE_URL=f"http://127.0.0.1:{self.api.server_port}")

        self.config({"retry": {"base_delay_ms": 1, "max_delay_ms": 8}})

    def tearDown(self):
        self.assertEqual([], self.api.errors)

    def sequence(self, *replies):
        replies = iter(replies)
        self.api.respond = lambda body: next(replies)

    def cli(self, *args, code=0, input="", env=None, cwd=None, timeout=15):
        merged = {k: v for k, v in {**self.env, **(env or {})}.items() if v is not None}
        p = subprocess.run([BIN, *args], cwd=cwd or self.root, input=input, text=True,
                           capture_output=True, env=merged, timeout=timeout)
        self.assertEqual(code, p.returncode, (args, p.stdout, p.stderr))
        self.assertNotIn(KEY, p.stdout + p.stderr)
        return p

    def events(self, id="last"):
        return [json.loads(line) for line in self.cli("show", id, "--json").stdout.splitlines()]

    def config(self, data, local=False):
        file = (self.root / ".kilncode" if local else self.home) / "config.yaml"
        file.parent.mkdir(parents=True, exist_ok=True)
        if not local and data and not all(k in data.get("roles", {}) for k in ("commander", "executor", "auditor")):
            # Tests with partial overrides use an explicit local mock, never a product default.
            routes = mock_routes(self.env["KILNCODE_BASE_URL"])
            def merge(target, patch):
                for key, value in patch.items():
                    if isinstance(value, dict) and isinstance(target.get(key), dict):
                        if "model" in value or "protocol" in value:
                            target[key].pop("reasoning", None)
                        merge(target[key], value)
                    else:
                        target[key] = value
            merge(routes, data)
            data = routes
        file.write_text(json.dumps(data))

    def window(self, name, *options, root=None, resume=False):
        root = root or self.root
        root.mkdir(exist_ok=True)
        if resume:
            options = ("resume", name, *options)
        win = Window(self.env, root, name, *options)
        self.addCleanup(win.exit)
        win.expect(name + " ›")
        return win

    def rows(self, *args):
        return json.loads(self.cli("ls", "--json", *args).stdout)

    def rpc(self, name, op="snapshot", **data):
        msg = json.dumps(dict(op=op, **data))
        return json.loads(self.cli("rpc", name, msg).stdout)

    def subscribe(self, name):
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(sock.close)
        sock.settimeout(5)
        sock.connect(self.rows(name)[0]["socket"])
        sock.sendall(b'{"op":"subscribe"}\n')
        stream = sock.makefile("rb")
        self.addCleanup(stream.close)
        self.assertEqual(json.loads(stream.readline())["type"], "subscribed")
        return stream

    def wait(self, check, timeout=6):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            value = check()
            if value:
                return value
            time.sleep(.03)
        self.fail("time out waiting for " + repr(check))

    def context(self, name, step):
        return json.loads(self.cli("context", name, "--step", str(step)).stdout)


def anthropic(*blocks, text=""):
    items = list(blocks)
    if text:
        items.append({"type": "text", "text": text})
    return {"id": "msg_1", "type": "message", "role": "assistant", "content": items,
            "stop_reason": "tool_use" if any(b["type"] == "tool_use" for b in items) else "end_turn",
            "usage": {"input_tokens": 11, "output_tokens": 5}}


def use(name, args, id="toolu_1"):
    return {"type": "tool_use", "id": id, "name": name, "input": args}


def mock_routes(url):
    routes = json.loads((Path(__file__).parent / "fixtures/routes.json").read_text())
    for profile in routes["profiles"].values():
        profile["base_url"] = url
    return routes


def profiles(url):
    def profile(name, **args):
        return dict(model=name, base_url=url + "/v1", protocol="openai_responses",
                    api_key_env="KILNCODE_API_KEY", **args)

    high = {"id": "high", "wire": {"reasoning": {"effort": "high"}}}
    maximum = {"id": "max", "label": "上限", "wire": {"reasoning": {"effort": "xhigh"}}}
    available = {
        "pair": profile("two", reasoning={"default": "high", "levels": [high, maximum]},
                        extra={"reasoning": {"summary": "auto"}}),
        "locked": profile("one", reasoning={"levels": [high]}),
        "fast": profile("none"),
        "budget": {"model": "thinking", "base_url": url, "protocol": "anthropic_messages",
                   "api_key_env": "KILNCODE_API_KEY",
                   "extra": {"temperature": 1, "top_p": .8, "max_tokens": 8000},
                   "reasoning": {"default": "deep", "levels": [
                       {"id": "off", "wire": {}},
                       {"id": "deep", "wire": {"thinking": {"type": "enabled", "budget_tokens": 8500}}}]}},
        "judge": profile("auditor"),
    }
    return {"profiles": available,
            "roles": {"commander": {"default": "pair", "candidates": ["pair", "locked", "fast", "budget"]},
                      "executor": {"default": "fast", "candidates": ["fast", "budget", "pair"]},
                      "auditor": {"profile": "judge"}},
            "retry": {"base_delay_ms": 1, "max_delay_ms": 4}}
