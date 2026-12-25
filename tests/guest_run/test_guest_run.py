#!/usr/bin/env python3
"""tools/guest_run/ 里纯逻辑部分的单元测试：判定、KTAP、同步点事件、内核配置检查。

不起 guest。被测目录可以用环境变量 GUEST_RUN_DIR 换掉。
"""

import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.environ.get("GUEST_RUN_DIR") or
                os.path.join(HERE, "..", "..", "tools", "guest_run"))

import events  # noqa: E402
import guest_run  # noqa: E402
import kernel  # noqa: E402
import ktap  # noqa: E402
import verdict  # noqa: E402

BOOT = "[    0.000000] Linux version 1.0\n"


def facts(**kw):
    base = dict(console=BOOT, result=(0, 0, 0))
    base.update(kw)
    return verdict.Facts(**base)


class Reports(unittest.TestCase):
    def found(self, line):
        return verdict.find_reports("[   12.345678] %s\n" % line)

    def test_kernel_reports(self):
        for line in (
                "BUG: KASAN: slab-out-of-bounds in f+0x1/0x2",
                "watchdog: BUG: soft lockup - CPU#1 stuck for 22s! [sh:42]",
                "BUG: kernel NULL pointer dereference, address: 0000000000000000",
                "Oops: general protection fault, probably for non-canonical address",
                "kernel BUG at mm/slub.c:1!",
                "Unable to handle kernel paging request",
                "WARNING: CPU: 0 PID: 1 at kernel/a.c:2 f+0x1/0x2",
                "WARNING: kernel/a.c:43 at f+0x23/0x40, CPU#0: insmod/58",
                "WARNING: possible circular locking dependency detected",
                "WARNING: suspicious RCU usage",
                "DEBUG_LOCKS_WARN_ON(1)",
                "INFO: trying to register non-static key.",
                "UBSAN: array-index-out-of-bounds in a.c:1:2",
                "INFO: task kworker/0:1:9 blocked for more than 120 seconds.",
                "rcu: INFO: rcu_preempt detected stalls on CPUs/tasks:",
                "Kernel panic - not syncing: sysrq triggered crash"):
            self.assertEqual(len(self.found(line)), 1, line)

    def test_ordinary_messages_are_not_reports(self):
        for line in (
                "Speculative Return Stack Overflow: WARNING: See https://example.org/",
                "WARNING: workqueue cpumask: online intersect > possible intersect",
                "tsc: Detected 3000.000 MHz processor",
                "PCI: if necessary, use \"pci=nocrs\" and report a bug",
                "ACPI Warning: Could not enable fixed event"):
            self.assertEqual(self.found(line), [], line)

    def test_key_ignores_cpu_pid_and_addresses(self):
        a = "WARNING: kernel/a.c:43 at f+0x23/0x40, CPU#0: insmod/58"
        b = "WARNING: kernel/a.c:43 at f+0x23/0x40, CPU#1: insmod/61"
        other = "WARNING: kernel/a.c:44 at f+0x23/0x40, CPU#0: insmod/58"
        self.assertEqual(verdict.report_key(a), verdict.report_key(b))
        self.assertNotEqual(verdict.report_key(a), verdict.report_key(other))


class Classify(unittest.TestCase):
    def check(self, kind, code, **kw):
        got = verdict.classify(facts(**kw))
        self.assertEqual((got.kind, got.code), (kind, code), got)
        return got

    def test_test_status_is_passed_through(self):
        self.check("pass", 0)
        self.check("fail", 7, result=(7, 0, 0))

    def test_report_fails_a_successful_test(self):
        got = self.check("report", 120, console=BOOT + "[ 1.0] BUG: bad page state\n")
        self.assertEqual(got.reports, ["BUG: bad page state"])

    def test_report_wins_over_test_status(self):
        self.check("report", 120, console=BOOT + "[ 1.0] Oops: x: 0000\n", result=(3, 0, 0))

    def test_new_taint_bits_are_reports(self):
        self.check("report", 120, result=(0, 0, 1 << 9))
        self.check("pass", 0, result=(0, 1 << 9, 1 << 9))     # 测试之前就有
        self.check("pass", 0, result=(0, 0, 1 << 12))         # 加载树外模块

    def test_crash(self):
        self.check("crash", 121, result=None)
        self.check("crash", 121, result=None, console="", vmm_status=1,
                   vmm_log="SHUTDOWN (usually a triple fault)\n")

    def test_vmm_problems_are_not_guest_crashes(self):
        self.check("runner-error", 125, result=None, console="", vmm_status=1,
                   vmm_log="cannot open disk\n")
        self.check("runner-error", 125, result=None, vmm_status=-11)

    def test_hang(self):
        self.check("hang", 122, result=None, hung=True, vmm_status=-9)

    def test_agent_error(self):
        got = self.check("runner-error", 125, result=None,
                         console=BOOT + "grun-agent: error: cannot mount 9p\n")
        self.assertEqual(got.detail, "cannot mount 9p")

    def test_step_that_did_not_complete(self):
        self.check("runner-error", 125, result=None, vmm_status=-9, step_errors=["x"])
        self.check("report", 120, result=None, vmm_status=-9, step_errors=["x"],
                   console=BOOT + "[ 1.0] INFO: task a:1 blocked for more than 9 seconds.\n")
        # guest 自己崩了导致同步失败：按崩溃算
        self.check("crash", 121, result=None, vmm_status=0, step_errors=["x"])

    def test_unreached_sync_point(self):
        self.check("runner-error", 125, unreached=["p"])
        self.check("fail", 1, unreached=["p"], result=(1, 0, 0))


KSELFTEST = """\
TAP version 13
1..3
# selftests: mm: a
# # TAP version 13
# # ok 1 first 0x7f00
# # not ok 2 second
# # ok 3 third # SKIP no hugepages
not ok 1 selftests: mm: a # exit=1
ok 2 selftests: mm: b
ok 3 selftests: mm: c # SKIP
"""


class Ktap(unittest.TestCase):
    def test_nested(self):
        got = ktap.parse(KSELFTEST)
        a = "selftests: mm: a"
        self.assertEqual(got, {
            (a,): "not ok", (a, "first 0xN"): "ok", (a, "second"): "not ok",
            (a, "third"): "skip", ("selftests: mm: b",): "ok", ("selftests: mm: c",): "skip"})

    def test_repeated_names_stay_apart(self):
        self.assertEqual(ktap.parse("ok 1 x\nnot ok 2 x\n"), {("x",): "ok", ("x #2",): "not ok"})

    def test_number_is_only_stripped_as_a_whole_word(self):
        got = ktap.parse("ok 1 2-way copy\nok 1-shot\nok 3\n")
        self.assertEqual(got, {("2-way copy",): "ok", ("1-shot",): "ok", ("",): "ok"})

    def test_compare_reports_only_what_got_worse(self):
        base = ktap.parse("ok 1 a\nnot ok 2 b\nok 3 c\nok 4 d\nok 5 e\n")
        now = ktap.parse("ok 1 a\nnot ok 2 b\nnot ok 3 c\nok 4 d # SKIP\n")
        self.assertEqual(ktap.compare(base, now), (["c", "e (no result)"], ["d"]))


class FakeMonitor:
    def __init__(self, replies):
        self.replies, self.sent = replies, []

    def command(self, line, timeout, record=True):
        self.sent.append(line)
        queue = self.replies.get(line, [[]])
        return queue.pop(0) if len(queue) > 1 else queue[0]

    def record(self, text):
        pass


class FakeGuest:
    def __init__(self, monitor):
        self.monitor, self.waited = monitor, []

    def memtotal(self, timeout):
        self.monitor.sent.append("<memtotal>")
        return 1000

    def wait_memtotal(self, kib, timeout):
        self.monitor.sent.append("<wait>")
        self.waited.append(kib)


def mem_line(requested, plugged):
    return ["    m0: requested %d MiB, plugged %d MiB, of 8 MiB in blocks of 2 MiB at GPA 0x1"
            % (requested, plugged)]


def balloon_line(actual):
    return ["    b: target 4 MiB, actual %d MiB, of 8 MiB" % actual, "    swap-in  0"]


class Events(unittest.TestCase):
    def test_parse(self):
        got = events.parse("# c\n\na balloon 4  # why\na virtio-mem m0 2\nb info status\n")
        self.assertEqual(got, {"a": [["balloon", "4"], ["virtio-mem", "m0", "2"]],
                               "b": [["info", "status"]]})
        for bad in ("a\n", "a balloon\n", "a balloon x\n", "a virtio-mem 2\n"):
            self.assertRaises(ValueError, events.parse, bad)

    def step(self, replies, command, timeout=5):
        monitor = FakeMonitor(replies)
        guest = FakeGuest(monitor)
        events.run_step(monitor, guest, [command.split()], timeout)
        return monitor, guest

    def test_balloon_waits_for_actual(self):
        monitor, _ = self.step({"info balloon": [balloon_line(8), balloon_line(5),
                                                 balloon_line(4)]}, "balloon 4")
        self.assertEqual(monitor.sent, ["balloon 4"] + ["info balloon"] * 3)

    def test_plugging_also_waits_for_the_guest_to_online(self):
        monitor, guest = self.step(
            {"info virtio-mem": [mem_line(2, 2), mem_line(6, 2), mem_line(6, 6)]},
            "virtio-mem m0 6")
        self.assertEqual(guest.waited, [1000 + 4 * 1024])
        # MemTotal 的起点要在命令之前读，等待要在设备完成之后
        self.assertEqual(monitor.sent, ["info virtio-mem", "<memtotal>", "virtio-mem m0 6",
                                        "info virtio-mem", "info virtio-mem", "<wait>"])

    def test_unplugging_needs_no_guest_wait(self):
        monitor, guest = self.step(
            {"info virtio-mem": [mem_line(6, 6), mem_line(2, 6), mem_line(2, 2)]},
            "virtio-mem m0 2")
        self.assertEqual(guest.waited, [])
        self.assertEqual(monitor.sent.count("info virtio-mem"), 3)

    def test_step_that_never_completes(self):
        with self.assertRaisesRegex(events.StepError, "did not complete"):
            self.step({"info balloon": [balloon_line(8)]}, "balloon 4", timeout=0.2)
        with self.assertRaisesRegex(events.StepError, "no virtio-mem device"):
            self.step({"info virtio-mem": [mem_line(2, 2)]}, "virtio-mem m1 6")


class Kernel(unittest.TestCase):
    def config(self, *without):
        names = {o for group in kernel.REQUIRED.values() for o in group}
        return "".join("CONFIG_%s=%s\n" % (n, "m" if n in without else "y") for n in names)

    def test_required_options(self):
        self.assertEqual(kernel.missing_options(self.config(), {"rootfs", "balloon"}), [])
        self.assertEqual(kernel.missing_options(self.config("NET_9P"), set()), ["CONFIG_NET_9P"])
        self.assertEqual(kernel.missing_options(self.config("EXT4_FS"), set()), [])
        self.assertEqual(kernel.missing_options(self.config("EXT4_FS"), {"rootfs"}),
                         ["CONFIG_EXT4_FS"])

    def test_locate(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, "arch/x86/boot"))
            os.makedirs(os.path.join(d, "include/config"))
            for name in ("arch/x86/boot/bzImage", ".config"):
                open(os.path.join(d, name), "w").close()
            with open(os.path.join(d, "include/config/kernel.release"), "w") as f:
                f.write("9.9\n")
            image = os.path.join(d, "arch/x86/boot/bzImage")
            for path in (d, image):
                got = kernel.locate(path)
                self.assertEqual((got.image, got.config, got.release),
                                 (image, os.path.join(d, ".config"), "9.9"))
            self.assertRaises(ValueError, kernel.locate, os.path.join(d, "none"))


class Compare(unittest.TestCase):
    OLD = "WARNING: CPU: 0 PID: 7 at a.c:1 f+0x1/0x2"

    def compare(self, base_out="", events_out="", base=None, ev=None):
        with tempfile.TemporaryDirectory() as d:
            dirs = []
            for name, text in (("baseline", base_out), ("events", events_out)):
                dirs.append(os.path.join(d, name))
                os.mkdir(dirs[-1])
                with open(os.path.join(dirs[-1], "output.log"), "w") as f:
                    f.write(text)
            runs = []
            for f in (base or facts(), ev or facts()):
                runs.append((verdict.classify(f), f))
            return guest_run.compare_runs(runs[0], runs[1], dirs)

    def console(self, *lines):
        return facts(console=BOOT + "".join("[ 1.0] %s\n" % x for x in lines))

    def test_failures_already_in_the_baseline_are_not_reported(self):
        out = "not ok 1 a\nok 2 b\n"
        base = facts(result=(1, 0, 0))
        got, extra = self.compare(out, out, base, facts(result=(1, 0, 0)))
        self.assertEqual((got.kind, got.code, extra["new_failures"]), ("pass", 0, []))

    def test_new_failure(self):
        got, extra = self.compare("ok 1 a\n", "not ok 1 a\n")
        self.assertEqual((got.code, extra["new_failures"]), (1, ["a"]))

    def test_exit_status_alone(self):
        got, _ = self.compare(ev=facts(result=(2, 0, 0)))
        self.assertEqual((got.kind, got.code), ("fail", 1))

    def test_reports(self):
        got, _ = self.compare(base=self.console(self.OLD),
                              ev=self.console(self.OLD.replace("PID: 7", "PID: 9")))
        self.assertEqual(got.kind, "pass")
        got, _ = self.compare(ev=self.console(self.OLD))
        self.assertEqual((got.kind, got.code), ("report", 120))

    def test_crash_with_events(self):
        got, _ = self.compare(ev=facts(result=None))
        self.assertEqual((got.kind, got.code), ("crash", 121))

    def test_a_failed_step_with_a_report_the_baseline_also_has(self):
        # 报告不是新的，剩下的问题是同步步骤没做完：没有测试结果可以比较
        log = self.console(self.OLD).console
        got, extra = self.compare(base=self.console(self.OLD),
                                  ev=facts(console=log, result=None, vmm_status=-9, step_errors=["balloon stuck"]))
        self.assertEqual((got.kind, got.code, got.detail), ("runner-error", 125, "balloon stuck"))
        self.assertEqual(extra["new_reports"], [])

    def test_baseline_that_did_not_finish(self):
        # 报了结果之后卡在关机路径上，和没报结果
        got, _ = self.compare(base=facts(hung=True))
        self.assertEqual((got.kind, got.code), ("runner-error", 125))
        got, _ = self.compare(base=facts(result=None))
        self.assertEqual((got.kind, got.code), ("runner-error", 125))


if __name__ == "__main__":
    unittest.main()
