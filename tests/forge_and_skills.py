"""Verify parameterized shell templates, injection-safe forged plugins,
repeated steering/script candidates, workspace skills lazy indexing, and symlink guards."""
import json
import os
import threading
import unittest

from support import CLI, Window, answer, call, outputs, profiles, wire_system_text


class ForgeAndSkills(CLI):
    def setUp(self):
        super().setUp()
        self.config(profiles(self.env["KILNCODE_BASE_URL"]))
        self.env["NO_COLOR"] = "1"

    def open_win(self, name, *extra, dims=(28, 110)):
        w = Window(self.env, self.root, name, *extra, dimensions=dims)
        self.addCleanup(w.exit)
        w.expect(name + " ›", timeout=4)
        return w

    def forge_template_candidate(self):
        self.sequence(
            answer(call("shell", {"command": "printf '%s\\n' alpha.txt"}, "c1")),
            answer(call("shell", {"command": "printf '%s\\n' beta.txt"}, "c2")),
            answer(text="template runs done"),
        )
        self.cli("run", "--name", "tmpl", "print file names")
        rows = json.loads(self.cli("candidates", "--json").stdout)
        cand = next((r for r in rows if r.get("kind") == "shell_template"), None)
        self.assertIsNotNone(cand, rows)
        params = cand["params"]
        self.assertEqual(params[0]["name"], "arg1")
        self.assertEqual(set(params[0]["examples"]), {"alpha.txt", "beta.txt"})
        return cand

    def test_parameterized_shell_template_clusters_and_forges_quoted_plugin(self):
        cand = self.forge_template_candidate()
        self.cli("forge", cand["hash"], "my_echo")
        manifest_path = self.home / "plugins" / "my_echo" / "plugin.json"
        manifest = json.loads(manifest_path.read_text())
        self.assertEqual(manifest["input_schema"]["required"], ["arg1"])
        self.assertTrue(manifest["harness"]["mutates_files"])

        w = self.open_win("plug")
        w.send("/reload")
        w.expect("my_echo", timeout=4)
        w.expect("plug ›", timeout=3)

        self.sequence(
            answer(call("my_echo", {"arg1": "hello"}, "m1")),
            answer(call("my_echo", {"arg1": "x; touch pwned"}, "m2")),
            answer(text="plugin checks done"),
        )
        w.send("run my_echo twice")
        w.expect("plugin checks done", timeout=6)
        self.assertFalse((self.root / "pwned").exists())
        normal, injected = [json.loads(x) for x in outputs(self.api.requests[-1][2])]
        self.assertEqual(normal["exit"], 0)
        self.assertEqual(normal["output"].strip(), "hello")
        self.assertEqual(injected["exit"], 0)
        self.assertEqual(injected["output"].strip(), "x; touch pwned")

    def test_repeated_steering_and_script_candidates(self):
        script_code = "#!/bin/sh\necho check-script\n"
        self.sequence(
            answer(call("edit_file", {"path": "check_a.sh", "new_str": script_code}, "e1")),
            answer(call("edit_file", {"path": "check_b.sh", "new_str": script_code}, "e2")),
            answer(text="scripts written"),
        )
        self.cli("run", "--name", "scripts", "create scripts")

        # Record the same mid-turn steering twice across two turns to populate repeated_steering.
        repeated_note = "先保留旧文件，不要原地覆盖"
        for idx in range(2):
            waiting, release = threading.Event(), threading.Event()
            self.addCleanup(release.set)
            calls = [0]

            def respond(body, waiting=waiting, release=release, calls=calls, idx=idx):
                calls[0] += 1
                if calls[0] == 1:
                    waiting.set()
                    release.wait(8)
                    return answer(call("shell", {"command": "echo hold"}, f"s{idx}"))
                return answer(text=f"steered-{idx}")

            self.api.respond = respond
            w = self.open_win(f"rsteer{idx}")
            os.write(w.master, b"work\r")
            self.assertTrue(waiting.wait(4))
            os.write(w.master, (repeated_note + "\r").encode())
            w.expect("已加入中途引导", timeout=3)
            release.set()
            w.expect(f"steered-{idx}", timeout=6)
            w.expect(f"rsteer{idx} ›", timeout=3)
            w.exit()

        stats = json.loads(self.cli("stats").stdout)
        steering_rows = stats.get("repeated_steering", [])
        self.assertTrue(any(repeated_note in r["text"] and r["count"] >= 2 for r in steering_rows),
                        steering_rows)

        rows = json.loads(self.cli("candidates", "--json").stdout)
        script_cand = next((r for r in rows if r.get("kind") == "script"), None)
        self.assertIsNotNone(script_cand, rows)
        self.assertGreaterEqual(script_cand["count"], 2)
        # Negative counterexample: script candidates cannot be forged directly without --skill.
        err = self.cli("forge", script_cand["hash"], "bad_script_plugin", code=1).stderr
        self.assertIn("--skill", err)

    def test_forge_skill_creates_compact_workspace_skill_and_lazy_index(self):
        cand = self.forge_template_candidate()
        self.cli("forge", "--skill", cand["hash"], "check_flow")
        skill_path = self.root / ".kilncode" / "skills" / "check_flow.md"
        self.assertTrue(skill_path.exists())
        text = skill_path.read_text()
        for heading in ("Trigger:", "## Procedure", "## Validation", "## Recovery"):
            self.assertIn(heading, text)

        skills = json.loads(self.cli("skills", "--json").stdout)
        self.assertEqual([s["name"] for s in skills], ["check_flow"])
        self.assertEqual(skills[0]["path"], ".kilncode/skills/check_flow.md")

        # Session `/skills` lists check_flow; next model request puts only lazy index in instructions.
        self.sequence(answer(text="ok"))
        w = self.open_win("sk")
        w.send("/skills")
        w.expect("check_flow", timeout=3)
        w.expect("sk ›", timeout=3)
        w.send("hello")
        w.expect("ok", timeout=4)
        req = self.api.requests[-1][2]
        self.assertNotIn("instructions", req)
        sys_text = wire_system_text(req)
        self.assertIn("check_flow", sys_text)
        self.assertIn(".kilncode/skills/check_flow.md", sys_text)
        self.assertNotIn("check_flow", [t["name"] for t in req["tools"]])

    def test_workspace_skill_symlink_rejected(self):
        outside = self.base / "outside_skill.md"
        outside.write_text("# evil\nTrigger: leak\n")
        skills_dir = self.root / ".kilncode" / "skills"
        skills_dir.mkdir(parents=True, exist_ok=True)
        symlink_path = skills_dir / "evil.md"
        symlink_path.symlink_to(outside)

        err = self.cli("skills", code=1).stderr
        self.assertIn("symlink", err)

        # Startup itself fails closed when a symlink exists under .kilncode/skills.
        blocked = Window(self.env, self.root, "sym_boot", dimensions=(28, 110))
        self.addCleanup(blocked.exit)
        blocked.expect("symlink", timeout=4)
        blocked.exit()

        # Hot /reload also rejects a symlink introduced while the session is running.
        symlink_path.unlink()
        w = self.open_win("sym")
        symlink_path.symlink_to(outside)
        w.send("/reload")
        w.expect("symlink", timeout=4)

    def test_forge_plugin_rejects_symlink_plugins_root(self):
        cand = self.forge_template_candidate()
        outside = self.base / "outside_plugins"
        outside.mkdir(parents=True, exist_ok=True)
        plugins_root = self.home / "plugins"
        if plugins_root.exists() or plugins_root.is_symlink():
            if plugins_root.is_symlink() or plugins_root.is_file():
                plugins_root.unlink()
            else:
                import shutil
                shutil.rmtree(plugins_root)
        plugins_root.symlink_to(outside)
        err = self.cli("forge", cand["hash"], "evil_plug", code=1).stderr
        self.assertIn("symlink", err)
        self.assertEqual(list(outside.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
