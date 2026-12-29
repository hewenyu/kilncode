"""Optional end-to-end Chromium run. The PTYs, sockets and HTTP service are real."""
import json
import os
from pathlib import Path
import subprocess
import threading
import time
import unittest
import urllib.parse

from support import BIN, CLI, mock_routes, anthropic, answer, call, outputs, profiles


class Dashboard(CLI):
    def start_web(self, cwd=None, home=None):
        run_cwd = cwd or self.root
        run_home = home or self.home
        args = [BIN, "ui"] if run_cwd == self.root and run_home == self.home else [BIN, "-C", str(self.root), "ui"]
        self.web = subprocess.Popen(args, cwd=run_cwd,
                                    env={**self.env, "KILNCODE_HOME": str(run_home)}, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(self.stop_web, self.web)
        self.web.stdout.readline()
        url = urllib.parse.urlsplit(self.web.stdout.readline().strip())
        self.assertEqual(url.hostname, "127.0.0.1")
        self.address, self.token = url.netloc, url.fragment
        self.assertGreaterEqual(len(self.token), 32)

    def stop_web(self, proc):
        if proc.poll() is None:
            proc.terminate()
        proc.communicate(timeout=6)

    def test_visual_controls(self):
        lab = self.base / "release-kit"
        lab.mkdir()
        profile = profiles(self.env["KILNCODE_BASE_URL"])
        profile["profiles"].update(mock_routes(self.env["KILNCODE_BASE_URL"])["profiles"])
        profile["roles"]["commander"]["candidates"].insert(0, "flash")
        profile["roles"]["executor"]["candidates"].insert(0, "flash-messages")
        self.config(profile)
        self.start_web(self.root, self.home)
        self.cli("run", "--name", "red-hawk", "整理发布说明", cwd=lab)
        self.cli("run", "--name", "quiet-owl", "检查测试覆盖率", cwd=lab)
        self.window("cd-gate", root=self.base / "delivery")
        self.window("ci-runner", root=self.base / "integration")
        self.window("review", "--mode", "auto", root=lab)
        w = self.window("iron-fox", "--commander", "flash", "--executor", "flash-messages", root=lab)
        w.send("/claim src/*")
        w.expect("防区变更")
        w.send("/post 单元测试与发布清单需同时通过。")
        w.expect("已发送到战情板")
        workers = [{"name": name, "task": task, "files": [name + ".txt"]}
                   for name, task in zip(["builder", "tester", "writer"], ["构建命令行程序", "检查回归用例", "更新开发文档"])]
        ready = threading.Barrier(4)
        release = threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            model = body["model"]
            if "messages" in body:
                ready.wait(20)
                release.wait(50)
                return anthropic(text="已完成检查")
            out = outputs(body)
            if model == "auditor":
                return answer(text='{"decision":"reject","reason":"需要确认这条协作指令的影响范围。"}')
            if model == "two":
                return answer(text="已收到任务")
            if any("spawn_unit" == x.get("name") for x in body["input"]):
                return answer(text="全部检查通过")
            if any("并行检查" in str(x.get("content", "")) for x in body["input"]):
                return answer(call("spawn_unit", {"units": workers}, "wave"))
            if not out:
                return answer(call("edit_file", {"path": "src/version.txt", "new_str": "1.0.0"}))
            return answer(text="已将版本号更新到 1.0.0。接下来可以并行检查构建、回归测试与发布文档。")

        self.api.respond = respond
        w.send("更新项目版本号，并检查发布前的准备工作。")
        w.expect("已将版本号更新")
        w.expect("iron-fox ›")
        w.send("/swarm 并行检查构建、回归测试与发布文档，汇总需要修复的问题。")
        ready.wait(8)
        env = {**os.environ, "DASHBOARD_URL": "http://" + self.address + "/#" + self.token}
        try:
            p = subprocess.run(["node", Path(__file__).with_suffix(".cjs")], env=env, text=True,
                               capture_output=True, timeout=45)
            self.assertEqual(p.returncode, 0, (p.stdout + p.stderr).replace(self.token, "[redacted]"))
        finally:
            release.set()
            if self.rows("red-hawk")[0]["online"]:
                self.rpc("red-hawk", "control", action="shutdown")
        w.expect("全部检查通过", 10)

    def test_readonly_global_overview(self):
        repo_coexist = self.base / "release-kit"
        repo_delivery = self.base / "delivery"
        repo_swarms = self.base / "swarm-lab"
        for d in (repo_coexist, repo_delivery, repo_swarms):
            d.mkdir(exist_ok=True)

        profile = profiles(self.env["KILNCODE_BASE_URL"])
        profile["profiles"].update(mock_routes(self.env["KILNCODE_BASE_URL"])["profiles"])
        profile["roles"]["commander"]["candidates"].insert(0, "flash")
        profile["roles"]["executor"]["candidates"].insert(0, "flash-messages")
        self.config(profile)

        # Offline historical corps for active-only filter coverage.
        self.cli("run", "-C", str(repo_delivery), "--name", "quiet-owl", "检查测试覆盖率")

        # Stopped swarm board with 1 ok worker + 1 failed worker preserving failure reason/risks.
        stopped_board = json.loads(
            self.cli("board", "open", "--repo", str(repo_swarms), "--name", "slate-moth",
                     "--task", "并行修复协议边界并核对回归", "--json").stdout
        )

        def swarm_respond(body):
            out = outputs(body)
            text = json.dumps(body, ensure_ascii=False)
            if "cas-checker" in text:
                if not out:
                    return answer(call("shell", {"command": "echo 'cas conflict detected' >&2; exit 2"}))
                return answer(text="写入版本文件触发冲突，已保留现场")
            if not out:
                return answer(call("edit_file", {"path": "retry.txt", "new_str": "ok\n"}))
            return answer(text="已对齐重试策略并补充测试")

        self.api.respond = swarm_respond
        self.cli(
            "board", "dispatch", stopped_board["session_id"], "--controller", "codex-cli",
            "--units-json", json.dumps([
                {"name": "retry-fixer", "task": "对齐 HTTP 重试退避策略", "files": ["retry.txt"]},
                {"name": "cas-checker", "task": "检查并发写冲突保护"},
            ]),
            "--json", code=4,
        )

        # Closed swarm board in repo_coexist (regression: inactive board must NOT show 同仓共存) + open board in repo_swarms.
        closed_board = json.loads(
            self.cli("board", "open", "--repo", str(repo_coexist), "--name", "archived-hive",
                     "--task", "历史已归档任务", "--json").stdout
        )
        self.cli("board", "close", closed_board["session_id"], "--json")
        self.cli("board", "open", "--repo", str(repo_swarms), "--name", "cedar-lynx",
                 "--mode", "auto", "--task", "待总指挥官接管的多仓迁移", "--json")

        # Active running (taken-over) swarm board in repo_coexist (coexisting with iron-fox!).
        coexist_board = json.loads(
            self.cli("board", "open", "--repo", str(repo_coexist), "--name", "amber-kite",
                     "--task", "同仓并发执行短平快测试修复", "--json").stdout
        )
        self.cli("board", "takeover", coexist_board["session_id"],
                 "--controller", "claude-code", "--json")

        # Online multi-corps: review (--mode auto, awaiting approval) + iron-fox (active wave in repo_coexist).
        w_review = self.window("review", "--mode", "auto", root=repo_delivery)
        w_fox = self.window("iron-fox", "--commander", "flash", "--executor", "flash-messages",
                            root=repo_coexist)
        w_fox.send("/claim src/*")
        w_fox.expect("防区变更")

        workers = [
            {"name": "builder", "task": "构建命令行程序", "files": ["builder.txt"]},
            {"name": "tester", "task": "核对回归测试集", "files": ["tester.txt"]},
        ]
        ready = threading.Barrier(3)
        release = threading.Event()
        self.addCleanup(release.set)

        def live_respond(body):
            model = body["model"]
            if "messages" in body:
                ready.wait(20)
                release.wait(50)
                return anthropic(text="波次执行完成")
            out = outputs(body)
            if model == "auditor":
                return answer(text='{"decision":"reject","reason":"需要人工确认高风险变更"}')
            if any("spawn_unit" == x.get("name") for x in body["input"]):
                return answer(text="全部波次已完成")
            if any("并行检查" in str(x.get("content", "")) for x in body["input"]):
                return answer(call("spawn_unit", {"units": workers}, "wave"))
            if any("审批测试" in str(x.get("content", "")) for x in body["input"]):
                if not out:
                    return answer(call("edit_file", {"path": "gate.txt", "new_str": "gated\n"}))
                return answer(text="已完成审批任务")
            return answer(text="ok")

        self.api.respond = live_respond
        w_review.send("审批测试：更新发布门禁")
        w_review.expect("裁决 [1/2/3]")
        w_fox.send("/swarm 并行检查构建与回归测试")
        ready.wait(10)

        # Start dedicated global read-only overview server (`kilncode overview`).
        overview = subprocess.Popen(
            [BIN, "overview"],
            cwd=self.root,
            env=self.env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.addCleanup(self.stop_web, overview)
        overview.stdout.readline()
        url_line = overview.stdout.readline().strip()
        parsed = urllib.parse.urlsplit(url_line)
        self.assertEqual(parsed.hostname, "127.0.0.1", url_line)
        self.assertGreaterEqual(len(parsed.fragment), 32)

        sse_ready_file = self.base / "overview-sse-ready.flag"
        sse_done = threading.Event()
        sse_error = []

        def trigger_live_sse():
            deadline = time.monotonic() + 25.0
            while time.monotonic() < deadline and not sse_done.is_set():
                if sse_ready_file.exists():
                    try:
                        self.cli("board", "open", "--repo", str(repo_swarms),
                                 "--name", "sse-live-pulse", "--task", "实时 SSE 推送验证", "--json")
                    except Exception as exc:
                        sse_error.append(str(exc))
                    return
                time.sleep(0.05)

        trigger_thread = threading.Thread(target=trigger_live_sse, daemon=True)
        trigger_thread.start()

        env = {
            **os.environ,
            "OVERVIEW_URL": url_line,
            "OVERVIEW_CORPS_ID": "iron-fox",
            "OVERVIEW_SSE_READY_FILE": str(sse_ready_file),
            "OVERVIEW_SSE_EXPECT_TEXT": "sse-live-pulse",
        }
        try:
            p = subprocess.run(
                ["node", Path(__file__).with_name("overview.cjs")],
                env=env,
                text=True,
                capture_output=True,
                timeout=60,
            )
            self.assertEqual(p.returncode, 0, (p.stdout + p.stderr).replace(parsed.fragment, "[redacted]"))
            self.assertEqual(sse_error, [])
        finally:
            sse_done.set()
            trigger_thread.join(timeout=2)
            release.set()
            pending = self.rpc("review")["pending_approvals"]
            if pending:
                self.rpc("review", "resolve_approval",
                         approval_id=pending[0]["approval_id"], decision="reject")
        w_fox.expect("全部波次已完成", 10)


if __name__ == "__main__":
    unittest.main()
