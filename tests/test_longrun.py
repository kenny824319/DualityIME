"""tools/longrun.py: a run of other code, or of code changed since it started, is flagged until acknowledged."""
import argparse
import contextlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
import unittest.mock

TOOLS = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools")
sys.path.insert(0, TOOLS)
import longrun  # noqa: E402


class LongrunTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.root = os.path.join(self.tmp, "repo")
        self.copy = os.path.join(self.tmp, "copy")
        for folder in (self.root, self.copy):
            os.makedirs(os.path.join(folder, "engine"))
            os.makedirs(os.path.join(folder, "items"))
            with open(os.path.join(folder, "engine", "composer.py"), "w") as f:
                f.write("x = 1\n")
            with open(os.path.join(folder, "items", "eval.py"), "w") as f:
                f.write("print('eval')\n")
        self.saved = longrun.ROOT, longrun.RUNS, longrun.CACHE, os.environ.get("DUALITYIME_LONGRUN_DIR"), longrun.WAIT_GRACE
        longrun.WAIT_GRACE = 0  # (the grace has a test of its own)
        longrun.ROOT = self.root
        longrun.RUNS = os.path.join(self.tmp, "runs")
        longrun.CACHE = os.path.join(longrun.RUNS, "hash-cache.json")
        os.environ["DUALITYIME_LONGRUN_DIR"] = longrun.RUNS  # (a child's longrun: the same records)

    def tearDown(self):
        longrun.ROOT, longrun.RUNS, longrun.CACHE, env, longrun.WAIT_GRACE = self.saved
        if env is None:
            os.environ.pop("DUALITYIME_LONGRUN_DIR", None)
        else:
            os.environ["DUALITYIME_LONGRUN_DIR"] = env
        shutil.rmtree(self.tmp, ignore_errors=True)

    def record(self, rid, code, fixed=None, ended=True, scripts=(), cwd=None, pid=None, created=None):
        run = {"id": rid, "name": "eval", "command": ["x"], "cwd": cwd or code, "code": code, "scripts": list(scripts),
               "fingerprint": longrun.fingerprint(code, None, scripts), "fixed_code": fixed, "log": None,
               "pid": pid or os.getpid(), "created": created or longrun._created(os.getpid()), "start": time.time() - 60}
        if ended:
            run.update(end=time.time(), exit=0)
        longrun._write(run)

    def hook(self):
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            code = longrun.status(hook=True)
        return code, err.getvalue()

    def write(self, rel, text, folder=None):
        path = os.path.join(folder or self.root, rel)
        with open(path, "w") as f:
            f.write(text)
        os.utime(path, (time.time() + 5, time.time() + 5))

    def start(self, command, log=None, detach=False):
        args = argparse.Namespace(name="eval", code=self.root, fixed_code=None, log=log)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = longrun.start(args, command, detach=detach)
        return code, out.getvalue()

    def wait(self, rid):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = longrun.wait(rid, poll=0.5)
        return code, out.getvalue()

    def test_a_detached_run_goes_on_by_itself_and_wait_gets_its_end(self):
        # (2026-11-16 a 6-hour run died with the session that started it; the user 2026-11-25: every long run in a
        # background process of its own, not the shell's)
        started = time.time()
        code, out = self.start([sys.executable, "-c", "import time; time.sleep(4); print('done'); raise SystemExit(4)"],
                               detach=True)
        self.assertEqual(code, 0)
        self.assertLess(time.time() - started, 15)  # (back before the run ends)
        (run,) = longrun._runs()
        self.assertNotIn("end", run)
        self.assertTrue(longrun._alive(run))
        self.assertNotEqual(longrun._parent(run["pid"]), os.getpid())  # (not this process's child)
        code, out = self.wait(run["id"])
        self.assertEqual(code, 4)
        self.assertIn("done", out)
        (run,) = longrun._runs()
        self.assertEqual(run["exit"], 4)
        with open(run["log"], encoding="utf-8") as f:
            self.assertEqual(f.read(), "done\n")

    def test_a_detached_run_gets_the_environment_it_was_started_with(self):
        # (a process Windows starts for us has the user's default environment: DUALITYIME_CORPUS set in the shell
        # would be lost)
        os.environ["LONGRUN_TEST_VALUE"] = "ㄅ-69"
        try:
            self.start([sys.executable, "-c", "import os; print(os.environ.get('LONGRUN_TEST_VALUE'))"], detach=True)
        finally:
            del os.environ["LONGRUN_TEST_VALUE"]
        (run,) = longrun._runs()
        self.assertEqual(self.wait(run["id"])[0], 0)
        with open(run["log"], encoding="utf-8") as f:
            self.assertEqual(f.read(), "ㄅ-69\n")

    def test_a_run_of_this_code_is_not_flagged(self):
        self.record("a", self.root)
        self.assertEqual(self.hook()[0], 0)

    def test_a_change_after_the_run_started_flags_it_until_acknowledged(self):
        self.record("a", self.root, ended=False)
        self.write("engine/composer.py", "x = 2\n")
        code, err = self.hook()
        self.assertEqual(code, 2)
        self.assertIn("changed here since it started: engine", err)
        longrun.ack("a", "told the user; rerun")
        self.assertEqual(self.hook()[0], 0)

    def test_an_ack_lasts_until_the_next_change_and_only_in_its_own_folder(self):
        # (code-reviewer 2026-11-21: with the records shared, a copy's ack silenced this folder for good)
        self.record("a", self.root, ended=False)
        self.write("engine/composer.py", "x = 6\n")
        longrun.ack("a", "told the user")
        self.assertEqual(self.hook()[0], 0)
        self.write("engine/composer.py", "x = 7\n")
        code, err = self.hook()
        self.assertEqual(code, 2)
        self.assertIn("changed again after the acknowledgement", err)
        longrun.ack("a", "told the user again")
        longrun.ROOT = self.copy  # (the copy's session sees the same record: its own ack needed there)
        self.assertEqual(self.hook()[0], 2)

    def test_a_finished_run_of_older_code_is_flagged_too(self):
        self.record("a", self.root)
        self.write("engine/composer.py", "x = 3\n")
        self.assertEqual(self.hook()[0], 2)

    def test_a_run_of_another_folder_is_flagged(self):
        # (2026-11-21: a parity run kept running on a copy after the copy was moved back)
        self.record("a", self.copy)
        code, err = self.hook()
        self.assertEqual(code, 2)
        self.assertIn("runs the code of another folder", err)

    def test_a_run_meant_for_other_code_is_listed_not_flagged(self):
        self.record("a", self.copy, fixed="the engine before the change")
        self.write("engine/composer.py", "x = 4\n")
        self.assertEqual(self.hook()[0], 0)

    def test_the_fingerprint_follows_contents_not_times(self):
        before = longrun.fingerprint(self.root)
        self.write("engine/composer.py", "x = 1\n")  # (the same text, a new time)
        self.assertEqual(longrun.fingerprint(self.root), before)
        self.write("engine/composer.py", "x = 5\n")
        self.assertNotEqual(longrun.fingerprint(self.root)["engine"], before["engine"])

    def test_the_evaluation_script_itself_counts(self):
        # (docs/superpowers/items/'s evaluations are outside the groups: the folder of a script the command names)
        command = [sys.executable, os.path.join(self.root, "items", "eval.py")]
        self.record("a", self.root, scripts=longrun._script_dirs(command, self.root))
        self.assertEqual(self.hook()[0], 0)
        self.write("items/helper.py", "y = 1\n")
        code, err = self.hook()
        self.assertEqual(code, 2)
        self.assertIn("scripts", err)

    def test_an_ack_made_while_it_ran_stays_after_it_ends(self):
        child = ("import sys; sys.path.insert(0, %r); import longrun; r = longrun._runs()[0]; "
                 "longrun.ack(r['id'], 'told the user while it ran')" % TOOLS)
        code, out = self.start([sys.executable, "-c", child])
        self.assertEqual(code, 0)
        (run,) = longrun._runs()
        # (the child's longrun has its own folder, the real repo: the ack is kept under that one)
        self.assertEqual([a["reason"] for a in run["acks"].values()], ["told the user while it ran"])
        self.assertEqual(run["exit"], 0)

    def stop_hook(self, payload=None):
        err, out = io.StringIO(), io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(out):
            code = longrun.stop_hook(payload or {})
        self.out = out.getvalue()  # (stdout: only a reminder's JSON)
        return code, err.getvalue()

    def waiter(self, *rids):
        """`longrun.py wait <rids>` in a process of its own (as Claude starts it in the background), once it has
        registered itself."""
        p = subprocess.Popen([sys.executable, os.path.join(TOOLS, "longrun.py"), "wait", *rids, "--poll", "0.5"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(lambda: p.poll() is None and p.kill())
        for _ in range(100):
            if all(longrun._waited(r) for r in rids):
                return p
            time.sleep(0.1)
        self.fail("the wait never registered itself")

    def test_a_run_nobody_waits_for_holds_the_end_of_the_turn(self):
        # (the user 2026-12-04 「為什麼跑完都沒繼續？昨天已經發生過類似的事情了」: four runs started, one waited for,
        # three ended unseen)
        self.record("a", self.root, ended=False)
        self.record("b", self.root, ended=False)
        p = self.waiter("a")
        code, err = self.stop_hook()
        self.assertEqual(code, 2)
        self.assertIn("b  eval", err)
        self.assertNotIn("a  eval", err)
        self.assertIn("py -3 tools/longrun.py wait b", err)
        p.kill()
        p.wait()
        code, err = self.stop_hook()  # (a waiter that is gone waits for nothing)
        self.assertEqual(code, 2)
        self.assertIn("wait a b", err)

    def test_one_wait_follows_several_runs(self):
        self.record("a", self.root, ended=False)
        self.record("b", self.root, ended=False)
        self.waiter("a", "b")
        self.assertEqual(self.stop_hook()[0], 0)

    def test_finished_runs_and_another_folders_runs_never_hold(self):
        self.record("a", self.root)
        self.record("b", self.copy, ended=False)  # (another folder's session follows its own)
        self.assertEqual(self.stop_hook()[0], 0)

    def test_the_end_of_the_turn_is_held_every_time_until_a_wait_follows(self):
        # (the user 2026-12-04 「兩個都做」: held once, the second end of the turn went through without a wait)
        self.record("a", self.root, ended=False)
        self.assertEqual(self.stop_hook()[0], 2)
        code, err = self.stop_hook({"stop_hook_active": True})
        self.assertEqual(code, 2)
        self.assertIn("hold 2 of 3", err)
        self.waiter("a")
        self.assertEqual(self.stop_hook({"stop_hook_active": True})[0], 0)

    def test_a_run_is_held_three_times_then_the_user_is_reminded(self):
        # (the user 2026-12-04 「你要讓我遠端可以中斷」「我有辦法知道註冊失敗嗎？」: a wait that cannot register must not
        # keep the turn from ending; answers 3 次, 不再擋每次結束都提醒; 2026-12-05 after a live test showed a hook's
        # systemMessage never reached the user: 每輪擋一次要求寫進回覆)
        self.record("a", self.root, ended=False)
        for n in (1, 2):
            code, err = self.stop_hook()
            self.assertEqual((code, self.out), (2, ""))
            self.assertIn(f"hold {n} of 3", err)
            self.assertIn("no live wait follows it", err)
        code, err = self.stop_hook()
        self.assertEqual(code, 2)
        self.assertIn("Hold 3 of 3", err)
        self.assertIn("PushNotification", err)
        for _ in range(2):  # (released: each turn held once to have the reply say so, its next end goes through)
            code, err = self.stop_hook()
            self.assertEqual((code, self.out), (2, ""))
            self.assertIn("held 3 times already", err)
            self.assertIn("say in this reply", err)
            self.assertIn("a  eval", err)
            self.assertEqual(self.stop_hook({"stop_hook_active": True}), (0, ""))
        self.record("b", self.root, ended=False)  # (a run started after the release is held as any)
        code, err = self.stop_hook()
        self.assertEqual(code, 2)
        self.assertIn("b  eval", err)
        self.assertIn("hold 1 of 3", err)
        code, err = self.stop_hook({"stop_hook_active": True})  # (b still counted in the same turn; a only reminded)
        self.assertEqual(code, 2)
        self.assertIn("hold 2 of 3", err)
        self.assertNotIn("a  eval", err)

    def test_a_wait_starts_the_count_anew(self):
        self.record("a", self.root, ended=False)
        self.stop_hook()
        self.stop_hook()
        p = self.waiter("a")
        self.assertEqual(self.stop_hook()[0], 0)
        p.kill()
        p.wait()
        code, err = self.stop_hook()
        self.assertEqual(code, 2)
        self.assertIn("hold 1 of 3", err)

    def test_a_count_that_cannot_be_saved_holds_once_then_tells_the_user(self):
        # (findings #499: the state file unwritable let the run through with nothing said to anyone)
        self.record("a", self.root, ended=False)
        with open(os.path.join(longrun.RUNS, "stop-holds"), "w") as f:  # (a file where its folder goes)
            f.write("")
        code, err = self.stop_hook()
        self.assertEqual(code, 2)
        self.assertIn("could not be saved", err)
        self.assertIn("tell the user in this reply", err)
        self.assertEqual(self.stop_hook({"stop_hook_active": True}), (0, ""))  # (held once, Claude asked to tell: through)
        self.assertEqual(self.out, "")

    def test_the_reason_under_no_claude_code_is_right(self):
        # (findings #500: under no session any live wait counts - a run is unwaited only with none live)
        self.record("a", self.root, ended=False)
        with unittest.mock.patch.object(longrun, "_session_of", lambda pid: None):
            code, err = self.stop_hook()
        self.assertEqual(code, 2)
        self.assertIn("no live wait follows it", err)
        self.assertIn("any live wait would have counted", err)

    def test_a_wait_under_another_claude_code_is_named(self):
        # (2026-12-04: a wait started before Claude Code restarted ran and told nobody)
        self.record("a", self.root, ended=False)
        folder = os.path.join(longrun.RUNS, "waiters")
        os.makedirs(folder, exist_ok=True)
        with open(longrun._waiter_file("a", os.getpid()), "w", encoding="utf-8") as f:
            json.dump({"pid": os.getpid(), "created": longrun._created(os.getpid()), "session": [1, 1]}, f)
        # (the hook's own session fixed: run outside Claude Code - the user's terminal, longrun - it would be None, and
        # under None any live wait counts, the planted one too; findings #502)
        with unittest.mock.patch.object(longrun, "_session_of", lambda pid: [2, 2]):
            code, err = self.stop_hook()
        self.assertEqual(code, 2)
        self.assertIn("under another Claude Code", err)

    def test_a_wait_started_as_the_turn_ends_gets_its_grace(self):
        # (started in the background as the turn's last call, it may register a moment after the hook looks)
        self.record("a", self.root, ended=False)
        longrun.WAIT_GRACE = 15.0
        p = subprocess.Popen([sys.executable, os.path.join(TOOLS, "longrun.py"), "wait", "a", "--poll", "0.5"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(lambda: p.poll() is None and p.kill())
        self.assertEqual(self.stop_hook()[0], 0)
        longrun.WAIT_GRACE = 0.6
        self.record("b", self.root, ended=False)  # (and one nobody waits for is still held after the grace)
        self.assertEqual(self.stop_hook()[0], 2)

    def test_wait_on_several_runs_ends_when_all_have_and_gives_the_first_failure(self):
        self.record("a", self.root)
        run = longrun._read("a")
        run.update(exit=0)
        longrun._write(run)
        self.record("b", self.root)
        run = longrun._read("b")
        run.update(exit=3)
        longrun._write(run)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = longrun.wait(["a", "b"], poll=0.1)
        self.assertEqual(code, 3)
        self.assertIn("[longrun a] eval: exit 0", out.getvalue())
        self.assertIn("[longrun b] eval: exit 3", out.getvalue())
        self.assertFalse(longrun._waited("a"))  # (a wait that ended no longer counts)

    def ended(self, rid, exit_code):
        self.record(rid, self.root)
        run = longrun._read(rid)
        run.update(exit=exit_code)
        longrun._write(run)

    def register(self, rid, created=None, session=None):
        """A waiter file as wait writes it, for this test's own (live) process."""
        os.makedirs(os.path.join(longrun.RUNS, "waiters"), exist_ok=True)
        with open(longrun._waiter_file(rid, os.getpid()), "w", encoding="utf-8") as f:
            json.dump({"pid": os.getpid(), "created": created if created is not None else longrun._created(os.getpid()),
                       "session": session}, f)

    def test_a_wait_left_from_an_ended_claude_code_tells_nobody(self):
        # (2026-12-04, measured after a restart: the old session's wait was still alive and registered, the hook let
        # the turn end, and nothing would have told the new session)
        self.record("a", self.root, ended=False)
        saved = longrun._session_of
        longrun._session_of = lambda pid: ["claude", 1]
        try:
            self.register("a", session=None)  # (started under no Claude Code: left over)
            self.assertEqual(self.stop_hook()[0], 2)
            self.register("a", session=["claude", 0])  # (another Claude Code's)
            self.assertEqual(self.stop_hook()[0], 2)
            self.register("a", session=["claude", 1])
            self.assertEqual(self.stop_hook()[0], 0)
        finally:
            longrun._session_of = saved

    def test_the_claude_code_a_process_runs_under_is_found_by_its_parents(self):
        # (findings #484: the walk itself - a leftover wait must come out None, or the restart bug is back)
        saved = longrun._processes, longrun._created
        try:
            table = {10: (20, "python.exe"), 20: (30, "bash.exe"), 30: (1, "claude.exe"),
                     11: (21, "python.exe"), 21: (99, "bash.exe"),  # (its claude.exe is gone: 99 not in the table)
                     12: (22, "python.exe"), 22: (30, "bash.exe")}
            started = {10: 300, 20: 200, 30: 100, 11: 300, 21: 200, 12: 100, 22: 200}
            longrun._processes = lambda: table
            longrun._created = lambda pid: started.get(pid)
            self.assertEqual(longrun._session_of(10), [30, 100])
            self.assertIsNone(longrun._session_of(11))
            self.assertIsNone(longrun._session_of(12))  # (a "parent" started after its child: a reused pid, not ours)
        finally:
            longrun._processes, longrun._created = saved

    def test_a_copy_run_started_here_holds_too(self):
        # (findings #476: runs started from this folder on a scratchpad copy's code, --code <copy>)
        self.record("a", self.copy, ended=False, cwd=self.root)
        code, err = self.stop_hook()
        self.assertEqual(code, 2)
        self.assertIn("a  eval", err)

    def test_a_run_whose_process_is_gone_never_holds(self):
        # (findings #483: most unended records on a computer are of runs that died; holding for them would hold
        # every turn)
        p = subprocess.Popen([sys.executable, "-c", "pass"])
        p.wait()
        self.record("a", self.root, ended=False, pid=p.pid, created=1)
        self.assertEqual(self.stop_hook()[0], 0)

    def test_a_waiter_whose_pid_was_reused_does_not_count(self):
        self.record("a", self.root, ended=False)
        self.register("a", created=1)  # (a live pid, another start time: not the process that registered)
        self.assertFalse(longrun._waited("a"))
        self.assertEqual(self.stop_hook()[0], 2)

    def test_the_hook_command_reads_its_input_as_utf8_and_holds_every_time(self):
        # (findings #480 / #483: without PYTHONIOENCODING stdin was read as cp950 and a message with 「"允許"」 failed
        # to parse - the hook let the turn end; and main must pass the payload, or "once a turn" breaks)
        repo = os.path.dirname(TOOLS)
        longrun._write({"id": "a", "name": "eval", "command": ["x"], "cwd": repo, "code": repo, "start": time.time(),
                        "pid": os.getpid(), "created": longrun._created(os.getpid())})
        env = {k: v for k, v in os.environ.items() if k != "PYTHONIOENCODING"}

        def hook(payload):
            r = subprocess.run([sys.executable, os.path.join(TOOLS, "longrun.py"), "status", "--stop-hook"], env=env,
                               input=json.dumps(payload, ensure_ascii=False).encode("utf-8"), capture_output=True)
            return r.returncode

        message = {"last_assistant_message": '請按"允許"，指令叫"wait"'}
        self.assertEqual(hook(message), 2)
        self.assertEqual(hook(dict(message, stop_hook_active=True)), 2)  # (every time, 2026-12-04)
        r = subprocess.run([sys.executable, os.path.join(TOOLS, "longrun.py"), "status", "--stop-hook"], env=env,
                           input=b"{not json", capture_output=True)
        self.assertEqual(r.returncode, 2)  # (a payload it cannot read does not let the turn end)

    def test_several_runs_end_at_the_first_failure_not_the_largest(self):
        # (findings #482 / #483: a failure is told at once; the first one, not the largest code)
        self.ended("a", 1)
        self.ended("b", 3)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(longrun.wait(["a", "b"], poll=0.1), 1)
        self.record("c", self.root, ended=False)
        out = io.StringIO()
        started = time.time()
        with contextlib.redirect_stdout(out):
            self.assertEqual(longrun.wait(["a", "c"], poll=0.1), 1)
        self.assertLess(time.time() - started, 5)
        self.assertIn("py -3 tools/longrun.py wait c", out.getvalue())

    def test_an_id_given_twice_is_waited_for_once(self):
        # (findings #481: `wait a a` never ended)
        self.ended("a", 0)
        out = io.StringIO()
        started = time.time()
        with contextlib.redirect_stdout(out):
            self.assertEqual(longrun.wait(["a", "a"], poll=0.1), 0)
        self.assertLess(time.time() - started, 5)

    def test_start_records_the_exit_and_writes_the_log_lines_once(self):
        log = os.path.join(self.tmp, "run.log")
        code, out = self.start([sys.executable, "-c", "print('one'); print('two'); raise SystemExit(3)"], log)
        self.assertEqual(code, 3)
        with open(log, "rb") as f:
            self.assertEqual(f.read(), b"one\ntwo\n")
        (run,) = longrun._runs()
        self.assertEqual(run["exit"], 3)
        self.assertIn("end", run)


if __name__ == "__main__":
    unittest.main()
