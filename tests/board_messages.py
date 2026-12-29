"""Controller notes belong to one dispatch, never to a public board snapshot."""
from concurrent.futures import ThreadPoolExecutor
import json
import socket
import threading
import unittest

from support import CLI, KEY, answer, call, outputs, profiles


class BoardMessages(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.sid = json.loads(self.cli("board", "open", "--json").stdout)["session_id"]

    def dispatch(self, *flags):
        return self.cli("board", "dispatch", self.sid, "--controller", "operator",
                        "--unit", json.dumps({"name": "reviewer", "task": "review"}), *flags).stdout

    def test_only_dispatch_receives_the_note(self):
        marker = "decide-later-A72"
        self.sequence(answer(call("unit_send", {"to": "leader", "content": marker + " " + KEY})),
                      answer(text="review complete"))
        result = json.loads(self.dispatch("--json"))
        self.assertEqual(outputs(self.api.requests[-1][2]), ["queued"])
        wave = result["wave_result"]
        self.assertIn("messages", wave)
        tool = next(t for t in self.api.requests[0][2]["tools"] if t["name"] == "unit_send")
        self.assertIn("dispatch", tool["description"])
        self.assertIn("omitted", tool["description"])
        note, = wave["messages"]
        self.assertEqual((note["from"], note["content"]), ("reviewer", marker + " [REDACTED]"))
        self.assertEqual(wave["messages_omitted"], 0)
        self.assertNotIn(marker, self.cli("board", "read", self.sid, "--json").stdout)
        self.assertNotIn(marker, self.cli("board", "list", "--all", "--json").stdout)
        self.assertNotIn(marker, next(self.home.rglob(f"{self.sid}.meta.json")).read_text())
        self.cli("board", "resume", self.sid)
        self.sequence(answer(text="second wave"))
        self.assertEqual(json.loads(self.dispatch("--json"))["wave_result"]["messages"], [])

    def test_report_limit_accounts_for_every_queued_note(self):
        notes = [call("unit_send", {"to": "leader", "content": str(i) * 10000}, f"n{i}") for i in range(3)]
        self.sequence(answer(*notes), answer(text="done"))
        wave = json.loads(self.dispatch("--json"))["wave_result"]
        self.assertEqual(outputs(self.api.requests[-1][2]), ["queued"] * len(notes))
        self.assertGreater(wave["messages_omitted"], 0)
        self.assertEqual(len(wave["messages"]) + wave["messages_omitted"], len(notes))
        self.cli("board", "resume", self.sid)
        self.sequence(answer(*notes), answer(text="done"))
        self.assertIn(f'messages_omitted: {wave["messages_omitted"]}', self.dispatch())

    def test_text_dispatch_prints_the_sender_and_safe_note(self):
        self.sequence(answer(call("unit_send", {"to": "leader", "content": "decide-X\x1b[2J " + KEY})),
                      answer(text="done"))
        text = self.dispatch()
        self.assertIn("decide-X", text)
        self.assertIn("reviewer", text)
        self.assertNotIn("\x1b", text)

    def test_live_subscriber_does_not_receive_the_note_as_tool_arguments(self):
        ready, release, finish = threading.Event(), threading.Event(), threading.Event()
        marker = "private-A72"

        def respond(body):
            if not outputs(body):
                ready.set()
                release.wait(8)
                return answer(call("unit_send", {"to": "leader", "content": marker}))
            finish.wait(8)
            return answer(text="done")

        self.api.respond = respond
        with ThreadPoolExecutor(1) as pool:
            result = pool.submit(self.dispatch, "--json")
            try:
                self.assertTrue(ready.wait(5))
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
                    sock.settimeout(5)
                    sock.connect(str(next(self.home.rglob(f"{self.sid}.sock"))))
                    sock.sendall(b'{"op":"subscribe"}\n')
                    with sock.makefile("rb") as stream:
                        self.assertEqual(json.loads(stream.readline())["type"], "subscribed")
                        release.set()
                        for line in stream:
                            self.assertNotIn(marker, line.decode())
                            if json.loads(line)["type"] == "tool_result":
                                break
                        else:
                            self.fail("missing tool result")
            finally:
                release.set()
                finish.set()
            self.assertIn(marker, result.result())


if __name__ == "__main__":
    unittest.main()
