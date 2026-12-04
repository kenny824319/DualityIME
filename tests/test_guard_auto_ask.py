"""The user's call (2026-11-29: "git branch -d 與 git apply 改成能用詢問的，讓我遠端可以按"): git apply and git branch -d
ask even in a mode without prompts of its own (auto), so the user answers the prompt, from the phone too; every other
git write is still blocked there (.claude/hooks/guard_bash.py decide)."""
import importlib.util
import unittest
from pathlib import Path

HOOK = Path(__file__).resolve().parents[1] / ".claude" / "hooks" / "guard_bash.py"


def load():
    spec = importlib.util.spec_from_file_location("guard_bash_under_test", HOOK)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class AutoAskGitTest(unittest.TestCase):
    def setUp(self):
        self.guard = load()

    def kind(self, command, unattended=True):
        decision = self.guard.decide(command, "push", unattended)
        return decision[0] if decision else None

    def test_apply_and_delete_ask_without_prompts_of_their_own(self):
        for command in ("git apply C:/Users/you/scratchpad/stale_branches.patch",
                        "git branch -d feat/24-zai feat/68-esc feature/96-down-trailing-mark",
                        "git branch --delete feat/x"):
            self.assertEqual(self.kind(command), "ask", command)

    def test_archive_merge_deploy_and_stopping_ask_without_prompts_of_their_own(self):
        # (the user 2026-11-29: "git archive 與 mkdir的指令也讓我能遠端按", "部屬之類的也是要我下指令", "taskkill ... 我也需要遠端你問我")
        for command in ("git archive 0fb62c8 engine data | tar -x -C C:/Users/you/scratchpad/v331",
                        "mkdir -p C:/Users/you/scratchpad/v331 && git archive 0fb62c8 engine data | tar -x -C "
                        "C:/Users/you/scratchpad/v331",
                        "git merge feat/108-spaced-single", "git merge --no-ff feat/x",
                        'cmd //c "cpp\\deploy.cmd"', "cpp\\register.cmd",
                        "taskkill /IM DualityIMEEngine.exe /F", "Stop-Process -Name DualityIMEEngine"):
            self.assertEqual(self.kind(command), "ask", command)
            self.assertEqual(self.kind(command, unattended=False), "ask", command)
        self.assertIsNone(self.kind("mkdir -p C:/Users/you/scratchpad/v331"))  # (mkdir alone runs as before)

    def test_the_hooks_settings_into_the_private_repo_ask(self):
        # (the user 2026-11-29 「改成跳確認」; the internal files run unasked as before)
        for command in ("git priv add -f .claude/settings.local.json", "git priv add -A -- .claude/settings.local.json"):
            self.assertEqual(self.kind(command), "ask", command)
        for command in ("git priv add -f .claude/settings.json", "git priv add -f .claude/settings.local.json README.md",
                        "git priv push --force"):
            self.assertEqual(self.kind(command), "block", command)
        for command in ("git priv add -A -- CLAUDE.md docs/status.md", "git priv commit -m ' * 待辦：x'", "git priv push"):
            self.assertIsNone(self.kind(command), command)

    def test_every_other_git_write_is_still_blocked(self):
        for command in ("git branch -D feat/x",  # (-D deletes a branch not merged)
                        "git branch -d -f feat/x",
                        "git reset --hard",
                        "git apply x.patch && git reset --hard HEAD~1",  # (one write that does not ask: all blocked)
                        "git checkout -- a.txt",
                        "git branch -m old new"):
            self.assertEqual(self.kind(command), "block", command)

    def test_with_prompts_both_ask_as_ever(self):
        for command in ("git apply x.patch", "git branch -d feat/x", "git branch -D feat/x"):
            self.assertEqual(self.kind(command, unattended=False), "ask", command)

    def test_bundled_and_abbreviated_branch_options_read_as_git_reads_them(self):
        # (findings #351: -df, -qD, --del --forc, -Mf, --mov ran unasked as "creating a branch" and deleted or moved one)
        for command in ("git branch -df x", "git branch -qD x", "git branch --del --forc x", "git branch -Mf a b",
                        "git branch --mov a b", "git branch -dr x"):
            self.assertEqual(self.kind(command, unattended=False), "ask", command)
            self.assertEqual(self.kind(command), "block", command)
        self.assertEqual(self.kind("git branch --del feat/x"), "ask")  # (git takes --del for --delete)
        for command in ("git branch feat/new", "git branch feat/new develop", "git branch --merged develop",
                        "git branch -vv", "git branch --list 'feat*'"):
            self.assertIsNone(self.kind(command), command)  # (creating one and listing run as before)

    def test_only_what_the_prompt_shows_asks(self):
        # (findings #353: a word the shell turns into an option, xargs adding words, an encoded script - blocked)
        import base64
        encoded = base64.b64encode("git apply x.patch".encode("utf-16-le")).decode()
        for command in ("git branch -d $F x", "git branch -d \\-\\-force x", "echo --force x | xargs git branch -d y",
                        f"powershell -EncodedCommand {encoded}"):
            self.assertEqual(self.kind(command), "block", command)
        for command in ("git -C sub apply x.patch", 'bash -c "git apply x.patch"',
                        "git switch develop && git branch -d feat/x"):
            self.assertEqual(self.kind(command), "ask", command)


class GuardWriteAndDeleteAskTest(unittest.TestCase):
    """The user's call (2026-11-29): deleting files and writing to the guards (hooks, scripts, settings, the push audit's
    exceptions) ask even in auto mode - the user answers from the phone; git's own files and the full check's record
    are never written from the shell."""

    def setUp(self):
        self.guard = load()

    def kind(self, command, unattended=True):
        decision = self.guard.decide(command, "push", unattended)
        return decision[0] if decision else None

    def test_deleting_files_asks_without_prompts_of_their_own(self):
        for command in ("rm C:/Users/you/scratchpad/a.txt", "rm -rf out/tmp", "del x.txt"):
            self.assertEqual(self.kind(command), "ask", command)

    def test_a_write_to_the_guards_asks(self):
        for command in ("cp .claude/hooks/guard_bash.py C:/Users/you/scratchpad/g.py",
                        "cp C:/Users/you/scratchpad/g.py .claude/hooks/guard_bash.py",
                        "cat C:/Users/you/scratchpad/x > .claude/push-audit-allow.txt"):
            self.assertEqual(self.kind(command), "ask", command)
            self.assertEqual(self.kind(command, unattended=False), "ask", command)

    def test_git_internals_and_the_check_record_stay_blocked(self):
        for command in ("echo x > .git/config", "cp a.json .claude/last-check.json",
                        "cp .claude/hooks/git/pre-push .git/hooks/pre-push",
                        "git -c core.hooksPath=/dev/null commit -m x",
                        # (findings #364: however the path is spelled, and the .claude folder itself)
                        "cp a.json .claude/./last-check.json", "cp a.json .claude//last-check.json",
                        "cp a.json .claude/hooks/../last-check.json", "mv C:/x/last-check.json .claude",
                        "cp -r C:/x/.claude .", "tar -xf a.tar -C .claude"):
            self.assertEqual(self.kind(command), "block", command)
            self.assertEqual(self.kind(command, unattended=False), "block", command)


class BackgroundPythonTest(unittest.TestCase):
    """The user 2026-12-04 (「讓 hook 也追蹤直接在背景跑的工作，或規定長時間量測一律走 longrun」 - 「都做」, all background
    Python): a Python command run in the background goes through tools/longrun.py, whose run survives a Claude Code restart
    and which the Stop hook follows; tests and longrun.py itself may run there."""

    def setUp(self):
        self.guard = load()

    def kind(self, command, background=True):
        decision = self.guard.decide(command, "push", False, background)
        return decision[0] if decision else None

    def test_a_script_in_the_background_is_blocked_naming_longrun(self):
        for command in ("DUALITYIME_LM_WORK=C:/x py -3 docs/superpowers/items/48/gate4_weight_sens.py g4a 2>&1 | tail -7",
                        "cd /c/Users/you && py -3 docs/superpowers/items/48/gate4_zai_features.py --model m --out o",
                        "python tools/lm/evaluate_lm.py --tier plus",
                        "timeout 600 python3 -c \"import time; time.sleep(500)\"",
                        "py -3 -m tools.something"):
            decision = self.guard.decide(command, "push", False, True)
            self.assertEqual(decision and decision[0], "block", command)
            self.assertIn("longrun.py start", decision[1], command)

    def test_longrun_tests_and_other_programs_run_in_the_background(self):
        for command in ("py -3 tools/longrun.py wait 20261204-192912-24480 2>&1 | tail -8",
                        "for id in a b; do py -3 tools/longrun.py wait $id 2>&1 | tail -1; done",
                        "W=C:/x; DUALITYIME_LM_WORK=$W py -3 tools/longrun.py start --name n --log l -- py -3 docs/a.py --x",
                        "py -3 -m unittest tests.test_engine 2>&1 | tail -4",
                        "\"C:/Program Files/Git/usr/bin/sh.exe\" \"C:/x/codex_queue.sh\" codex_g4diag 2>&1 | tail -3",
                        "cd \"$S\" && powershell -ExecutionPolicy Bypass -File ag_approve.ps1 -ProcId 1 -File r.md"):
            self.assertIsNone(self.kind(command), command)

    def test_what_longrun_starts_options_and_other_pythons(self):
        # (findings #488-#490: a quoted chain after `longrun.py start --` is longrun's; interpreter options with a value
        # and -munittest are not the script; pyw, `uv run` and a longrun.py elsewhere are Python too)
        for command in ('py -3 tools/longrun.py start --name n -- sh -c "py -3 a.py && py -3 b.py"',
                        'py -3 tools/longrun.py start --name n -- cmd /c "py -3 a.py"',
                        "py -3 -X utf8 tools/longrun.py wait 1",
                        "py -3 -W ignore -m unittest tests.test_engine",
                        "py -3 -munittest tests.test_engine"):
            self.assertIsNone(self.kind(command), command)
        for command in ("pyw x.py", "uv run x.py", "py -3 scratch/longrun.py",
                        "py -3 tools/longrun.py wait 1; py -3 docs/a.py"):
            self.assertEqual(self.kind(command), "block", command)

    def test_only_what_comes_out_of_longruns_own_arguments_is_longruns(self):
        # (findings #495: a text match let the same command outside longrun's quotes through, and blocked quoted words)
        for command in ('py -3 tools/longrun.py start --name n -- sh -c "py -3 a.py --note \'two words\'"',
                        'py -3 tools/longrun.py start --name n -- sh -c "py -3 a.py 2>&1 > out.txt"'):
            self.assertIsNone(self.kind(command), command)
        for command in ('py -3 tools/longrun.py start --name n -- sh -c "py -3 a.py" ; py -3 a.py',
                        "py -3 tools/longrun.py start --name n -- python ; python",
                        # (findings #497: a caller whose quoted arguments are not parsed into segments of their own -
                        # pyw, python3.11 - must not leave entries for the same command outside to use)
                        'pyw tools/longrun.py start --name n -- sh -c "py -3 a.py" ; py -3 a.py',
                        'python3.11 tools/longrun.py start --name n -- sh -c "py -3 a.py" ; py -3 a.py'):
            self.assertEqual(self.kind(command), "block", command)
        for command in ('pyw tools/longrun.py start --name n -- sh -c "py -3 a.py"',
                        "python3.11 tools/longrun.py wait 1"):
            self.assertIsNone(self.kind(command), command)
        # (findings #498: an EncodedCommand reopens quotes deeper than segments() goes; longrun's arguments are parsed
        # to the same depth, so no entry is left for the same command outside)
        import base64
        b64 = base64.b64encode("sh -c \"sh -c 'py -3 a.py'\"".encode("utf-16-le")).decode()
        chain = f'py -3 tools/longrun.py start --name n -- sh -c "powershell -EncodedCommand {b64}"'
        self.assertIsNone(self.kind(chain))
        self.assertEqual(self.kind(chain + " ; py -3 a.py"), "block")

    def test_the_same_script_in_the_foreground_is_not_this_rule(self):
        self.assertIsNone(self.kind("py -3 docs/superpowers/items/48/gate4_zai_pick.py f.jsonl", background=False))

    def test_the_hook_reads_run_in_background_from_its_input(self):
        import json
        import subprocess
        import sys
        for background, code in ((True, 2), (False, 0)):
            data = {"tool_input": {"command": "py -3 docs/a.py", "run_in_background": background},
                    "permission_mode": "default"}
            r = subprocess.run([sys.executable, str(HOOK)], input=json.dumps(data).encode("utf-8"), capture_output=True)
            self.assertEqual(r.returncode, code, (background, r.stderr))


if __name__ == "__main__":
    unittest.main()
