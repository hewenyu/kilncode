"""Optional end-to-end Chromium run. The PTYs, sockets and HTTP service are real."""
import os
from pathlib import Path
import subprocess
import threading
import unittest

from support import mock_routes, answer, call, outputs, profiles
from web import Console as HTTPConsole


class Dashboard(HTTPConsole):
    def test_visual_controls(self):
        lab = self.base / "release-kit"
        lab.mkdir()
        profile = profiles(self.env["KILNCODE_BASE_URL"])
        profile["profiles"].update(mock_routes(self.env["KILNCODE_BASE_URL"])["profiles"])
        profile["roles"]["commander"]["candidates"].insert(0, "flash")
        profile["roles"]["executor"]["candidates"].insert(0, "flash-messages")
        self.config(profile)
        self.cli("--name", "red-hawk", "整理发布说明", cwd=lab)
        self.cli("--name", "quiet-owl", "检查测试覆盖率", cwd=lab)
        self.window("cd-gate", root=self.base / "delivery")
        self.window("ci-runner", root=self.base / "integration")
        self.window("review", "--mode", "auto", root=lab)
        w = self.window("iron-fox", "--commander", "flash", "--executor", "flash-messages", root=lab)
        w.send("/claim src/*")
        w.expect("防区变更")
        w.send("/post 单元测试与发布清单需同时通过。")
        w.expect("已发送到战情板")
        workers = [{"name": name, "task": task, "files": [name + ".txt"], "profile": "fast"}
                   for name, task in zip(["builder", "tester", "writer"], ["构建命令行程序", "检查回归用例", "更新开发文档"])]
        ready = threading.Barrier(4)
        release = threading.Event()
        self.addCleanup(release.set)

        def respond(body):
            model = body["model"]
            out = outputs(body)
            if model == "none":
                ready.wait(20)
                release.wait(50)
                return answer(text="已完成检查")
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


if __name__ == "__main__":
    unittest.main(defaultTest="Dashboard.test_visual_controls")
