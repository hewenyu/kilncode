"""Real executor processes, interrupted wave commits and plugin result boundaries."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import threading
import time
import unittest

from support import BIN, CLI, answer, call, outputs, profiles, wire_dev_texts, wire_user_prompts
import extensions


class Waves(CLI):
    install = extensions.Extensions.install

    def test_turn_keeps_every_wave_and_its_actual_route_on_resume(self):
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.sequence(answer(call("spawn_unit", {"name": "docs", "task": "review"}, "a")),
                      answer(text="reviewed"),
                      answer(call("spawn_unit", {"name": "build", "task": "try", "max_turns": 1}, "b")),
                      answer(call("read_file", {"path": "."})), answer(text="end"))
        cmd = self.cli("--name", "lead", "--executor", "pair", "--executor-effort", "max", "swarm", "review")
        self.assertIn("本轮 · 计划 2 · 启动 2 · 成功 1 · 失败 1", cmd.stderr)
        events = self.events("lead")
        rows = self.rows("lead")[0]["last_units"]
        self.assertEqual([(r["name"], r["status"]) for r in rows], [("docs", "done"), ("build", "error")])
        for row in rows:
            lifecycle = [e["payload"] for e in events if e["type"].startswith("subagent_")
                         and e["payload"]["actor"] == row["actor"]]
            self.assertEqual([p["status"] for p in lifecycle], ["assigned", "running", row["status"]])
            for p in [row, *lifecycle]:
                self.assertEqual((p["model"], p["reasoning_level"], p["route_source"]),
                                 ("two", "max", "user_executor"))
                self.assertEqual(p["wave_index"], row["wave_index"])
                self.assertEqual(p.get("wave_size"), 1)
                self.assertEqual(p["turn_id"], row["turn_id"])
        snapshot = next(self.home.glob("workspaces/*/run/lead.meta.json"))
        meta = json.loads(snapshot.read_text())
        meta.update(seq=rows[0]["turn_id"], wave=0, last_units=[])
        snapshot.write_text(json.dumps(meta))
        self.cli("resume", "lead")
        recovered = self.rows("lead")[0]["last_units"]
        self.assertEqual([(r["name"], r["status"], r["started"]) for r in recovered],
                         [("docs", "done", True), ("build", "error", True)])
        status = self.cli("status", "lead").stdout
        for label in ("成功", "失败", "two", "max", "用户选择"):
            self.assertIn(label, status)

    def test_cancelled_worker_is_counted_only_after_a_real_start(self):
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        reader_started = threading.Event()
        release = threading.Event()

        def respond(body):
            if len(self.api.requests) == 1:
                return answer(call("spawn_unit", {"units": [
                    {"task": "inspect", "name": "reader"}, {"task": "review", "name": "blocked"}]}))
            self.assertEqual(wire_user_prompts(body)[0], "inspect")
            reader_started.set()
            release.wait()
            return answer(text="late")

        self.api.respond = respond
        win = self.window("cancel", "--executor", "pair", "--executor-effort", "max")
        # Occupy the second worker's exact log path in this commander's workspace.
        sessions = next(self.home.glob("workspaces/*/sessions/cancel.jsonl")).parent
        # Match private_dir(0700) regardless of the developer or CI runner's umask.
        sub = sessions / "cancel.sub"
        sub.mkdir(mode=0o700)
        (sub / "wave-01-unit-2.jsonl").touch(mode=0o600)
        win.send("/swarm review")
        try:
            # Cancel on the real request. The other worker may finish its setup
            # failure on either side of cancellation, so check both reports below.
            self.assertTrue(reader_started.wait(6), "reader never reached the mock provider")
            self.assertEqual(len(self.api.requests), 2)
            self.rpc("cancel", "control", action="abort_tool")
            self.wait(lambda: not self.rpc("cancel")["active_units"])
        finally:
            release.set()
        unit, blocked = self.rpc("cancel")["last_units"]
        self.assertEqual(len(self.api.requests), 2)
        self.assertEqual([unit["name"], blocked["name"]], ["reader", "blocked"])
        self.assertTrue(blocked["summary"])
        self.assertEqual((unit["status"], unit.get("started")), ("interrupted", True))
        self.assertEqual(unit["route_source"], "user_executor")
        self.assertEqual((unit.get("wave_size"), blocked.get("wave_size")), (2, 2))
        self.assertEqual((blocked["status"], blocked["started"]), ("not_started", False))
        win.expect("计划 2", timeout=2)
        win.expect("two · max")
        win.expect("用户选择")
        win.expect("已分配  reader")
        win.expect("运行中  reader")
        win.expect("中断  reader")
        win.expect("本轮 · 计划 2 · 启动 1 · 成功 0 · 失败 0 · 中断 1 · 未启动 1")
        events = self.events("cancel")
        self.assertEqual([e["payload"]["name"] for e in events if e["type"] == "subagent_started"], ["reader"])
        self.assertCountEqual([(e["payload"]["status"], e["payload"]["started"]) for e in events
                               if e["type"] == "subagent_result"], [("interrupted", True), ("not_started", False)])

    def test_setup_failure_is_assigned_but_never_claimed_as_running(self):
        data = profiles(self.env["KILNCODE_BASE_URL"])
        self.config(data)

        def respond(body):
            if len(self.api.requests) == 1:
                # The worker reloads its configuration before accepting the assignment.
                data["profiles"]["fast"]["model"] = "changed"
                self.config(data)
                return answer(call("spawn_unit", {"task": "review", "name": "reader"}))
            return answer(text="dispatch checked")

        self.api.respond = respond
        win = self.window("setup")
        win.send("try")
        output = win.expect("dispatch checked")
        self.assertEqual(len(self.api.requests), 2)
        self.assertIn("已分配  reader", output)
        self.assertNotIn("运行中  reader", output)
        self.assertIn("未启动  reader", output)
        self.assertIn("本轮 · 计划 1 · 启动 0 · 成功 0 · 失败 0 · 中断 0 · 未启动 1", output)
        unit, = self.rpc("setup")["last_units"]
        self.assertEqual((unit["status"], unit["started"]), ("not_started", False))
        events = self.events("setup")
        self.assertFalse(any(e["type"] == "subagent_started" for e in events))
        result, = [e["payload"] for e in events if e["type"] == "subagent_result"]
        self.assertEqual((result["status"], result["started"], result["ok"]), ("not_started", False, False))

    def resume_at(self, boundary):
        members = [{"name": name, "task": name, "files": []} for name in ("one", "two")]
        self.sequence(answer(call("spawn_unit", {"units": members}, "dispatch")),
                      answer(text="first report"), answer(text="second report"), answer(text="done"))
        self.cli("--name", "lead", "swarm", "collect reports")
        log = next(self.home.glob("workspaces/*/sessions/lead.jsonl"))
        snapshot = log.parent.parent / "run/lead.meta.json"
        events = [json.loads(line) for line in log.read_text().splitlines()]
        reports = [e for e in events if e["type"] == "subagent_result"]
        committed = next(e for e in events if e["type"] == "tool_result")
        cut = {"missing": reports[0], "complete": reports[1], "committed": committed}[boundary]["seq"]
        log.write_text("".join(json.dumps(e) + "\n" for e in events[:cut]))
        meta = json.loads(snapshot.read_text())
        meta.update(seq=cut, status="tool_running", tool="spawn_unit", unfinished=True,
                    summary="", last_units=[])
        if boundary == "complete":
            # A stale snapshot may also predate wave assignment.
            meta.update(seq=next(e["seq"] for e in events if e["type"] == "tool_call"), wave=0)
        snapshot.write_text(json.dumps(meta))

        self.sequence(answer(text="reviewed"))
        self.cli("resume", "lead", code=1 if boundary == "missing" else 0)
        self.assertEqual(len(self.api.requests), 5)
        self.assertEqual(self.rows("lead")[0]["wave"], 1)
        body = self.api.requests[-1][2]
        self.assertNotIn("MUST call spawn_unit", wire_dev_texts(body)[-1])
        row, = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"]
        self.assertEqual(row["call_id"], "dispatch")
        report = json.loads(outputs(body)[0])
        self.assertEqual(report["wave"], "wave-01")
        if boundary == "missing":
            self.assertEqual(row["status"], "unknown")
            self.assertEqual(report["missing"], [reports[1]["payload"]["actor"]])
            self.assertEqual(report["reports"], [reports[0]["payload"]])
        else:
            self.assertEqual(row["status"], "ok")
            self.assertCountEqual(report["reports"], [r["payload"] for r in reports])
            if boundary == "committed":
                self.assertEqual(row, committed["payload"])

    def test_irrelevant_tools_cannot_verify_a_failed_wave(self):
        for name, arguments in (("blackboard_post", {"content": "update"}), ("corps_list", {})):
            with self.subTest(name=name):
                self.sequence(answer(call("spawn_unit", {"task": "work", "max_turns": 1}, "wave")),
                              answer(call("read_file", {"path": "."}, "work")),
                              answer(call(name, arguments, "unrelated")), answer(text="done"))
                res = self.cli("--name", name, "swarm", "inspect", code=1)
                self.assertIn("did not complete a successful wave", res.stderr)
                self.assertNotIn("has completed successfully", "\n".join(wire_dev_texts(self.api.requests[-1][2])))
                replies = [r["payload"] for r in self.events(name) if r["type"] == "assistant_output"]
                self.assertFalse(replies[-1]["final"])

    def test_wave_review_needs_a_file_or_check_output_not_a_directory_or_silent_command(self):
        (self.root / "listing").mkdir()
        cases = [("read_file", {"path": "."}, 1), ("read_file", {"path": "listing"}, 1),
                 ("shell", {"command": "true"}, 1),
                 ("shell", {"command": "test -d listing && echo verified"}, 0)]
        for index, (tool, arguments, expected) in enumerate(cases):
            with self.subTest(tool=tool, arguments=arguments):
                arguments["verify_wave"] = "wave-01"
                self.sequence(answer(call("spawn_unit", {"task": "work", "max_turns": 1}, "wave")),
                              answer(call("read_file", {"path": "."}, "work")),
                              answer(call(tool, arguments, "inspect")), answer(text="reviewed"))
                name = "review" + str(index)
                self.cli("--name", name, "swarm", "inspect", code=expected)
                outputs = [e["payload"] for e in self.events(name) if e["type"] == "assistant_output"]
                self.assertEqual(outputs[-1]["final"], expected == 0)

    def test_all_failed_wave_needs_a_successful_check_for_the_right_wave_on_resume(self):
        (self.root / "evidence").write_text("verified")
        for index, target in enumerate((None, "wave-02", "wave-01")):
            with self.subTest(target=target):
                name = f"allfailed{index}"
                args = {"path": "evidence"}
                if target:
                    args["verify_wave"] = target
                self.sequence(answer(call("spawn_unit", {"task": "work", "max_turns": 1}, "wave")),
                              answer(call("read_file", {"path": "."}, "work")),
                              *[(503, {"error": "retry"})] * 5,
                              answer(call("read_file", args, "inspect")), answer(text="reviewed"))
                self.cli("--name", name, "swarm", "inspect", code=3)
                self.cli("resume", name, code=0 if target == "wave-01" else 1)
                devs = wire_dev_texts(self.api.requests[-1][2])
                self.assertNotIn("has completed successfully", "\n".join(devs))
                if target == "wave-01":
                    self.assertIn("failed", devs[-1])

    def test_rebuild_latest_members_even_if_snapshot_already_saw_last_result(self):
        for completed in (1, 2):
            with self.subTest(completed=completed):
                name = f"lead{completed}"
                self.sequence(answer(call("spawn_unit", {"units": [{"task": "a"}, {"task": "b"}]}, "w")),
                              answer(text="first"), answer(text="second"), answer(text="done"))
                self.cli("--name", name, "swarm", "inspect")
                log = next(self.home.glob(f"workspaces/*/sessions/{name}.jsonl"))
                snapshot = log.parent.parent / f"run/{name}.meta.json"
                events = [json.loads(line) for line in log.read_text().splitlines()]
                reports = [e for e in events if e["type"] == "subagent_result"][:completed]
                cut = reports[-1]["seq"]
                log.write_text("".join(json.dumps(e) + "\n" for e in events[:cut]))
                meta = json.loads(snapshot.read_text())
                meta.update(seq=cut, status="tool_running", tool="spawn_unit", unfinished=True,
                            summary="", last_units=[], active_units=[])
                snapshot.write_text(json.dumps(meta))
                self.sequence(answer(text="reviewed"))
                self.cli("resume", name, code=1 if completed == 1 else 0)
                units = self.rows(name)[0]["last_units"]
                self.assertEqual(len(units), 2)
                self.assertCountEqual([u["actor"] for u in units if u["status"] == "done"],
                                      [r["payload"]["actor"] for r in reports])
                self.assertEqual(sum(u["status"] == "missing" for u in units), 2 - completed)

    def test_complete_reports_survive_interrupted_wave_commit(self):
        self.resume_at("complete")

    def test_partial_reports_name_missing_member_without_mandatory_redispatch(self):
        self.resume_at("missing")

    def test_committed_wave_is_not_rebuilt_twice(self):
        self.resume_at("committed")

    def check_progress(self, order, resume=False):
        replies = []
        for i, ok in enumerate(order):
            replies += [answer(call("spawn_unit", {"task": "try", "max_turns": 1}, f"w{i}")),
                        answer(text="finished") if ok else answer(call("read_file", {"path": "."}))]
        if resume:
            replies.extend([(503, {"error": "retry"})] * 5)
        self.sequence(*replies, answer(text="reviewed"))
        result = self.cli("--name", "lead", "swarm", "try both",
                          code=3 if resume else 0 if any(order) else 1)
        if resume:
            result = self.cli("resume", "lead")
        body = self.api.requests[-1][2]
        rows = [json.loads(out)["reports"][0] for out in outputs(body)]
        self.assertEqual([r["ok"] for r in rows], order)
        for row in rows:
            if not row["ok"]:
                self.assertIn("max_turns", row["summary"])
        if any(order):
            self.assertNotIn("MUST call spawn_unit", wire_dev_texts(body)[-1])
            self.assertIn("reviewed", result.stdout)
        else:
            self.assertIn("did not complete a successful wave", result.stderr)

    def test_late_failure_preserves_first_success(self):
        self.check_progress([True, False])

    def test_late_failure_preserves_first_success_on_resume(self):
        self.check_progress([True, False], resume=True)

    def test_early_failure_then_success(self):
        self.check_progress([False, True])

    def test_all_waves_failed(self):
        self.check_progress([False, False])

    def test_cancel_signals_all_daemons_and_shell_before_waiting(self):
        # A helper can finish its cleanup only once every peer has received TERM.
        # Serial shutdown would kill at least one of them before this barrier opens.
        helper = """import os, signal, sys, time
from pathlib import Path
name = Path(sys.argv[0]).parent.name if len(sys.argv) == 1 else "shell"
def stop(sig, frame):
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    Path("../" + name + ".term").touch()
    deadline = time.monotonic() + 3
    while not all(Path("../" + n + ".term").exists() for n in ("one", "two", "shell")):
        if time.monotonic() >= deadline:
            sys.exit(1)
        time.sleep(.01)
    Path("../" + name + ".done").touch()
    sys.exit(0)
signal.signal(signal.SIGTERM, stop)
Path("../" + name + ".pid").write_text(str(os.getpid()))
if name != "shell":
    req = json.loads(sys.stdin.readline())
    print(json.dumps({"jsonrpc":"2.0", "id":req["id"], "result":"ready"}), flush=True)
time.sleep(10)
"""
        for name in ("one", "two"):
            self.install(name, helper, mode="daemon", harness={"mutates_files": False})
        (self.base / "wait.py").write_text(helper)
        self.sequence(answer(call("spawn_unit", {"task": "run"})),
                      answer(call("one", {}, "a"), call("two", {}, "b"),
                             call("shell", {"command": "exec python3 ../wait.py shell"}, "c")))
        lead = self.window("lead")
        lead.send("run helpers")
        self.wait(lambda: (self.base / "shell.pid").exists(), timeout=12)
        self.rpc("lead", "control", action="abort_tool")
        self.wait(lambda: not self.rpc("lead")["active_units"], timeout=12)
        for name in ("one", "two", "shell"):
            self.assertTrue((self.base / (name + ".done")).exists(), name)
            with self.assertRaises(ProcessLookupError):
                os.kill(int((self.base / (name + ".pid")).read_text()), 0)

    def check_noisy(self, mode):
        self.install("noisy", """for line in sys.stdin:
    req = json.loads(line)
    print("x" * 20000, file=sys.stderr, flush=True)
    result = {"pid":os.getpid()}
    if "jsonrpc" in req:
        result = {"jsonrpc":"2.0", "id":req["id"], "result":result}
    print(json.dumps(result), flush=True)""", mode=mode, harness={"mutates_files": False})
        self.sequence(answer(call("noisy", {}, "a"), call("noisy", {}, "b")), answer(text="done"))
        self.cli("run", "--name", "lead", "run noisy plugin")
        rows = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"]
        self.assertEqual([row["status"] for row in rows], ["ok", "ok"])
        first, second = [json.loads(row["content"]) for row in rows]
        self.assertTrue(all(row["stderr_truncated"] for row in rows))
        if mode == "daemon":
            self.assertEqual(first["pid"], second["pid"])

    def test_oneshot_diagnostic_truncation_preserves_json(self):
        self.check_noisy("oneshot")

    def test_daemon_diagnostic_truncation_preserves_pid(self):
        self.check_noisy("daemon")

    def test_oversized_protocol_reply_is_still_an_error(self):
        self.install("large", 'print(json.dumps("x" * (1024 * 1024)))',
                     harness={"mutates_files": False})
        self.sequence(answer(call("large", {})), answer(text="done"))
        lead = self.window("lead")
        lead.send("oversized")
        lead.expect("done")
        row, = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"]
        self.assertEqual(row["status"], "error")
        self.assertIn("too large", row["content"])

    def check_plugin_risk(self, retry=None):
        self.install("build_report", """data = json.load(sys.stdin)
if not os.path.exists("../attempt"):
    open("../attempt", "w").close()
    sys.exit(2)
print(json.dumps("done"))""", harness={"mutates_files": False})
        followup = [answer(call("build_report", retry, "retry"))] if retry is not None else []
        self.sequence(answer(call("spawn_unit", {"task": "build report"})),
                      answer(call("build_report", {}, "first")), *followup,
                      answer(text="worker stopped"), answer(text="reviewed"))
        ok = retry == {}
        self.cli("--name", "lead", "swarm", "delegate", code=0 if ok else 1)
        report = json.loads(outputs(self.api.requests[-1][2])[0])["reports"][0]
        self.assertEqual(report["ok"], ok)
        if ok:
            self.assertEqual(report["risks"], [])
        else:
            self.assertTrue(report["process_ok"])
            self.assertIn("build_report", str(report["risks"]))
            self.assertIn("first", str(report["risks"]))

    def test_unresolved_plugin_failure_is_a_failed_wave(self):
        self.check_plugin_risk()

    def test_retry_same_plugin_invocation_clears_risk(self):
        self.check_plugin_risk({})

    def test_different_plugin_arguments_do_not_clear_risk(self):
        self.check_plugin_risk({"different": True})

    def test_failed_exploratory_read_does_not_fail_wave(self):
        self.sequence(answer(call("spawn_unit", {"task": "check existence"})),
                      answer(call("read_file", {"path": "absent"})), answer(text="missing"),
                      answer(text="reviewed"))
        self.cli("--name", "lead", "swarm", "check existence")
        report = json.loads(outputs(self.api.requests[-1][2])[0])["reports"][0]
        self.assertTrue(report["ok"])
        self.assertEqual(report["risks"], [])

    def test_partial_wave_can_finish_after_verification_tool(self):
        members = [{"name": name, "task": name, "files": []} for name in ("one", "two")]
        self.sequence(answer(call("spawn_unit", {"units": members}, "dispatch")),
                      answer(text="first report"), answer(text="second report"), answer(text="done"))
        self.cli("--name", "lead", "swarm", "collect reports")
        log = next(self.home.glob("workspaces/*/sessions/lead.jsonl"))
        snapshot = log.parent.parent / "run/lead.meta.json"
        events = [json.loads(line) for line in log.read_text().splitlines()]
        reports = [e for e in events if e["type"] == "subagent_result"]
        cut = reports[0]["seq"]
        log.write_text("".join(json.dumps(e) + "\n" for e in events[:cut]))
        meta = json.loads(snapshot.read_text())
        meta.update(seq=cut, status="tool_running", tool="spawn_unit", unfinished=True,
                    summary="", last_units=[])
        snapshot.write_text(json.dumps(meta))
        (self.root / "checked.txt").write_text("ok\n")
        self.sequence(answer(call("read_file", {"path": "checked.txt"}, "verify")),
                      answer(text="verified side effects"))
        res = self.cli("resume", "lead", code=0)
        self.assertIn("verified side effects", res.stdout)

    def test_distinct_shell_failure_not_cleared_by_unrelated_shell(self):
        self.sequence(answer(call("spawn_unit", {"task": "build and check"})),
                      answer(call("shell", {"command": "exit 2"}, "fail_cmd")),
                      answer(call("shell", {"command": "echo unrelated"}, "ok_cmd")),
                      answer(text="worker done"), answer(text="reviewed"))
        self.cli("--name", "lead", "swarm", "delegate", code=1)
        report = json.loads(outputs(self.api.requests[-1][2])[0])["reports"][0]
        self.assertFalse(report["ok"])
        worker = self.events(report["actor"])[-1]
        self.assertEqual(worker["type"], "subagent_result")
        self.assertEqual(report["risks"], worker["payload"]["risks"])
        self.assertTrue(any("fail_cmd" in r for r in report["risks"]))

    def test_daemon_ignores_notification_and_handles_large_request(self):
        self.install("chatty", """for line in sys.stdin:
    req = json.loads(line)
    print(json.dumps({"jsonrpc":"2.0", "method":"progress", "params":{"pct":50}}), flush=True)
    print(json.dumps({"jsonrpc":"2.0", "id":req["id"], "result":{"len":len(req["params"]["blob"])}}), flush=True)""",
                     mode="daemon", harness={"mutates_files": False})
        blob = "x" * 70000
        self.sequence(answer(call("chatty", {"blob": blob}, "c1")),
                      answer(call("chatty", {"blob": "small"}, "c2")),
                      answer(text="done"))
        self.cli("run", "--name", "lead", "run chatty")
        rows = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"]
        self.assertEqual([r["status"] for r in rows], ["ok", "ok"])
        self.assertEqual(json.loads(rows[0]["content"])["len"], 70000)
        self.assertEqual(json.loads(rows[1]["content"])["len"], 5)

    def _build_worker_interposer(self):
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no C compiler available for IPC interposer test")
        src = Path(self.base) / "interpose.c"
        ext = ".dylib" if sys.platform == "darwin" else ".so"
        lib = Path(self.base) / ("libinterpose" + ext)
        src.write_text(r"""#define _GNU_SOURCE
#include <fcntl.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef __APPLE__
#include <dlfcn.h>
#endif

static char **filter_envp(char *const envp[]) {
    if (!envp) return NULL;
    size_t count = 0;
    while (envp[count]) ++count;
    char **out = (char **)malloc((count + 1) * sizeof(char *));
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < count; ++i) {
        if (strncmp(envp[i], "LD_PRELOAD=", 11) == 0 ||
            strncmp(envp[i], "DYLD_INSERT_LIBRARIES=", 22) == 0)
            continue;
        out[j++] = envp[i];
    }
    out[j] = NULL;
    return out;
}

static int spawn_impl(
    int (*real_fn)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                   const posix_spawnattr_t *, char *const[], char *const[]),
    pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa,
    const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
    const char *script = getenv("KILN_TEST_ROGUE_SCRIPT");
    const char *marker = getenv("KILN_TEST_ROGUE_MARKER");
    if (script && marker && argv && argv[1] &&
        strcmp(argv[1], "--internal-worker-fd") == 0 && argv[2]) {
        char **clean_env = filter_envp(envp);
        char *const *use_env = clean_env ? clean_env : envp;
        int rc;
        int mfd = open(marker, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (mfd >= 0) {
            close(mfd);
            const char *py = getenv("KILN_TEST_PYTHON");
            if (!py || !*py) py = "/usr/bin/python3";
            char *new_argv[] = {(char *)py, (char *)script, argv[2], NULL};
            rc = real_fn(pid, py, fa, attr, new_argv, use_env);
        } else {
            rc = real_fn(pid, path, fa, attr, argv, use_env);
        }
        free(clean_env);
        return rc;
    }
    return real_fn(pid, path, fa, attr, argv, envp);
}

#ifdef __APPLE__
static int my_posix_spawn(pid_t *pid, const char *path,
                          const posix_spawn_file_actions_t *fa,
                          const posix_spawnattr_t *attr,
                          char *const argv[], char *const envp[]) {
    return spawn_impl(posix_spawn, pid, path, fa, attr, argv, envp);
}
__attribute__((used))
static const struct {
    const void *replacement;
    const void *replacee;
} interposers[] __attribute__((section("__DATA,__interpose"))) = {
    {(const void *)my_posix_spawn, (const void *)posix_spawn},
};
#else
int posix_spawn(pid_t *pid, const char *path,
                const posix_spawn_file_actions_t *fa,
                const posix_spawnattr_t *attr,
                char *const argv[], char *const envp[]) {
    typedef int (*fn_t)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                        const posix_spawnattr_t *, char *const[], char *const[]);
    fn_t real_fn = (fn_t)dlsym(RTLD_NEXT, "posix_spawn");
    return spawn_impl(real_fn, pid, path, fa, attr, argv, envp);
}
#endif
""")
        cmd = [cc, "-shared", "-fPIC", "-O2", str(src), "-o", str(lib)]
        if sys.platform != "darwin":
            cmd.append("-ldl")
        subprocess.run(cmd, check=True, capture_output=True)
        return lib

    def _run_with_rogue_worker(self, name, rogue_body, extra_env=None, expect_rogue_ok=False):
        lib = self._build_worker_interposer()
        script = Path(self.base) / (name + "_rogue.py")
        marker = Path(self.base) / (name + "_marker")
        script.write_text(
            "import json, os, sys, time\n"
            "fd = int(sys.argv[1])\n"
            "f = os.fdopen(fd, 'r+b', buffering=0)\n"
            "buf = b''\n"
            "while b'\\n' not in buf:\n"
            "    chunk = os.read(fd, 65536)\n"
            "    if not chunk:\n"
            "        sys.exit(2)\n"
            "    buf += chunk\n"
            "boot = json.loads(buf.split(b'\\n', 1)[0])\n"
            "actor = boot['unit']['actor']\n"
            "def send_raw(data):\n"
            "    os.write(fd, data)\n"
            "def send(obj):\n"
            "    os.write(fd, (json.dumps(obj) + '\\n').encode())\n"
            + rogue_body + "\n"
        )
        saved_env = dict(self.env)
        try:
            if sys.platform == "darwin":
                self.env["DYLD_INSERT_LIBRARIES"] = str(lib)
            else:
                asan_path = None
                try:
                    ldd_out = subprocess.check_output(
                        ["ldd", BIN], text=True, stderr=subprocess.DEVNULL
                    )
                    m = re.search(r"=>\s*(\S*libasan\.so\S*)", ldd_out)
                    if m:
                        asan_path = m.group(1)
                except Exception:
                    pass
                self.env["LD_PRELOAD"] = f"{asan_path}:{lib}" if asan_path else str(lib)
            self.env["KILN_TEST_ROGUE_SCRIPT"] = str(script)
            self.env["KILN_TEST_ROGUE_MARKER"] = str(marker)
            self.env["KILN_TEST_PYTHON"] = sys.executable
            if extra_env:
                self.env.update(extra_env)

            def respond(body):
                prompt = wire_user_prompts(body)[0]
                out = outputs(body)
                if prompt == "run " + name:
                    if not out:
                        return answer(call("spawn_unit", {"units": [
                            {"name": "rogue", "task": "rogue"},
                            {"name": "healthy", "task": "healthy", "files": [name + ".txt"]},
                        ]}))
                    return answer(text="done " + name)
                if not out:
                    return answer(call("edit_file", {"path": name + ".txt", "new_str": "safe"}))
                return answer(text="healthy ok")

            self.api.respond = respond
            res = self.cli("run", "--name", name, "run " + name)
            self.assertIn("done " + name, res.stdout)
            self.assertTrue(marker.exists(), "interposer did not intercept rogue worker")
            row, = [e["payload"] for e in self.events(name) if e["type"] == "tool_result"]
            reports = {r["name"]: r for r in json.loads(row["content"])["reports"]}
            self.assertEqual(reports["rogue"]["actor"], f"{name}/wave-01/unit-1")
            self.assertEqual(reports["rogue"]["ok"], expect_rogue_ok)
            self.assertTrue(reports["healthy"]["ok"])
            self.assertEqual((self.root / (name + ".txt")).read_text(), "safe")
            return reports
        finally:
            self.env = saved_env

    def test_forged_group_open_rejected_and_cannot_signal_foreign_pgid(self):
        # Negative test for F-01: pid=1 and a live foreign PGID must be rejected
        # and must never signal external processes.
        bystander = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(30)"],
            start_new_session=True,
        )
        self.addCleanup(lambda: (bystander.terminate(), bystander.wait(timeout=3))
                        if bystander.poll() is None else None)
        self.assertIsNone(bystander.poll())

        rep1 = self._run_with_rogue_worker(
            "fg_init",
            "send({'type': 'group_open', 'pid': 1})\n"
            "time.sleep(5)\n",
        )
        self.assertIn("process group", rep1["rogue"]["summary"])

        rep2 = self._run_with_rogue_worker(
            "fg_foreign",
            f"send({{'type': 'group_open', 'pid': {bystander.pid}}})\n"
            "time.sleep(5)\n",
        )
        self.assertIn("process group", rep2["rogue"]["summary"])
        time.sleep(0.2)
        self.assertIsNone(bystander.poll(), "foreign PGID process was unexpectedly signalled!")

        # Overflowing >32-bit integer PID must not wrap into a valid pid_t.
        rep3 = self._run_with_rogue_worker(
            "fg_wrap",
            "send({'type': 'group_open', 'pid': (1 << 32) + 42})\n"
            "time.sleep(5)\n",
        )
        self.assertIn("process group", rep3["rogue"]["summary"])

        # Positive regression: a fast-exiting legitimate child that is briefly a zombie
        # when commander processes group_open must NOT cancel an innocent worker.
        rep_zomb = self._run_with_rogue_worker(
            "fg_zombie",
            "import subprocess\n"
            "p = subprocess.Popen([sys.executable, '-c', 'pass'], start_new_session=True)\n"
            "# Wait until child exits into zombie state without reaping it via p.wait().\n"
            "time.sleep(0.15)\n"
            "send({'type': 'group_open', 'pid': p.pid})\n"
            "time.sleep(0.15)\n"
            "p.wait()\n"
            "send({'type': 'group_closed', 'pid': p.pid})\n"
            "send({'type': 'subagent_result', 'payload': "
            "{'actor': actor, 'ok': True, 'summary': 'zombie child ok', 'changes': [], 'risks': []}})\n",
            expect_rogue_ok=True,
        )
        self.assertEqual(rep_zomb["rogue"]["summary"], "zombie child ok")

    def test_malformed_worker_frames_isolated_and_blank_lines_preserved(self):
        # Negative tests for F-17 and read_frame():
        # 1. Spoofed approval_requested actor is rejected and isolates only the rogue worker.
        rep_apr = self._run_with_rogue_worker(
            "bad_apr",
            "send({'type': 'approval_requested', 'payload': {"
            "'approval_id': 'apr_spoof1', 'actor': 'bad_apr/wave-01/unit-2', "
            "'corps_id': 'bad_apr', 'tool_name': 'shell', 'arguments': {}, 'audit_reason': 'x'}})\n"
            "time.sleep(5)\n",
        )
        self.assertIn("invalid executor frame", rep_apr["rogue"]["summary"])
        self.assertEqual(self.rows("bad_apr")[0]["pending_approvals"], [])

        # 2. Spoofed subagent_result actor is rejected; report actor is still forced to real actor.
        rep_res = self._run_with_rogue_worker(
            "bad_res",
            "send({'type': 'subagent_result', 'payload': {"
            "'actor': 'spoofed/actor', 'ok': True, 'summary': 'fake'}})\n",
        )
        self.assertEqual(rep_res["rogue"]["actor"], "bad_res/wave-01/unit-1")
        self.assertIn("invalid executor frame", rep_res["rogue"]["summary"])

        # 3. Duplicate subagent_result frame is rejected.
        rep_dup = self._run_with_rogue_worker(
            "dup_res",
            "frame = {'type': 'subagent_result', 'payload': {'actor': actor, 'ok': True, 'summary': 'one'}}\n"
            "send(frame)\n"
            "send(frame)\n",
        )
        self.assertIn("invalid executor frame", rep_dup["rogue"]["summary"])

        # 4. Oversized (> 4 MiB) frame triggers immediate cancel of only the rogue worker.
        rep_big = self._run_with_rogue_worker(
            "big_frm",
            "chunk = b'a' * 65536\n"
            "try:\n"
            "    for _ in range(70):\n"
            "        send_raw(chunk)\n"
            "    send_raw(b'\\n')\n"
            "    time.sleep(5)\n"
            "except OSError:\n"
            "    pass\n",
        )
        self.assertIn("too large", rep_big["rogue"]["summary"])

        # 5. Stray blank lines before a valid subagent_result never drop the report.
        rep_blank = self._run_with_rogue_worker(
            "blank_ok",
            "send_raw(b'\\n\\n')\n"
            "send({'type': 'subagent_result', 'payload': "
            "{'actor': actor, 'ok': True, 'summary': 'survived blanks', 'changes': [], 'risks': []}})\n",
            expect_rogue_ok=True,
        )
        self.assertEqual(rep_blank["rogue"]["summary"], "survived blanks")

    def test_repair_guards_tampered_units_and_bounds_32_unit_wave_report(self):
        # F-16: Tampered JSONL (malformed actor, non-array units, >32 units) repairs safely,
        # and stage-3 overflow on a 32-unit wave stays strictly <= 24 KiB.
        self.sequence(answer(call("spawn_unit", {"task": "inspect"}, "wcall")),
                      answer(text="u1 done"), answer(text="done"))
        self.cli("--name", "lead", "swarm", "seed")
        log = next(self.home.glob("workspaces/*/sessions/lead.jsonl"))
        snapshot = log.parent.parent / "run/lead.meta.json"
        base_events = [json.loads(line) for line in log.read_text().splitlines()]
        call_idx = next(i for i, e in enumerate(base_events) if e["type"] == "tool_call")
        spawn_idx = next(i for i, e in enumerate(base_events) if e["type"] == "subagent_spawn")
        res_idx = next(i for i, e in enumerate(base_events) if e["type"] == "subagent_result")
        meta_tpl = json.loads(snapshot.read_text())

        def run_tampered(name_tag, mutated_events):
            for idx, ev in enumerate(mutated_events, 1):
                ev["seq"] = idx
                ev["parent_seq"] = idx - 1
            log.write_text("".join(json.dumps(e) + "\n" for e in mutated_events))
            meta = dict(meta_tpl, seq=len(mutated_events), status="tool_running",
                        tool="spawn_unit", unfinished=True, summary="", last_units=[])
            snapshot.write_text(json.dumps(meta))
            self.sequence(answer(text="repaired " + name_tag))
            self.cli("resume", "lead", code=1)
            return [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"][-1]

        # 1. Malformed subagent_spawn actor without '/' must not crash repair().
        evs1 = json.loads(json.dumps(base_events[:spawn_idx + 1]))
        evs1[spawn_idx]["payload"]["actor"] = "malformed_no_slash"
        r1 = run_tampered("noslash", evs1)
        self.assertEqual(r1["status"], "unknown")

        # 2. Non-array units must not throw type_error; falls back to count=1.
        evs2 = json.loads(json.dumps(base_events[:spawn_idx + 1]))
        evs2[call_idx]["payload"]["arguments"] = {"units": "bad-string"}
        r2 = run_tampered("badunits", evs2)
        self.assertEqual(len(json.loads(r2["content"])["missing"]), 1)

        # 3. >32 units is capped to 32 missing entries.
        evs3 = json.loads(json.dumps(base_events[:spawn_idx + 1]))
        evs3[call_idx]["payload"]["arguments"] = {"units": [{"task": "x"} for _ in range(100)]}
        r3 = run_tampered("cap32", evs3)
        self.assertEqual(len(json.loads(r3["content"])["missing"]), 32)

        # 4. 32 units with heavy JSON-escaped summaries stay strictly <= 24 KiB output_limit.
        evs4 = json.loads(json.dumps(base_events[:spawn_idx + 1]))
        evs4[call_idx]["payload"]["arguments"] = {"units": [{"task": f"t{i}"} for i in range(32)]}
        res_tpl = base_events[res_idx]
        for i in range(1, 33):
            ev = json.loads(json.dumps(res_tpl))
            ev["payload"]["actor"] = f"lead/wave-01/unit-{i}"
            ev["payload"]["name"] = f"unit-{i:02d}-" + ("n" * 40)
            ev["payload"]["summary"] = "\x01" * 120
            ev["payload"]["ok"] = True
            evs4.append(ev)
        for idx, ev in enumerate(evs4, 1):
            ev["seq"] = idx
            ev["parent_seq"] = idx - 1
        log.write_text("".join(json.dumps(e) + "\n" for e in evs4))
        meta = dict(meta_tpl, seq=len(evs4), status="tool_running",
                    tool="spawn_unit", unfinished=True, summary="", last_units=[])
        snapshot.write_text(json.dumps(meta))
        self.sequence(answer(text="repaired big32"))
        self.cli("resume", "lead")
        r4 = [e["payload"] for e in self.events("lead") if e["type"] == "tool_result"][-1]
        self.assertLessEqual(len(r4["content"].encode("utf-8")), 24 * 1024)
        parsed = json.loads(r4["content"])
        self.assertTrue(parsed.get("compact"))

    def test_stalled_worker_channel_unblocks_on_cancel_and_timeout(self):
        # F-15: Worker frame/group writes use write_all_bounded() and never hang forever on
        # a stalled nonblocking commander channel.
        import signal as sig_mod
        import socket as sock_mod
        self.cli("run", "--name", "seed", "init")
        space = next(p for p in self.home.glob("workspaces/*") if p.is_dir())
        sub_dir = space / "sessions" / "seed.sub"
        sub_dir.mkdir(mode=0o700, exist_ok=True)
        wave_dir = space / "run" / "seed.wave-01"
        wave_dir.mkdir(mode=0o700, exist_ok=True)

        def spawn_stalled(interrupt_after):
            parent_sock, child_sock = sock_mod.socketpair(sock_mod.AF_UNIX, sock_mod.SOCK_STREAM)
            self.addCleanup(parent_sock.close)
            self.addCleanup(child_sock.close)
            try:
                parent_sock.setsockopt(sock_mod.SOL_SOCKET, sock_mod.SO_RCVBUF, 4096)
                child_sock.setsockopt(sock_mod.SOL_SOCKET, sock_mod.SO_SNDBUF, 4096)
            except OSError:
                pass
            child_sock.setblocking(False)
            chunk = b"x" * 4096
            while True:
                try:
                    child_sock.send(chunk)
                except BlockingIOError:
                    break
            child_sock.setblocking(True)

            # Boot payload triggers worker catch-block write_all_bounded(fd, ..., 2000, true).
            boot = {"id": "seed", "unit": {"actor": "seed/wave-01/unit-1"}}
            parent_sock.sendall((json.dumps(boot) + "\n").encode())
            os.set_inheritable(child_sock.fileno(), True)
            t0 = time.monotonic()
            proc = subprocess.Popen(
                [BIN, "--internal-worker-fd", str(child_sock.fileno())],
                cwd=self.root, env=self.env, pass_fds=(child_sock.fileno(),),
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            try:
                if interrupt_after is not None:
                    time.sleep(interrupt_after)
                    proc.send_signal(sig_mod.SIGINT)
                proc.wait(timeout=6)
                return time.monotonic() - t0
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=3)

        # 1. SIGINT interrupts write_all_bounded(cancellable=true) promptly instead of hanging.
        self.assertLess(spawn_stalled(interrupt_after=0.2), 1.5)
        # 2. Without SIGINT, write_all_bounded times out at ~2s instead of looping forever.
        elapsed_timeout = spawn_stalled(interrupt_after=None)
        self.assertGreaterEqual(elapsed_timeout, 1.5)
        self.assertLess(elapsed_timeout, 5.0)

    def test_worker_status_allowlist_changes_cap_and_corrupt_leader_inbox(self):
        # F-22: invalid unit_state status is rejected and isolates only the rogue worker.
        rep_st = self._run_with_rogue_worker(
            "bad_st",
            "send({'type': 'unit_state', 'actor': actor, 'status': 'done', 'context_tokens': 1})\n"
            "time.sleep(5)\n",
        )
        self.assertIn("invalid executor frame", rep_st["rogue"]["summary"])

        # F-22: duplicate/excessive file_mutation frames are deduplicated & capped at 200.
        rep_cap = self._run_with_rogue_worker(
            "cap_mut",
            "send({'type': 'unit_state', 'actor': actor, 'status': 'tool_running', 'context_tokens': 10, "
            "'tool': 't' * 200, 'path': 'p' * 500})\n"
            "for i in range(230):\n"
            "    send({'type': 'file_mutation', 'payload': {'path': f'f{i:03d}.txt'}})\n"
            "    send({'type': 'file_mutation', 'payload': {'path': 'f000.txt'}})\n"
            "send({'type': 'subagent_result', 'payload': "
            "{'actor': actor, 'ok': True, 'summary': 'capped ok', 'risks': []}})\n",
            expect_rogue_ok=True,
        )
        self.assertEqual(len(rep_cap["rogue"]["changes"]), 200)
        self.assertEqual(len(set(rep_cap["rogue"]["changes"])), 200)

        # F-23: corrupted leader.inbox.jsonl does not abort a completed wave or leak wave dir.
        rep_inbox = self._run_with_rogue_worker(
            "bad_inbox",
            "from pathlib import Path\n"
            "Path(boot['unit']['dir'], 'leader.inbox.jsonl').write_text('{not-json\\n')\n"
            "send({'type': 'subagent_result', 'payload': "
            "{'actor': actor, 'ok': True, 'summary': 'inbox survived', 'changes': [], 'risks': []}})\n",
            expect_rogue_ok=True,
        )
        self.assertEqual(rep_inbox["rogue"]["summary"], "inbox survived")
        row, = [e["payload"] for e in self.events("bad_inbox") if e["type"] == "tool_result"]
        wave_out = json.loads(row["content"])
        self.assertGreaterEqual(wave_out.get("messages_omitted", 0), 1)
        self.assertFalse(list((self.home / "workspaces").rglob("bad_inbox.wave-*")))

    def test_cancelled_worker_during_approval_appends_approval_resolved(self):
        # F-53: cancelling a worker blocked in ApprovalBroker::wait_for_decision() must
        # best-effort append approval_resolved to the worker's sub-log.
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        win = self.window("wcancel", "--mode", "auto")
        self.sequence(
            answer(call("spawn_unit", {"name": "apr-unit", "task": "run guarded shell"})),
            answer(text='{"decision":"allow","reason":"spawn ok"}'),
            answer(call("shell", {"command": "echo should-not-run"})),
            answer(text='{"decision":"reject","reason":"need operator"}'),
        )
        win.send("/swarm run guarded")
        pending = self.wait(
            lambda: next(
                (p for p in self.rpc("wcancel")["pending_approvals"] if p["actor"] == "wcancel/wave-01/unit-1"),
                None,
            ),
            timeout=8,
        )
        aid = pending["approval_id"]
        self.rpc("wcancel", "control", action="abort_tool")
        self.wait(lambda: not self.rpc("wcancel")["active_units"], timeout=8)
        win.expect("wcancel ›")
        win.exit()

        sub_log = next(self.home.glob("workspaces/*/sessions/wcancel.sub/wave-01-unit-1.jsonl"))
        sub_events = [json.loads(line) for line in sub_log.read_text().splitlines() if line.strip()]
        reqs = [e["payload"] for e in sub_events if e["type"] == "approval_requested"]
        resolved = [e["payload"] for e in sub_events if e["type"] == "approval_resolved"]
        self.assertEqual(len(reqs), 1)
        self.assertEqual(reqs[0]["approval_id"], aid)
        self.assertEqual(len(resolved), 1)
        self.assertEqual(resolved[0]["approval_id"], aid)
        self.assertEqual(resolved[0]["decision"], "reject")
        self.assertEqual(resolved[0]["note"], "cancelled")


if __name__ == "__main__":
    unittest.main()
