"""A producer waiting to close stdin must not hold or revive a swarm board."""
import json
import os
import select
import subprocess
import unittest

from support import BIN, CLI


class BoardInput(CLI):
    def setUp(self):
        super().setUp()
        self.env["HOME"] = str(self.base)
        self.sid = self.board("open", "--name", "pending")["session_id"]

    def board(self, *args):
        return json.loads(self.cli("board", *args, "--json").stdout)

    def dispatch(self, target, stdin):
        return subprocess.Popen(
            [BIN, "board", "dispatch", target, "--controller", "op", "--units-file", "-", "--json"],
            cwd=self.root, env=self.env, stdin=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True,
        )

    def stop_during_input(self, target, resume):
        reader, writer = os.pipe()
        with os.fdopen(reader, "rb") as source, os.fdopen(writer, "wb", buffering=0) as producer:
            producer.write(b'{"task":"old dispatch"}')
            with self.dispatch(target, source) as proc:
                try:
                    # Once the pipe is empty, the child has consumed the JSON but still needs EOF.
                    self.wait(lambda: proc.poll() is not None or not select.select([source], [], [], 0)[0])
                    self.assertIsNone(proc.poll())
                    stop = subprocess.run([BIN, "board", "stop", "--all", "--json"], cwd=self.root,
                                          env=self.env, text=True, capture_output=True, timeout=10)
                    if resume and stop.returncode == 0:
                        self.board("resume", self.sid)
                    before = self.board("read", self.sid)
                    producer.close()
                    _, error = proc.communicate(timeout=10)
                    self.assertEqual((stop.returncode, proc.returncode, len(self.api.requests)),
                                     (0, 1, 0), (stop.stderr, error))
                    self.assertEqual(before["state"], "open" if resume else "closed")
                    self.assertEqual(self.board("read", self.sid), before)
                finally:
                    if proc.poll() is None:
                        proc.kill()

    def test_stop_while_waiting_for_stdin(self):
        self.stop_during_input(self.sid, False)

    def test_dispatch_by_name_cannot_survive_stop_and_resume(self):
        self.stop_during_input("pending", True)

    def test_preflight_rejects_wrong_controller_without_waiting_for_input(self):
        self.board("takeover", self.sid, "--controller", "other")
        with self.dispatch(self.sid, subprocess.PIPE) as proc:
            try:
                self.assertEqual(proc.wait(timeout=5), 1)
                self.assertIn("already taken over", proc.stderr.read())
            finally:
                if proc.poll() is None:
                    proc.kill()
        self.assertEqual(self.api.requests, [])

    def test_stdin_limit_and_success_on_unchanged_board(self):
        args = ("board", "dispatch", self.sid, "--controller", "op", "--units-file", "-", "--json")
        error = self.cli(*args, input=" " * (1024 * 1024 + 1), code=1).stderr
        self.assertIn("1 MiB", error)
        self.assertEqual(self.api.requests, [])
        out = self.cli(*args, input='{"task":"valid"}').stdout
        self.assertEqual(json.loads(out)["completed_workers"], 1)
        self.assertEqual(len(self.api.requests), 1)


if __name__ == "__main__":
    unittest.main()
