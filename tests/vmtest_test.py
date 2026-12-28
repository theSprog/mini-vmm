#!/usr/bin/env python3
"""Tests of the test library: tests/vmtest.py together with the real tools/guest/testagent.c."""

# 不需要 KVM：冒充 VMM 的脚本（FAKE_VMM）在 host 上运行 testagent，用一个伪终端代替串口。
#
# 最要紧的判据是不能假通过：该失败的 suite 写在字符串里真的跑一遍，用 tests/run.py 的正则去认它打印的
# 结果，这正是 make test 和 mutate.py 看见它的方式。

import os
import re
import signal
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from pathlib import Path

import run
import watch

TESTS = Path(__file__).resolve().parent

FAKE_VMM = r"""
import os, pty, re, selectors, socket, subprocess, sys, termios, threading, tty

if "--bad" in sys.argv:
    sys.exit("fake: no such option")
if "--noisy" in sys.argv:
    print("Linux version 1.0")
    sys.exit("fake: no such option")
if not (sockets := re.search(r"path=([^,]+)\.agent", " ".join(sys.argv))):
    sys.exit(0)
master, slave = pty.openpty()
tty.setraw(slave)

def listen(kind):
    return socket.create_server(f"{sockets[1]}.{kind}", family=socket.AF_UNIX)

def boot():
    print("[    0.000000] kernel says hello", flush=True)
    env = dict(os.environ, FAKE_PID=str(os.getpid()))
    return subprocess.Popen([os.environ["TESTAGENT"], os.ttyname(slave)], env=env)

def monitor(command):
    global agent
    if command == "bad":
        return "ERR no such command"
    if command in ("reset", "reset in a frame"):
        agent.kill()
        agent.wait()
        termios.tcflush(slave, termios.TCIOFLUSH)
        if command == "reset in a frame":
            peer.sendall(b"O\1\0\0\0\0\2\0\0cut off")
        agent = boot()
    return f"  you said\n  {command}\nOK"

if not os.environ.get("DEAF"):
    listener = listen("agent")
monitors = listen("monitor")
print("fake: vmm log", file=sys.stderr, flush=True)
def drain_stdin():
    for line in sys.stdin:
        print("fake: stdin " + line.rstrip("\n"), file=sys.stderr, flush=True)
    print("fake: stdin closed", file=sys.stderr, flush=True)
threading.Thread(target=drain_stdin, daemon=True).start()
agent = boot()
if os.environ.get("DEAF"):
    os.read(master, 65536)      # nobody is connected, so the greeting is lost
    listener = listen("agent")
peer, _ = listener.accept()
peer.sendall(b"\xff")           # what the kernel writes when it looks for serial ports
sel = selectors.DefaultSelector()
for f in (master, peer, monitors):
    sel.register(f, selectors.EVENT_READ)
while True:
    for key, _ in sel.select():
        if key.fileobj is peer:
            data = peer.recv(256)
            if not data:
                sys.exit(0)
            os.write(master, data)
        elif key.fileobj is monitors:
            client, _ = monitors.accept()
            client.sendall(monitor(client.recv(256).decode().strip()).encode() + b"\n")
            client.close()
        else:
            peer.sendall(os.read(master, 65536))
"""

PRELUDE = """
import os, sys, time
sys.path.insert(0, {tests!r})
import vmtest
def auto_tests(t):
    t.paths = vmtest.Setup({vmm!r}, "", "", "")
"""


class Library(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.tmp.name)
        agent = cls.dir / "testagent"
        subprocess.run([os.environ.get("CC", "cc"), "-O1", "-g", "-fsanitize=address,undefined", "-o", agent,
                        TESTS.parent / "tools" / "guest" / "testagent.c"], check=True)
        cls.vmm = cls.dir / "vmm"
        cls.vmm.write_text(f"#!{sys.executable}\n{FAKE_VMM}")
        cls.vmm.chmod(0o755)
        cls.env = dict(os.environ, TESTAGENT=str(agent), TEST_FAIL_DIR=str(cls.dir / "failures"))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def suite(self, body, **env):
        """Run a suite; body: what comes after t.paths is set. Returns (exit code, output)."""
        script = self.dir / "suite.py"
        script.write_text(PRELUDE.format(tests=str(TESTS), vmm=str(self.vmm)) +
                          textwrap.indent(textwrap.dedent(body), "    ") +
                          "\nvmtest.suite_main(auto_tests, lambda: None)\n")
        try:
            done = subprocess.run([sys.executable, script, "-a"], env=self.env | env, text=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        except subprocess.TimeoutExpired as e:
            self.fail(f"the suite hangs:\n{(e.stdout or b'').decode(errors='replace')}")
        return done.returncode, done.stdout

    def passes(self, body, **env):
        rc, out = self.suite(body, **env)
        self.assertEqual((rc, run.SUMMARY.findall(out)), (0, [("1", "0", "0")]), out)

    def fails(self, body, why):
        rc, out = self.suite(body)
        self.assertEqual((rc, run.SUMMARY.findall(out)), (1, [("0", "1", "0")]), out)
        self.assertRegex(run.FAILED.findall(out)[0][1], why)
        return out

    # ---- 命令
    def test_streams_and_exit_codes_are_separate(self):
        self.passes("""
            g = t.vmm("g")
            with t.case("a") as c:
                r = g.run("echo out; echo err >&2; exit 3", check=False)
                c.eq("result", (r.rc, r.out, r.err), (3, "out\\n", "err\\n"))
                c.eq("signal", g.run("kill -9 $$", check=False).rc, 137)
                c.has(g.console, "kernel says hello")
                c.has(g.log, "fake: vmm log")
                c.lacks(g.console, "out")
        """)

    def test_a_greeting_that_nobody_heard(self):
        self.passes('g = t.vmm("g")\nwith t.case("a") as c: c.eq("x", g.out("echo x"), "x")', DEAF="1")

    def test_output_is_complete_and_unchanged(self):
        self.passes("""
            g = t.vmm("g")
            with t.case("a") as c:
                c.eq("numbers", g.run("seq 60000").out, "".join(f"{i}\\n" for i in range(1, 60001)))
                c.eq("long command", len(g.out("echo " + "x" * 50000)), 50000)
                c.eq("UTF-8", g.out("printf '\\\\344'; sleep 0.2; printf '\\\\270\\\\255'"), "\\u4e2d")
        """)

    def test_commands_at_the_same_time(self):
        self.passes("""
            g = t.vmm("g")
            with t.case("a") as c:
                first = g.start("echo READY; until [ -e " + str(t.work) + "/go ]; do sleep 0.01; done; echo end")
                first.out.wait("^READY$")
                c.eq("second", g.out("echo second"), "second")
                g.run(f"touch {t.work}/go")
                c.eq("first", first.wait().out, "READY\\nend\\n")
                g.run("sleep 50 & exit 0", timeout=20)
        """)

    def test_stdin_reaches_the_vmm(self):
        self.passes("""
            import subprocess
            g = t.vmm("g", stdin=subprocess.PIPE)
            with t.case("a") as c:
                g.type("hello\\n")
                g.log.wait("^fake: stdin hello$", timeout=10)
                g.proc.popen.stdin.close()
                g.log.wait("^fake: stdin closed$", timeout=10)
        """)

    def test_stdin_is_null_by_default(self):
        self.passes('g = t.vmm("g")\nwith t.case("a") as c: g.log.wait("^fake: stdin closed$", timeout=10)')

    def test_monitor(self):
        self.passes("""
            g = t.vmm("g")
            with t.case("a") as c:
                c.eq("reply", g.monitor("hello"), "you said\\nhello")
                c.eq("error", g.monitor("bad", check=False), "ERR no such command")
        """)
        self.fails('g = t.vmm("g")\nwith t.case("a"): g.monitor("bad")', "g monitor: ERR no such command: bad")

    # ---- 复位
    def test_the_guest_is_usable_after_a_reset(self):
        for reset in ("reset", "reset in a frame"):
            self.passes(f"""
                g = t.vmm("g")
                with t.case("a") as c:
                    g.run("echo before")
                    with g.reboot():
                        g.monitor({reset!r})
                    c.eq("after", g.out("echo after"), "after")
                    c.eq("boots", g.console.text.count("kernel says hello"), 2)
                    with g.reboot():
                        g.monitor("reset")
                    c.eq("after that", g.out("echo after that"), "after that")
            """)

    def test_commands_of_the_old_boot_are_lost_at_once(self):
        start = time.monotonic()
        body = """
            g = t.vmm("g")
            with t.case("a") as c:
                old = g.start("sleep 3")
                with g.reboot():
                    g.monitor("reset")
                old."""
        self.fails(body + "wait()", "g: the guest was reset: \\$ sleep 3")
        self.fails(body + "out.wait('x')", "it ended first")
        self.assertLess(time.monotonic() - start, 30)

    def test_an_unexpected_reset_is_a_failure(self):
        body = """
            g = t.vmm("g")
            g.run("true")
            old = g.start("sleep 3")
            with t.case("a") as c:
                g.monitor("reset")
                """
        self.fails(body + "old.wait()", "g: the guest was reset: ")
        self.fails(body + "try: old.wait()\n                except vmtest.Failed: g.run('true')",
                   "g: the guest was reset: \\$ true")

    def test_a_reset_that_does_not_come(self):
        self.fails('g = t.vmm("g")\nwith t.case("a"):\n    with g.reboot(timeout=0.5): pass',
                   "g: no agent after the reset")
        self.fails('g = t.vmm("g")\nwith t.case("a"):\n    with g.reboot(): g.start("kill -9 $FAKE_PID")',
                   "g: the VMM exited with code -9 after the reset")

    def test_frames_that_arrive_together(self):
        # 转发的进程停着时，两帧都留在 socket 里，它醒来一次读走、一次写给 agent
        self.passes("""
            import signal
            g = t.vmm("g")
            with t.case("a") as c:
                g.run("true")
                g.proc.popen.send_signal(signal.SIGSTOP)
                os.waitid(os.P_PID, g.proc.popen.pid, os.WSTOPPED | os.WNOWAIT)
                both = [g.start(f"echo {i}") for i in (1, 2)]
                g.proc.popen.send_signal(signal.SIGCONT)
                c.eq("output", [b.wait(timeout=10).out for b in both], ["1\\n", "2\\n"])
        """)

    # ---- 失败要看得见
    def test_a_refused_command_line(self):
        self.passes('with t.case("a") as c: c.refuses("no such option", "--bad")')
        self.fails('with t.case("a") as c: c.refuses("something else", "--bad")', "not in vmm stderr: something else")
        self.fails('with t.case("a") as c: c.refuses("", "--good")', "exit code: got 0, want 1")
        self.fails('with t.case("a") as c: c.refuses("no such option", "--noisy")',
                   r"stdout: got 'Linux version 1\.0")

    def test_a_failing_command_fails_the_case(self):
        self.fails('g = t.vmm("g")\nwith t.case("a"): g.run("echo why >&2; false")', "g: exit code 1: ")

    def test_failed_checks_go_on(self):
        out = self.fails('with t.case("a") as c:\n    c.eq("one", 1, 2)\n    c.has("abc", "x")', "one: got 1, want 2")
        self.assertIn("FAIL not in the output: x", out)

    def test_an_error_in_the_suite_is_a_failure(self):
        self.fails('with t.case("a"): undefined', "Traceback")
        self.fails('g = t.vmm("g")\ng.run("false")', "g: exit code 1")

    def test_a_dead_guest_is_reported_at_once(self):
        start = time.monotonic()
        out = self.fails('g = t.vmm("g")\nwith t.case("a"): g.run("kill -9 $FAKE_PID; sleep 100")',
                         "g: the VMM exited with code -9: ")
        self.fails('g = t.vmm("g")\nwith t.case("a"): g.start("kill -9 $FAKE_PID; sleep 100").out.wait("x")',
                   "it ended first")
        self.assertLess(time.monotonic() - start, 30, out)

    def test_a_vmm_that_does_not_start_is_reported_at_once(self):
        start = time.monotonic()
        self.fails('g = t.vmm("g", wrap=["false"])\nwith t.case("a"): g.run("true")',
                   "g: the VMM exited with code 1 during boot")
        self.assertLess(time.monotonic() - start, 30)

    def test_timeout(self):
        self.fails('g = t.vmm("g")\nwith t.case("a"): g.run("sleep 100", timeout=0.5)', "g: still running after 0.5 s")
        self.fails('g = t.vmm("g")\nwith t.case("a"): g.console.wait("never", timeout=0.5)', "waited 0.5 s")

    def test_the_transcript_is_kept(self):
        out = self.fails('g = t.vmm("g")\n'
                         'with t.case("a") as c: c.eq("x", g.out("echo seen; printf unfinished"), "")', "x: got")
        path = re.search(r"since the start saved to (\S+)", out)[1]
        text = Path(path).read_text()
        for line in ("case: a", "g #1: $ echo seen", "g #1: seen\n", "g #1: unfinished\n", "g #1: rc=0",
                     "g: [    0.000000] kernel says hello", "g stderr: fake: vmm log"):
            self.assertIn(line, text)

    def test_stop_on_fail_ends_the_suite_with_a_summary(self):
        rc, out = self.suite('with t.case("one x") as c: c.fail("no")\nwith t.case("two"): pass', STOP_ON_FAIL="x")
        self.assertEqual((rc, run.SUMMARY.findall(out)), (1, [("0", "1", "0")]), out)

    # ---- 清理
    def test_nothing_is_left_behind(self):
        body = """
            ns = vmtest.Netns(t)
            ns.run("sh", "-c", "sleep 77 > /dev/null 2>&1 &")
            t.start("sleep", "sleep", "77")
            t.vmm("g").wait_boot()
            print("WORK", t.work, flush=True)
        """
        rc, out = self.suite(body, LEFT="behind")
        self.assertEqual(rc, 0, out)
        self.assertFalse(Path(re.search(r"^WORK (.*)", out, re.M)[1]).exists())
        self.assert_no_process(b"LEFT=behind")

    def test_namespaces_end_with_a_killed_suite(self):
        self.suite("""
            ns = vmtest.Netns(t)
            ns.run("sh", "-c", "sleep 78 > /dev/null 2>&1 &")
            os.kill(os.getpid(), 9)
        """, KILLED="suite")
        self.assert_no_process(b"KILLED=suite")

    def assert_no_process(self, mark):
        def left():
            return [p for p in os.listdir("/proc") if p.isdigit() and mark in watch.read(f"/proc/{p}/environ")]

        deadline = time.monotonic() + 10    # 内核收走一个 pid namespace 是异步的
        while left() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual([watch.read(f"/proc/{p}/cmdline") for p in left()], [])


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    # 库坏得厉害时每个用例都要等到时限，全部等完说明不了更多
    unittest.main(failfast=True)
