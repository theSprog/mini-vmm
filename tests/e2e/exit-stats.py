#!/usr/bin/env python3
# tests/e2e/exit-stats.py — 按 exit_reason、按设备的 exit 计数，KVM 二进制统计
#
#   --exit-stats 在 VM 停下后按 exit_reason、按设备统计回到用户态的 exit，
#   并附上 KVM 自己的计数器（KVM_GET_STATS_FD）；统计不改变 guest 的行为
#
# 判据的来源：
#   裸 payload 的每一条 in/out/hlt 都写在源码里（tools/payload/*.S），
#   exit 次数可以逐条数出来，和报告逐项比对，不是“大于 0”这种弱判据。
#   KVM 的 io_exits 在 svm.c io_interception() 里每次 IOIO 拦截加一，
#   这两个 payload 访问的端口都不在内核里模拟，所以必须等于用户态的
#   IO exit 数；KVM 的 exits 还包括内核就地处理的 exit，只能更多。
#   Linux guest 的次数不可预知，改用内部一致性：各设备行的读写之和
#   必须等于 IO / MMIO 两行的总数。

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmm_counters import row
from vmtest import Suite

BUILD = vmtest.ROOT / "build"
PAYLOAD16 = str(BUILD / "payload16.bin")
SERIAL64 = str(BUILD / "serial64.bin")


def space_sum(text: str, space: str) -> int:
    total = 0
    for line in text.splitlines():
        fields = line.split()
        if len(fields) == 4 and fields[1] == space and fields[0] not in ("device", "reason"):
            total += int(fields[2]) + int(fields[3])
    return total


def payload_cases(t: Suite) -> None:
    t.head("裸 payload：报告里的每个数都能从源码数出来")

    # real_mode_stub.S：out 0x10、in 0x10、out 0x10、hlt
    with t.case("real16: 3 IO + 1 HLT, all on dbg-port") as c:
        p = t.start("real16", t.paths.vmm, "--mode", "real16", "--mem", "2M",
                    "--exit-stats", "-", PAYLOAD16)
        c.eq("exit code", p.wait(), 0)
        c.match(p.err, r"^  IO +3 +3$")
        c.match(p.err, r"^  HLT +1 +1$")
        c.match(p.err, r"^  total +4 +4$")
        c.match(p.err, r"^  dbg-port +PIO +1 +2$")
        c.match(p.err, r"^  serial8250 +PIO +0 +0$")
        c.match(p.err, r"^  unhandled +PIO +0 +0$")
        c.match(p.err, r"^  io_exits +3 +3$")
        c.match(p.err, r"^  halt_exits +1 +1$")

    # serial_stub.S：31 个字符，每个先读一次 LSR 再写 THR（LSR.THRE 恒为 1，
    # 不会多轮询）；之后 SCR 写读各一次，MCR 写两次，MSR 读一次，最后
    # dbg-port 写一次、hlt。serial 读 31+1+1=33，写 31+1+2=34，IO 共 68。
    with t.case("long64 serial payload: 68 IO, KVM io_exits agrees") as c:
        p = t.start("long64", t.paths.vmm, "--mode", "long64",
                    "--exit-stats", "-", SERIAL64)
        c.eq("exit code", p.wait(), 0)
        c.match(p.err, r"^  IO +68 +68$")
        c.match(p.err, r"^  HLT +1 +1$")
        c.match(p.err, r"^  serial8250 +PIO +33 +34$")
        c.match(p.err, r"^  dbg-port +PIO +0 +1$")
        c.match(p.err, r"^  io_exits +68 +68$")
        kexits = int(row(p.err.text, "exits")[1])
        c.true(f"KVM exits ({kexits}) >= user-space exits (69)", kexits >= 69)


def behavior_cases(t: Suite) -> None:
    t.head("统计不改变 guest 的行为")

    # guest 可见的输出全在 stdout（串口和 dbg-port），报告写到文件。
    # 打开和不打开统计，stdout 必须逐字节相同、退出码相同。
    with t.case("same guest output with and without --exit-stats") as c:
        off = t.start("off", t.paths.vmm, "--mode", "long64", "-q", SERIAL64)
        on = t.start("on", t.paths.vmm, "--mode", "long64", "-q",
                     "--exit-stats", str(t.work / "stats.txt"), SERIAL64)
        c.eq("exit code without stats", off.wait(), 0)
        c.eq("exit code with stats", on.wait(), 0)
        c.eq("stdout identical", on.out.text, off.out.text)
        c.has((t.work / "stats.txt").read_text(), "exit-stats: 1 vCPU(s)")

    with t.case("'-' writes the report to stderr, not stdout") as c:
        p = t.start("dash", t.paths.vmm, "--mode", "long64", "-q",
                    "--exit-stats", "-", SERIAL64)
        c.eq("exit code", p.wait(), 0)
        c.has(p.out, "Hello from guest via 8250 UART")
        c.lacks(p.out, "exit-stats:")
        c.has(p.err, "exit-stats: 1 vCPU(s)")

    with t.case("unwritable stats path fails before the guest starts") as c:
        path = t.work / "no" / "such" / "dir" / "stats.txt"
        p = t.start("bad-path", t.paths.vmm, "--mode", "long64",
                    "--exit-stats", str(path), SERIAL64)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, f"--exit-stats {path}: No such file or directory")
        c.lacks(p.err.text + p.out.text, "entering guest")


def linux_cases(t: Suite) -> None:
    t.head("Linux guest（2 vCPU）")
    stats_path = t.work / "linux-stats.txt"

    with t.case("boot to shell with --exit-stats FILE, poweroff") as c:
        g = t.vmm("linux", "--exit-stats", str(stats_path), smp=2, mem="512M")
        c.eq("guest echo", g.out("echo STATS-$((6*7))"), "STATS-42")
        c.eq("exit code", g.poweroff(), 0)
        c.has(g.log, "guest requested poweroff via ACPI S5")
        # 报告进了文件，不混进控制台
        c.lacks(g.console.text + g.log.text, "exit-stats:")

    with t.case("report: per-vCPU columns, device rows add up to IO/MMIO") as c:
        text = stats_path.read_text()
        c.has(text, "exit-stats: 2 vCPU(s)")
        c.match(text, r"^  reason +total +vcpu0 +vcpu1$")
        c.match(text, r"^  serial8250 +PIO +[1-9][0-9]* +[1-9][0-9]*$")
        # 每次启动都有落空的端口：8250 驱动探测没有模拟的 COM3、COM4（0x3e8/0x2e8），
        # i8237 DMA 初始化写页寄存器 0x87
        c.match(text, r"^  unhandled +PIO +[1-9][0-9]* +[0-9]+$")
        io_fields = row(text, "IO")
        mmio_fields = row(text, "MMIO")
        io = int(io_fields[1]) if io_fields else 0
        mmio = int(mmio_fields[1]) if mmio_fields else 0
        c.eq("IO exits vs sum of PIO device rows", io, space_sum(text, "PIO"))
        c.eq("MMIO exits vs sum of MMIO device rows", mmio, space_sum(text, "MMIO"))
        user_total = int(row(text, "total")[1])
        kexits = int(row(text, "exits")[1])
        c.true(f"KVM exits ({kexits}) >= user-space exits ({user_total})",
               kexits >= user_total)


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    payload_cases(t)
    behavior_cases(t)
    if setup:
        linux_cases(t)


def manual_guide() -> None:
    vmtest.guide(
        "用 KVM tracepoint 交叉核对 KVM 的 exits 计数",
        "sudo perf stat -e kvm:kvm_exit,kvm:kvm_userspace_exit -- \\\n"
        "    ./build/vmm --mode long64 --exit-stats - build/serial64.bin",
        "kvm:kvm_exit 的次数等于报告里 KVM vCPU stats 的 exits，\n"
        "kvm:kvm_userspace_exit 的次数等于报告里 user-space exits 的 total")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
