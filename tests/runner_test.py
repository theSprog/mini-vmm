#!/usr/bin/env python3
"""Tests of the test runner: the hang watcher, the slots of the machine and the summary."""

import contextlib
import io
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

import machine_slots
import mutate
import run
import watch

TESTS = Path(__file__).resolve().parent
ALL, SOME = machine_slots.ALL, machine_slots.SUITE

SPINNER = r"""
#define _GNU_SOURCE
#include <pthread.h>
#include <unistd.h>
volatile int stop;
void spin_here(void) { while (!stop) ; }
static void *waiter(void *p) { pthread_setname_np(pthread_self(), "waiter"); for (;;) pause(); }
int main(void) { pthread_t t; pthread_create(&t, 0, waiter, 0); spin_here(); }
"""


def alive(pid):
    s = watch.stat_fields(f"/proc/{pid}/stat")
    return s is not None and s[0] != "Z"


class Dir(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.dir)
        # 自己的一套名额：外面那一轮已经给这个测试拿了，沿用的话里面启动的就都不等了；单独运行时
        # 也不用为几个很小的脚本去排整台机器的队
        held = mock.patch.dict(os.environ)
        held.start()
        self.addCleanup(held.stop)
        os.environ.pop(machine_slots.HELD, None)
        path = mock.patch.object(machine_slots, "PATH", str(self.dir / "slot"))
        path.start()
        self.addCleanup(path.stop)


class Watch(Dir):
    def watch(self, script, limit, **kw):
        out = bytearray()
        rc, hung = watch.run(["bash", "-c", script, "suite", str(self.dir)], os.environ, limit,
                             str(self.dir / "report"), out.extend, **kw)
        return rc, hung, out.decode()

    def test_output_and_exit_code(self):
        self.assertEqual(self.watch("echo a; echo b >&2; exit 3", 30), (3, False, "a\nb\n"))

    def test_large_output_is_complete(self):
        rc, hung, out = self.watch("seq 200000", 30)
        self.assertEqual((rc, hung, out.count("\n")), (0, False, 200000))

    def test_killed_command(self):
        self.assertEqual(self.watch("kill -9 $$", 30)[:2], (137, False))

    def test_slow_but_printing_is_not_hung(self):
        rc, hung, out = self.watch("for i in 1 2 3 4 5 6; do echo $i; sleep 0.5; done", 2)
        self.assertEqual((rc, hung, len(out.split())), (0, False, 6))

    def test_note_before_the_limit(self):
        notes = []
        self.watch("sleep 1.5; echo x", 30, note_every=1, on_note=notes.append)
        self.assertEqual(len(notes), 1)

    def test_background_process_does_not_delay_the_end(self):
        t = time.monotonic()
        rc, hung, out = self.watch("setsid sleep 60 & echo $!", 30)
        self.assertEqual((rc, hung), (0, False))
        self.assertLess(time.monotonic() - t, 10)
        self.assertFalse(alive(int(out)))

    def test_a_killed_daemon_goes_away(self):
        # 脚本常用 kill -0 等一个后台服务消失。服务自己脱离了脚本，由谁来收尸不归脚本管
        rc, hung, out = self.watch(
            'sh -c "sleep 73 >/dev/null & echo \\$! > $1/pid"; p=$(cat "$1/pid"); kill -9 $p; '
            'while kill -0 $p 2>/dev/null; do sleep 0.02; done; echo gone', 5)
        self.assertEqual((rc, hung, out), (0, False, "gone\n"))

    def test_hang_leaves_a_report_and_no_processes(self):
        (self.dir / "s.c").write_text(SPINNER)
        subprocess.run(["cc", "-g", "-O0", "-pthread", "-w", "-o", "spinner", "s.c"], cwd=self.dir, check=True)
        # 三种难找的后代：命令替换里的、换了会话的、user namespace 里的
        rc, hung, out = self.watch(
            'echo START; setsid sleep 71 & unshare -rn sleep 72 & x="$("$1/spinner")"; '
            'echo "SUITE-GOES-ON-$?"', 2)
        self.assertTrue(hung)
        self.assertIn("START", out)
        self.assertIn("SUITE-GOES-ON-143", out)     # 被测程序先停，suite 还有机会报告
        report = (self.dir / "report").read_text()
        self.assertRegex(report, r"spinner\s+R\s+cpu\s+[1-9]\d*%")
        self.assertRegex(report, r"waiter\s+S\s+cpu\s+0%\s+wchan ")
        self.assertIn("sleep 71", report)
        if shutil.which("gdb"):
            self.assertIn("spin_here", report)
            self.assertIn("in waiter", report)
        for p in filter(str.isdigit, os.listdir("/proc")):
            cmd = watch.read(f"/proc/{p}/cmdline").split(b"\0")
            self.assertFalse(cmd[0] == b"sleep" and cmd[1] in (b"71", b"72") and alive(p), cmd)
            self.assertNotIn(str(self.dir / "spinner").encode(), cmd)

    def test_nested_watchers_see_the_inner_processes(self):
        inner = (f"import sys; sys.path.insert(0, {str(TESTS)!r}); import os, watch; "
                 f"watch.run(['sleep', '74'], os.environ, 60, {str(self.dir / 'inner')!r}, print)")
        (self.dir / "inner.py").write_text(inner)
        self.assertTrue(self.watch(f"exec {sys.executable} $1/inner.py", 2)[1])
        self.assertIn("sleep 74", (self.dir / "report").read_text())


class Slots(Dir):
    def setUp(self):
        super().setUp()
        self.env = {k: v for k, v in os.environ.items() if k != machine_slots.HELD} | {"TMPDIR": str(self.dir)}

    def start(self, n, script):
        p = subprocess.Popen([sys.executable, str(TESTS / "machine_slots.py"), "-n", str(n), "sh", "-c", script],
                             cwd=self.dir, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.addCleanup(lambda: (p.wait(20), p.stdout.close(), p.stderr.close()))
        return p

    def wait_for(self, path):
        deadline = time.monotonic() + 20        # 兜子进程起不来
        while not (self.dir / path).exists():
            self.assertLess(time.monotonic(), deadline, f"{path} did not appear")
            time.sleep(0.02)

    def hold(self, n, name):
        p = self.start(n, f"touch {name}; until [ -e go-{name} ]; do sleep 0.02; done; echo {name} >> order")
        self.wait_for(name)
        return p

    def test_there_are_no_more_than_the_machine_has(self):
        a = self.hold(1, "a")
        b = self.hold(machine_slots.ALL - 1, "b")       # 合起来正好用完，互相不等
        c = self.start(1, "echo c >> order")
        self.assertIn(f"waiting for 1 of the {machine_slots.ALL} slots", c.stderr.readline())
        self.assertIn("machine_slots.py -n", c.stderr.readline())
        (self.dir / "go-b").touch()
        for p in (b, c):
            p.communicate(timeout=20)
        (self.dir / "go-a").touch()
        a.communicate(timeout=20)
        self.assertEqual((self.dir / "order").read_text().split(), ["b", "c", "a"])

    def test_one_that_needs_all_goes_before_later_ones(self):
        first = self.hold(1, "first")
        everything = self.start("all", "echo all >> order")
        # 它打印“在等谁”时已经排上队了
        self.assertIn("waiting for", everything.stderr.readline())
        late = self.start(1, "echo late >> order")
        self.assertIn("waiting for", late.stderr.readline())
        (self.dir / "go-first").touch()
        for p in (first, everything, late):
            p.communicate(timeout=20)
        self.assertEqual((self.dir / "order").read_text().split(), ["first", "all", "late"])

    def test_nested_use_does_not_wait_for_itself(self):
        p = self.start("all", f"{sys.executable} {TESTS}/machine_slots.py -n all echo inner")
        self.assertEqual(p.communicate(timeout=20)[0], "inner\n")

    def test_a_killed_holder_gives_them_back(self):
        holder = self.start("all", "echo $$; exec sleep 20")
        pid = int(holder.stdout.readline())
        holder.kill()       # 它启动的命令还活着，但名额不属于那条命令
        self.assertEqual(self.start("all", "exit 5").wait(10), 5)
        os.kill(pid, 9)

    def test_a_killed_waiter_leaves_the_queue(self):
        holder = self.hold(1, "holder")
        waiter = self.start("all", "echo never")
        waiter.stderr.readline()
        waiter.kill()
        self.assertEqual(self.start(1, "exit 5").wait(10), 5)
        (self.dir / "go-holder").touch()
        holder.communicate(timeout=20)


class Runner(Dir):
    def setUp(self):
        super().setUp()
        for name, value in (("LOGS", self.dir), ("DURATIONS", self.dir / "durations.json"),
                            ("FAILURES", self.dir / "failures"), ("ROOT", self.dir),
                            ("VMM", self.dir / "vmm")):
            self.addCleanup(setattr, run, name, getattr(run, name))
            setattr(run, name, value)

    def suites(self, **scripts):
        made = []
        for name, (body, slots) in scripts.items():
            f = self.dir / f"{name}.sh"
            f.write_text(f'source "{TESTS}/lib.sh"\ncd {self.dir}\nauto_tests() {{\n{body}\n}}\noffline_main "$@"\n')
            made.append(run.Suite(f, "", False, slots=slots))
        return made

    def run_all(self, suites, hang_after=30):
        out = io.TextIOWrapper(io.BytesIO(), encoding="utf-8")
        with contextlib.redirect_stdout(out):
            results = run.run_all(suites, hang_after)
            rc = run.summarize(suites, results, 0)
        out.flush()
        return rc, {n: r.status for n, r in results.items()}, out.buffer.getvalue().decode()

    def test_every_verdict_reaches_the_summary(self):
        rc, status, out = self.run_all(self.suites(
            good=('run_case "one" true; expect_rc 0; end_case', SOME),
            skips=('skip_case "needs a thing" "install the thing"', SOME),
            bad=('run_case "two" echo hello; expect_has "bye"; end_case', SOME),
            dies=("exit 9", SOME)))
        self.assertEqual(rc, 1)
        self.assertEqual(status, {"good": "PASS", "skips": "PASS", "bad": "FAIL", "dies": "FAIL"})
        self.assertIn("skipped in skips: needs a thing: install the thing", out)
        self.assertIn("two: 输出里没找到: bye", out)
        self.assertIn("exit code 9", out)
        self.assertIn("4 suites in 0 s: 2 passed, 2 failed, 0 skipped", out)

    def test_all_passed(self):
        rc, _, out = self.run_all(self.suites(good=('run_case "one" true; expect_rc 0; end_case', SOME)))
        self.assertEqual(rc, 0, out)

    def test_hung_suite_fails(self):
        rc, status, out = self.run_all(self.suites(stuck=('run_case "x" sleep 75; end_case', SOME)), hang_after=1)
        self.assertEqual((rc, status), (1, {"stuck": "HUNG"}))
        kept, = self.kept("stuck")
        self.assertIn(f"see failures/stuck/{kept.name}/hang", out)
        self.assertIn("sleep 75", (kept / "hang").read_text())
        self.assertIn("x", (kept / "log").read_text())

    def test_waiting_for_slots_is_not_hanging(self):
        waits = 'run_case "x" sleep 2; expect_rc 0; end_case'
        self.assertEqual(self.run_all(self.suites(waits=(waits, 0)), hang_after=1)[1], {"waits": "PASS"})

    def kept(self, name):
        return sorted((self.dir / "failures" / name).glob("*"))

    def test_a_failure_survives_the_runs_after_it(self):
        flaky = self.suites(flaky=('run_case "two" cat state; expect_has "fine"; end_case', SOME))
        (self.dir / "state").write_text("the evidence")
        rc, _, out = self.run_all(flaky)
        first, = self.kept("flaky")
        self.assertIn(f"see failures/flaky/{first.name}/log", out)
        (self.dir / "state").write_text("fine")
        self.assertEqual(self.run_all(flaky)[0], 0)
        self.assertEqual(self.kept("flaky"), [first])       # 通过的运行不留东西，也不删
        self.assertEqual(sorted(p.name for p in first.iterdir()), ["01.txt", "log"])
        for p in first.iterdir():
            self.assertIn("the evidence", p.read_text())

    def test_old_failures_are_dropped(self):
        for n in range(run.KEEP_FAILURES + 2):
            (self.dir / "failures" / "bad" / f"20000101-0000{n:02}-1").mkdir(parents=True)
        self.run_all(self.suites(bad=("exit 9", SOME)))
        kept = self.kept("bad")
        self.assertEqual(len(kept), run.KEEP_FAILURES)
        self.assertEqual(kept[0].name, "20000101-000003-1")
        self.assertTrue((kept[-1] / "log").exists())

    def test_a_suite_does_not_pass_its_directory_on(self):
        # negctl 这样的 suite 会再启动别的 suite，它们的失败不属于这一次运行
        self.run_all(self.suites(outer=('run_case "env" env; expect_has "nowhere"; end_case', SOME)))
        self.assertNotIn("TEST_FAIL_DIR", (self.kept("outer")[0] / "01.txt").read_text())

    def test_a_build_during_the_run_spoils_it(self):
        (self.dir / "vmm").write_text("old")
        builds = 'echo {} > vmm; run_case "one" true; expect_rc 0; end_case'
        rc, status, out = self.run_all(self.suites(
            same=("printf old > vmm", ALL), builds=(builds.format("new"), ALL), later=(builds.format("old"), ALL)))
        self.assertEqual((rc, status), (1, {"same": "PASS", "builds": "FAIL", "later": "FAIL"}))
        self.assertRegex(out, r"builds .*vmm was replaced while it ran")
        self.assertRegex(out, r"later .*not started: vmm was replaced during this run")

    def test_not_enough_space(self):
        self.assertIsNone(run.missing_space([(self.dir, 0)]))
        short = run.missing_space([(self.dir, 0), (self.dir, 1 << 40)])
        self.assertRegex(short, rf"^{self.dir} has \d+ MiB free, the tests need {1 << 40} MiB")
        self.assertEqual(short.count("\n"), 0)

    def test_nothing_starts_without_space(self):
        # 一个真的写满的文件系统，在自己的 namespace 里
        script = (f"mount -t tmpfs -o size=1m none {self.dir} && "
                  f"TMPDIR={self.dir} {machine_slots.HELD}=1 {sys.executable} {TESTS}/run.py grun")
        p = subprocess.run(["unshare", "-rm", "sh", "-c", script], capture_output=True, text=True)
        self.assertEqual((p.returncode, p.stdout), (2, ""), p.stderr)
        self.assertIn(f"{self.dir} has 1 MiB free", p.stderr)

    def test_alone_means_alone(self):
        # 两个并行的互相等对方出现；单独跑的看不到任何别的 suite 在场
        quiet = 'run_case "nobody here" sh -c "! ls in.*"; expect_rc 0; end_case'
        rc, status, out = self.run_all(self.suites(
            quiet=(quiet, ALL), a=("touch in.a; until [ -e met ] || [ -e in.b ]; do sleep 0.02; done; touch met; rm in.a", 1),
            b=("touch in.b; until [ -e met ] || [ -e in.a ]; do sleep 0.02; done; touch met; rm in.b", 1)))
        self.assertEqual(rc, 0, out)
        self.assertEqual(list(status)[-1], "quiet")

    def test_a_suite_describes_itself(self):
        def suite(text):
            f = self.dir / "e2e" / "x.sh"
            f.parent.mkdir(exist_ok=True)
            f.write_text("#!/usr/bin/env bash\n" + text)
            return run.read_suite(f, True)

        s = suite("# tests/e2e/x.sh — what it checks\n#\nset -u\n")
        self.assertEqual((s.name, s.desc, s.e2e, s.slots, s.default), ("x", "what it checks", True, SOME, True))
        self.assertEqual(suite("# tests/e2e/x.sh — d\n# suite: alone\n").slots, ALL)
        self.assertEqual(suite("# tests/e2e/x.sh — d\n# suite: takes slots itself\n").slots, 0)
        self.assertFalse(suite("# tests/e2e/x.sh — d\n# suite: not in the default set\n").default)
        # 写错时要报出来：漏掉的 alone 只会表现成偶尔失败
        for bad in ("# tests/e2e/y.sh — d\n", "# x\n", "# tests/e2e/x.sh — d\n# suite: alnoe\n"):
            with self.assertRaisesRegex(SystemExit, "x.sh: "):
                suite(bad)

    def test_names_are_unique(self):
        self.assertEqual(len(run.BY_NAME), len(run.SUITES))
        self.assertFalse(run.BY_NAME.keys() & run.GROUPS.keys())


class MakeTest(unittest.TestCase):
    """`make test NAME` runs what was asked for or nothing."""

    def make(self, *goals):
        return subprocess.run(["make", "-n", "test", *goals], cwd=run.ROOT, text=True,
                              capture_output=True, env=dict(os.environ, MAKEFLAGS=""))

    def test_a_wrong_name_starts_nothing(self):
        # src 是真实存在的目录，make 会把它当成已经做好的目标
        for goals in (["unti"], ["unit", "unti"], ["src"]):
            r = self.make(*goals)
            self.assertNotEqual(r.returncode, 0, goals)
            self.assertIn(f"no such suite: {goals[-1]}", r.stderr)
            self.assertNotIn("run.py", r.stdout)

    def test_names_reach_the_runner(self):
        for goals in ([], ["unit", "smp"], ["all"]):
            r = self.make(*goals)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn(" ".join(["./tests/run.py", *goals]), r.stdout)


class MonitorClient(Dir):
    """A reply that is cut off is not a success; an ERR that arrived is an answer."""

    def client(self, answers, step):
        path = str(self.dir / "mon")

        def serve():
            conn, _ = server.accept()
            with conn, conn.makefile("r") as lines:
                for a in answers:
                    lines.readline()
                    conn.sendall(a)

        with socket.socket(socket.AF_UNIX) as server:
            server.bind(path)
            server.listen(1)
            t = threading.Thread(target=serve)
            t.start()
            r = subprocess.run([sys.executable, run.ROOT / "tests/monitor_client.py", path, step],
                               text=True, capture_output=True, timeout=60)
            t.join()
        os.unlink(path)
        return r.returncode

    def test_exit_code(self):
        self.assertEqual(self.client([b"  half\n"], "info status"), 3)
        self.assertEqual(self.client([b"OK\n", b""], "@repeat:2:info status"), 3)
        self.assertEqual(self.client([b"ERR no such command\n"], "bogus"), 0)
        self.assertEqual(self.client([b"OK\n", b"ERR no\n"], "@repeat:2:info status"), 0)


class MutantVerdict(Dir):
    """A mutant is caught when a test always notices it, not when it does so by luck."""

    def judge(self, script, repeat=6):
        (self.dir / "t.py").write_text(script)
        (self.dir / "source").write_text("right")
        m = mutate.Mutant("set", "name", "contract", "source", "right", "wrong", tests=["t.py"])
        return mutate.judge_mutant(m, self.dir, repeat)

    def test_always_red(self):
        r = self.judge("print('FAIL: x'); raise SystemExit(open('source').read() == 'wrong')")
        self.assertEqual(r.status, "CAUGHT", r)

    def test_red_by_luck(self):
        # 恰好一次运行建得成这个目录，只有它是绿的
        r = self.judge("import os\ntry: os.mkdir('first')\n"
                       "except FileExistsError: print('FAIL: x'); raise SystemExit(1)")
        self.assertEqual(r.status, "LUCKY", r)
        self.assertIn("in 5 of 6 runs", r.detail)

    def test_never_red(self):
        self.assertEqual(self.judge("").status, "ESCAPED")

    def test_crash_is_no_verdict(self):
        self.assertEqual(self.judge("raise SystemExit(3)").status, "BAD-RED")

    def test_red_baseline_by_luck(self):
        # 没改过的测试偶尔失败，变异体就算每次都红也说明不了什么
        tree = self.dir / "root"
        tree.mkdir()
        (tree / "t.py").write_text("import os\ntry: os.mkdir('first')\nexcept FileExistsError: pass\n"
                                   "else: print('FAIL: x'); raise SystemExit(1)")
        old = mutate.ROOT, mutate.COPY_PATHS
        self.addCleanup(lambda: (setattr(mutate, "ROOT", old[0]), setattr(mutate, "COPY_PATHS", old[1])))
        mutate.ROOT, mutate.COPY_PATHS = tree, ["t.py"]
        err = io.StringIO()
        with contextlib.redirect_stderr(err), self.assertRaises(SystemExit):
            mutate.baseline(["t.py"], [], self.dir / "scratch", 2, 6)
        self.assertIn("exit 1 in 1 of 6 runs", err.getvalue())


if __name__ == "__main__":
    unittest.main()
