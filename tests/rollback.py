"""Ownership and commit boundaries for file changes made by the real CLI."""
import fcntl
import json
import os
import subprocess
import unittest

from support import BIN, CLI, answer, call, outputs, wire_user_prompts


def create(path):
    return answer(call("edit_file", {"path": path, "new_str": path}, "add-" + path))


class Rollback(CLI):
    def journal(self, *who):
        return json.loads(self.cli("journal", *who, "--json").stdout)

    def test_reusing_name_after_clean_isolates_the_first_turn(self):
        self.sequence(create("old"), answer(text="done"), create("new"), answer(text="done"),
                      create("later"), answer(text="done"))
        self.cli("run", "--name", "dev", "first")
        self.cli("clean", "dev")
        self.cli("run", "--name", "dev", "second")
        first, second = self.journal()
        self.assertEqual(first["turn_id"], second["turn_id"])
        self.cli("rollback", "dev")
        self.assertTrue((self.root / "old").exists())
        self.assertFalse((self.root / "new").exists())
        self.assertNotEqual(first["session_id"], second["session_id"])
        self.cli("resume", "dev", "third")
        self.assertEqual([r["path"] for r in self.journal("dev")], ["new", "later"])
        self.assertEqual(self.journal("dev")[-1]["session_id"], second["session_id"])
        self.cli("rollback", "dev")
        self.assertIn("no reversible turns", self.cli("rollback", "dev", code=1).stderr)

    def test_old_undo_does_not_hide_a_new_turn_or_reused_worker(self):
        for name in ("one", "two"):
            self.sequence(answer(call("spawn_unit", {"task": name, "files": [name]})),
                          create(name), answer(text="worker done"), answer(text="done"))
            self.cli("--name", "chief", "swarm", name)
            worker = "chief/wave-01/unit-1"
            self.cli("rollback", worker)
            self.assertFalse((self.root / name).exists())
            if name == "one":
                self.cli("clean", "chief")
        self.assertEqual([r["path"] for r in self.journal("chief")], ["two"])
        self.assertEqual(self.journal(worker)[0]["session_id"], self.rows()[0]["session_id"])

    def test_reused_worker_explicit_turn_cannot_remove_an_older_file(self):
        for name in ("old", "new"):
            self.sequence(answer(call("spawn_unit", {"task": name, "files": [name]})),
                          create(name), answer(text="worker done"), answer(text="done"))
            self.cli("--name", "chief", "swarm", name)
            if name == "old":
                self.cli("clean", "chief")
        new = self.journal()[-1]
        self.cli("rollback", new["actor"], str(new["turn_id"]))
        self.assertTrue((self.root / "old").exists())
        self.assertFalse((self.root / "new").exists())

    def test_untagged_history_is_readable_but_not_a_rollback_target(self):
        self.sequence(create("old"), answer(text="done"))
        self.cli("run", "--name", "dev", "first")
        journal = next(self.home.glob("workspaces/*/file_journal.jsonl"))
        meta = journal.parent / "run/dev.meta.json"
        for path in (journal, meta):
            row = json.loads(path.read_text())
            row.pop("session_id", None)
            path.write_text(json.dumps(row) + "\n")
        self.assertEqual(self.journal()[0]["path"], "old")
        self.assertIn("session", self.cli("rollback", "dev", code=1).stderr)
        self.assertTrue((self.root / "old").exists())
        self.sequence(create("new"), answer(text="done"))
        self.cli("resume", "dev", "next")
        self.cli("rollback", "dev")
        self.assertFalse((self.root / "new").exists())
        self.assertTrue((self.root / "old").exists())

    def test_archive_failure_leaves_the_original_untouched(self):
        path = self.root / "draft"
        path.write_text("old")
        self.sequence(answer(call("read_file", {"path": "draft"})),
                      answer(call("edit_file", {"path": "draft", "old_str": "old", "new_str": "new"})),
                      answer(text="review"))
        w = self.window("edit")
        objects = next(self.home.rglob("objects"))
        objects.rename(objects.with_name("unavailable"))
        w.send("update draft")
        w.expect("review")
        w.exit()
        result = [e["payload"] for e in self.events("edit") if e["type"] == "tool_result"][-1]
        self.assertEqual(result["status"], "error")
        self.assertFalse(result["changed"])
        self.assertEqual(path.read_text(), "old")
        self.assertEqual(self.journal(), [])

    def test_unwritable_journal_does_not_create_an_untracked_file(self):
        self.sequence(create("added"), answer(text="review"))
        w = self.window("edit")
        journal = next(self.home.rglob("objects")).parent / "file_journal.jsonl"
        journal.mkdir()
        w.send("write added")
        w.expect("review")
        w.exit()
        self.assertFalse((self.root / "added").exists())
        self.assertFalse([e for e in self.events("edit") if e["type"] == "file_mutation"])

    def test_journal_commit_failure_reports_write_and_recovers_once(self):
        self.sequence(create("base"), answer(text="done"), create("late"), answer(text="review"))
        self.cli("run", "--name", "base", "init")
        journal = next(self.home.glob("workspaces/*/file_journal.jsonl"))
        # Reading the offset succeeds, but the append after replacement must fail.
        # macOS can allow O_APPEND on a file already above RLIMIT_FSIZE.
        journal.chmod(0o400)
        if os.access(journal, os.W_OK):
            # A privileged Linux test process can still write read-only files.
            journal.write_bytes(b" " * (512 * 1024) + journal.read_bytes())
            p = subprocess.run(["/bin/sh", "-c", 'trap "" XFSZ; ulimit -f 256 || exit 2; exec "$@"',
                                "sh", BIN, "run", "--name", "dev", "change"],
                               cwd=self.root, env=self.env, capture_output=True, timeout=10)
            self.assertEqual(p.returncode, 1, p.stderr)
        else:
            self.cli("run", "--name", "dev", "change", code=1)
        journal.chmod(0o600)
        self.assertEqual((self.root / "late").read_text(), "late")
        result, = [e["payload"] for e in self.events("dev") if e["type"] == "tool_result"]
        self.assertEqual(result["status"], "error")
        self.assertTrue(result["changed"], result)
        self.assertIn("pending", result["content"])
        self.assertEqual(len(journal.read_bytes().splitlines()), 1)
        self.assertTrue(journal.with_name("file_journal.pending").is_file())
        self.assertEqual([r["path"] for r in self.journal()], ["base"])
        self.assertTrue(journal.with_name("file_journal.pending").is_file())
        for _ in range(2):
            self.assertEqual([r["path"] for r in self.journal("--repair")], ["base", "late"])
        self.cli("rollback", "dev")
        self.assertFalse((self.root / "late").exists())
        self.assertEqual((self.root / "base").read_text(), "base")

    def test_recovery_never_repeats_a_write_or_guesses_at_a_conflict(self):
        self.sequence(create("a"), answer(text="done"))
        self.cli("run", "--name", "dev", "write")
        journal = next(self.home.glob("workspaces/*/file_journal.jsonl"))
        pending = journal.with_name("file_journal.pending")
        path = self.root / "a"
        row, = self.journal()
        intent = json.dumps({"offset": 0, "change": row})
        # Exit after the append, before the intent was removed.
        pending.write_text(intent)
        self.assertEqual(self.journal(), [row])
        self.assertEqual(pending.read_text(), intent)
        self.assertEqual(self.journal("--repair"), [row])
        self.assertFalse(pending.exists())
        # No committed row, and the user has since changed the file.
        journal.write_bytes(b"")
        pending.write_text(intent)
        path.write_text("external")
        self.assertIn("conflict", self.cli("rollback", "dev", code=1).stderr)
        self.assertTrue(pending.exists())
        self.assertEqual(path.read_text(), "external")
        # Back at the pre-write state. No edit should be replayed.
        path.unlink()
        self.assertEqual(self.journal(), [])
        self.assertEqual(pending.read_text(), intent)
        self.assertEqual(self.journal("--repair"), [])
        self.assertFalse(path.exists())
        self.assertFalse(pending.exists())

    def test_control_query_does_not_repair_a_pending_write(self):
        w = self.window("dev")
        self.sequence(create("x"), answer(text="written"))
        w.send("write")
        w.expect("written")
        w.expect("dev ›")
        row, = self.journal()
        journal = next(self.home.glob("workspaces/*/file_journal.jsonl"))
        pending = journal.with_name("file_journal.pending")
        journal.write_bytes(b"")
        intent = json.dumps({"offset": 0, "change": row})
        pending.write_text(intent)
        self.assertEqual(self.rpc("dev", "changes")["changes"], [])
        self.assertEqual(journal.read_bytes(), b"")
        self.assertEqual(pending.read_text(), intent)
        self.assertEqual(self.journal("--repair"), [row])
        self.assertEqual(self.rpc("dev", "changes")["changes"], [row])
        w.exit()

    def test_read_only_queries_do_not_wait_for_inner_journal_lock(self):
        self.sequence(create("x"), answer(text="done"))
        self.cli("run", "--name", "dev", "init")
        journal = next(self.home.glob("workspaces/*/file_journal.jsonl"))
        w = self.window("viewer")
        with journal.open() as fd:
            fcntl.flock(fd, fcntl.LOCK_EX)
            query = subprocess.run([BIN, "journal", "--json"], cwd=self.root, env=self.env,
                                   capture_output=True, text=True, timeout=2)
            self.assertEqual(query.returncode, 1)
            self.assertIn("busy", query.stderr)
            self.assertTrue(self.rpc("viewer", "changes")["busy"])
            self.assertTrue(self.rpc("viewer")["online"])
        self.assertEqual(self.journal()[0]["path"], "x")
        w.exit()

    def test_tui_undo_older_then_latest_default(self):
        self.check_tui_undo(explicit=False)

    def test_tui_undo_older_then_latest_explicit(self):
        self.check_tui_undo(explicit=True)

    def check_tui_undo(self, explicit):
        w = self.window("dev")
        self.sequence(create("a"), answer(text="first done"), create("b"), answer(text="second done"))
        for name in ("first", "second"):
            w.send(name)
            w.expect(name + " done")
            w.expect("dev ›")
        a, b = (str(r["turn_id"]) for r in self.journal())
        w.send("/rollback " + a)
        w.expect("rolled back 1 files")
        w.expect("dev ›")
        self.assertFalse((self.root / "a").exists())
        self.assertTrue((self.root / "b").exists())
        w.send("/rollback " + b if explicit else "/rollback")
        w.send("/journal")
        output = w.expect("dev  #")
        self.assertFalse((self.root / "a").exists(), output)
        self.assertFalse((self.root / "b").exists(), output)
        self.assertEqual([str(r["rolled_back_turn"]) for r in self.journal()
                          if r["via"] == "rollback"], [a, b])
        self.assertIn("no reversible turns", self.cli("rollback", "dev", code=1).stderr)

    def test_no_net_change_advances_default_rollback(self):
        self.sequence(create("first"), answer(text="saved"), create("scratch"),
                      answer(call("edit_file", {"path": "scratch", "delete": True}, "remove")),
                      answer(text="done"))
        self.cli("run", "--name", "dev", "save")
        self.cli("resume", "dev", "temporary")
        turn = str(self.journal()[-1]["turn_id"])
        self.assertIn("rolled back 0 files", self.cli("rollback", "dev").stdout)
        self.assertTrue((self.root / "first").exists())
        self.assertFalse((self.root / "scratch").exists())
        self.assertIn("already rolled back", self.cli("rollback", "dev", turn, code=1).stderr)
        self.cli("rollback", "dev")
        self.assertFalse((self.root / "first").exists())

    def test_rollback_resumes_only_unfinished_paths(self):
        self.sequence(create("a"), create("b"), answer(text="done"))
        self.cli("run", "--name", "dev", "create both")
        self.cli("rollback", "dev")
        # Restore the exact prefix after the first file was undone. A later
        # external edit to that path must survive retrying the interrupted turn.
        journal = next(self.home.glob("workspaces/*/file_journal.jsonl"))
        rows = journal.read_bytes().splitlines(keepends=True)
        self.assertEqual(json.loads(rows[2])["path"], "a")
        journal.write_bytes(b"".join(rows[:3]))
        (self.root / "a").write_text("external")
        (self.root / "b").write_text("b")
        os.chmod(self.root / "b", json.loads(rows[1])["after_mode"])
        self.assertIn("rolled back 1 files", self.cli("rollback", "dev").stdout)
        self.assertEqual((self.root / "a").read_text(), "external")
        self.assertFalse((self.root / "b").exists())
        self.assertIn("no reversible turns", self.cli("rollback", "dev", code=1).stderr)

    def test_failure_on_second_path_reports_progress_and_can_resume(self):
        (self.root / "z").mkdir()
        self.sequence(create("a"), create("z/b"), answer(text="done"))
        self.cli("run", "--name", "dev", "create both")
        directory = self.root / "z"
        directory.chmod(0o500)
        try:
            if os.access(directory, os.W_OK):
                self.skipTest("current process can write to read-only directories")
            failure = self.cli("rollback", "dev", code=1)
            self.assertFalse((self.root / "a").exists())
            self.assertTrue((self.root / "z/b").exists())
            self.assertIn("rollback incomplete", failure.stderr)
        finally:
            directory.chmod(0o700)
        self.assertIn("rolled back 1 files", self.cli("rollback", "dev").stdout)
        self.assertFalse((self.root / "z/b").exists())

    def test_umask_0077_crlf_patch_and_symlink_pending(self):
        # Under umask 0077, new file mode matches WAL after_mode without conflict.
        self.sequence(create("secret_mode.txt"), answer(text="done"))
        p = subprocess.run(["/bin/sh", "-c", 'umask 0077; exec "$@"', "sh", BIN, "run", "--name", "um", "make"],
                           cwd=self.root, env=self.env, capture_output=True, text=True, timeout=10)
        self.assertEqual(p.returncode, 0, p.stderr)
        row = self.journal("um")[0]
        self.assertEqual(row["after_mode"], 0o600)
        self.assertEqual((self.root / "secret_mode.txt").stat().st_mode & 0o777, 0o600)
        # CRLF single-line match with multiline new_str preserves CRLF; patch() handles prefix insert.
        crlf = self.root / "win.txt"
        crlf.write_bytes(b"foo\r\nbar\r\n")
        self.sequence(
            answer(call("read_file", {"path": "win.txt"})),
            answer(call("edit_file", {"path": "win.txt", "old_str": "bar", "new_str": "Xbar\nbaz"})),
            answer(text="ok"))
        self.cli("run", "--name", "cr", "edit crlf")
        self.assertEqual(crlf.read_bytes(), b"foo\r\nXbar\r\nbaz\r\n")
        cr_row = self.journal("cr")[0]
        self.assertIn("-bar", cr_row["patch"])
        self.assertIn("+Xbar", cr_row["patch"])
        # Pending conflict when target file became a symlink: rollback rejects, journal stays readable.
        journal = next(self.home.glob("workspaces/*/file_journal.jsonl"))
        pending = journal.with_name("file_journal.pending")
        target = self.root / "sym_target"
        target.symlink_to("missing")
        fake = dict(row, path="sym_target", after_hash="0" * 64, before_hash="")
        pending.write_text(json.dumps({"offset": len(journal.read_bytes()), "change": fake}))
        self.assertIn("symbolic link", self.cli("rollback", "um", code=1).stderr)
        jproc = self.cli("journal", "--json")
        self.assertIn("symbolic link", jproc.stderr)
        self.assertEqual([r["path"] for r in json.loads(jproc.stdout)], ["secret_mode.txt", "win.txt"])
        self.assertTrue(pending.exists())
        pending.unlink()
        # CRLF edit with old_str == "\n" must not produce \r\r\n.
        crlf2 = self.root / "win2.txt"
        crlf2.write_bytes(b"alpha\r\nbeta")
        self.sequence(
            answer(call("read_file", {"path": "win2.txt"})),
            answer(call("edit_file", {"path": "win2.txt", "old_str": "\n", "new_str": "\nmid\n"})),
            answer(text="ok"))
        self.cli("run", "--name", "cr2", "edit crlf newline")
        self.assertEqual(crlf2.read_bytes(), b"alpha\r\nmid\r\nbeta")

    def test_journal_view_nonblocking_and_pending_conflict_triage(self):
        import threading
        self.sequence(create("base.txt"), answer(text="done"))
        self.cli("run", "--name", "dev", "init")
        journal = next(self.home.glob("workspaces/*/file_journal.jsonl"))
        pending = journal.with_name("file_journal.pending")
        jlock = journal.parent / "run/leases/journal.lock"
        row, = self.journal()
        # External disk conflict: rollback refuses, but read-only journal --json succeeds for triage.
        fake = dict(row, path="base.txt", after_hash="f" * 64, before_hash="0" * 64)
        pending.write_text(json.dumps({"offset": len(journal.read_bytes()), "change": fake}))
        self.assertIn("conflict", self.cli("rollback", "dev", code=1).stderr)
        triage = self.cli("journal", "--json")
        self.assertIn("conflict", triage.stderr)
        self.assertEqual([r["path"] for r in json.loads(triage.stdout)], ["base.txt"])
        self.assertTrue(pending.exists())
        # While another process holds journal.lock exclusively, journal --json must not block.
        with jlock.open("a+") as lf:
            fcntl.flock(lf, fcntl.LOCK_EX)
            try:
                fast = self.cli("journal", "--json")
                self.assertEqual([r["path"] for r in json.loads(fast.stdout)], ["base.txt"])
            finally:
                fcntl.flock(lf, fcntl.LOCK_UN)
        pending.unlink()
        # Wave worker emitting a large diff while commander serves UDS changes RPC must not deadlock (F-02).
        big_text = ("line-" + "x" * 120 + "\n") * 120
        stop_poll = threading.Event()
        rpc_errors = []
        self.sequence(
            answer(call("spawn_unit", {"task": "write big", "files": ["big.txt"]})),
            answer(call("edit_file", {"path": "big.txt", "new_str": big_text})),
            answer(text="worker done"),
            answer(text="wave finished"))
        w = self.window("lead")
        def hammer_changes():
            while not stop_poll.is_set():
                try:
                    self.rpc("lead", "changes")
                except Exception as exc:
                    rpc_errors.append(exc)
        t = threading.Thread(target=hammer_changes)
        t.start()
        try:
            w.send("/swarm write big")
            w.expect("wave finished", 12)
        finally:
            stop_poll.set()
            t.join(timeout=5)
        self.assertEqual(rpc_errors, [])
        self.assertEqual((self.root / "big.txt").read_text(), big_text)

    def test_worker_undo_does_not_complete_parent_changes_on_same_path(self):
        self.check_same_path_undo(explicit=True)

    def test_worker_undo_cannot_advance_default_rollback_to_an_older_turn(self):
        self.check_same_path_undo(explicit=False)

    def check_same_path_undo(self, explicit):
        path = self.root / "x"
        path.write_text("A")

        def edit(a, b):
            return answer(call("read_file", {"path": "x"}, "r" + a),
                          call("edit_file", {"path": "x", "old_str": a, "new_str": b}, "e" + a))

        def wave(label):
            return answer(call("spawn_unit", {"task": label, "files": ["x"]}, label))

        self.sequence(create("older"), answer(text="first"), edit("A", "B"),
                      wave("one"), edit("B", "C"), answer(text="first worker"),
                      wave("two"), edit("C", "D"), answer(text="second worker"),
                      answer(text="done"))
        self.cli("run", "--name", "chief", "first")
        self.cli("resume", "chief", "second")
        turn = str(self.journal("chief")[-1]["turn_id"])
        self.assertEqual(path.read_text(), "D")
        self.cli("rollback", "chief/wave-02/unit-1")
        self.assertEqual(path.read_text(), "C")
        self.cli("rollback", "chief", *([turn] if explicit else []))
        self.assertEqual(path.read_text(), "A")
        self.assertIn("already rolled back", self.cli("rollback", "chief", turn, code=1).stderr)
        self.assertTrue((self.root / "older").exists())
        self.cli("rollback", "chief")
        self.assertFalse((self.root / "older").exists())

    def test_existing_case_variants_use_the_same_identity_rule_for_dispatch_and_rollback(self):
        names = ["Case.txt", "case.txt"]
        for name in names:
            (self.root / name).write_text(name)

        def respond(body):
            prompt = wire_user_prompts(body)[0]
            if outputs(body):
                return answer(text="done")
            if prompt in names:
                return answer(call("read_file", {"path": prompt}, "read"),
                              call("edit_file", {"path": prompt, "old_str": prompt,
                                                 "new_str": "edited"}, "write"))
            return answer(call("spawn_unit", {"units": [{"task": n, "files": [n]} for n in names]}))

        self.api.respond = respond
        if (self.root / names[0]).samefile(self.root / names[1]):
            self.cli("--name", "chief", "swarm", "edit both", code=1)
            self.assertIn("conflicting file ownership", outputs(self.api.requests[-1][2])[0])
            self.assertEqual(self.journal(), [])
        else:
            self.cli("--name", "chief", "swarm", "edit both")
            self.assertCountEqual([r["path"] for r in self.journal()], names)
            self.cli("rollback", "chief")
            for name in names:
                self.assertEqual((self.root / name).read_text(), name)

    def test_hierarchical_wave_rollback_both_directions(self):
        # Direction 1: child rollback first, then parent rollback completes remaining sibling without CAS conflict.
        def make_responder(file_map, done_text):
            def respond(body):
                prompt = wire_user_prompts(body)[0]
                out = outputs(body)
                if prompt in file_map:
                    if not out:
                        path = file_map[prompt]
                        return answer(call("edit_file", {"path": path, "new_str": path}))
                    return answer(text=prompt + " done")
                if not out:
                    units = [{"name": f"u{i+1}", "task": task, "files": [path]}
                             for i, (task, path) in enumerate(file_map.items())]
                    return answer(call("spawn_unit", {"units": units}))
                return answer(text=done_text)
            return respond

        self.api.respond = make_responder({"make a": "a.txt", "make b": "b.txt"}, "wave one done")
        self.cli("--name", "chief", "swarm", "two files")
        self.assertTrue((self.root / "a.txt").exists() and (self.root / "b.txt").exists())
        self.cli("rollback", "chief/wave-01/unit-1")
        self.assertFalse((self.root / "a.txt").exists())
        self.assertTrue((self.root / "b.txt").exists())
        res = self.cli("rollback", "chief")
        self.assertIn("rolled back 1 files", res.stdout)
        self.assertFalse((self.root / "b.txt").exists())
        self.assertIn("no reversible turns", self.cli("rollback", "chief", code=1).stderr)
        # Direction 2: parent rollback first, then child rollback sees path already undone.
        self.cli("clean", "chief")
        self.api.respond = make_responder({"make c": "c.txt", "make d": "d.txt"}, "wave two done")
        self.cli("--name", "chief", "swarm", "two more files")
        self.cli("rollback", "chief")
        self.assertFalse((self.root / "c.txt").exists())
        self.assertFalse((self.root / "d.txt").exists())
        self.assertIn("no reversible turns",
                      self.cli("rollback", "chief/wave-01/unit-1", code=1).stderr)

    def test_private_files_symlink_agents_and_oversized_edit_rejected(self):
        # Symlink AGENTS.md must not crash Files::instructions().
        (self.root / "CLAUDE.md").write_text("# rules\n")
        (self.root / "AGENTS.md").symlink_to("CLAUDE.md")
        for secret_file in (".envrc", ".npmrc", ".netrc", ".pypirc"):
            (self.root / secret_file).write_text("TOKEN=secret\n")
        (self.root / ".aws").mkdir()
        (self.root / ".aws/credentials").write_text("secret\n")
        self.sequence(
            answer(call("read_file", {"path": ".envrc"}, "p1"),
                   call("read_file", {"path": ".npmrc"}, "p2"),
                   call("read_file", {"path": ".netrc"}, "p3"),
                   call("read_file", {"path": ".pypirc"}, "p4"),
                   call("read_file", {"path": ".aws/credentials"}, "p5"),
                   call("edit_file", {"path": "huge.txt", "new_str": "x" * (1024 * 1024 + 10)}, "big")),
            answer(text="checked"))
        self.cli("run", "--name", "sec", "check boundaries", code=1)
        results = [e["payload"] for e in self.events("sec") if e["type"] == "tool_result"]
        for r in results[:5]:
            self.assertEqual(r["status"], "error")
            self.assertIn("outside the allowed workspace", r["content"])
        self.assertEqual(results[5]["status"], "error")
        self.assertIn("1 MiB", results[5]["content"])
        objects = next(self.home.rglob("objects"))
        self.assertEqual(list(objects.iterdir()), [])

    def test_corrupt_swarm_meta_does_not_break_journal_or_rollback_and_ambiguity_still_errors(self):
        # F-61: One corrupt or spoofed swarms/*.meta.json must not break unrelated board lookups,
        # while genuine duplicate board names still throw the ambiguity error.
        opened = json.loads(
            self.cli("board", "open", "--name", "myboard", "--task", "board task", "--json").stdout
        )
        sid = opened["session_id"]
        self.sequence(
            answer(call("edit_file", {"path": "from_board.txt", "new_str": "board-data"})),
            answer(text="unit done"),
        )
        self.cli("board", "dispatch", sid, "--controller", "test-ctrl",
                 "--unit", json.dumps({"name": "u1", "task": "write board file"}))
        self.assertEqual((self.root / "from_board.txt").read_text(), "board-data")

        swarms = next(self.home.glob("workspaces/*/swarms"))
        (swarms / "00_corrupt.meta.json").write_bytes(b"{not valid json")
        (swarms / "01_badtypes.meta.json").write_text(
            json.dumps({"kind": "swarm_board", "name": 123, "session_id": 456}) + "\n"
        )
        (swarms / "02_wrongkind.meta.json").write_text(
            json.dumps({"kind": "corps", "name": "myboard", "session_id": "02_wrongkind"}) + "\n"
        )
        (swarms / "03_stem_mismatch.meta.json").write_text(
            json.dumps({"kind": "swarm_board", "name": "myboard", "session_id": "other_sid"}) + "\n"
        )

        rows = self.journal("myboard")
        self.assertEqual([r["path"] for r in rows], ["from_board.txt"])
        self.assertEqual(rows[0]["session_id"], sid)
        self.cli("rollback", "myboard")
        self.assertFalse((self.root / "from_board.txt").exists())

        # Genuine second valid board with matching stem and same name must still raise ambiguity.
        (swarms / "dup_sid_2.meta.json").write_text(
            json.dumps({"kind": "swarm_board", "name": "myboard", "session_id": "dup_sid_2"}) + "\n"
        )
        err = self.cli("journal", "myboard", "--json", code=1).stderr
        self.assertIn("ambiguous swarm board name", err)


if __name__ == "__main__":
    unittest.main()
