#!/usr/bin/env python3
# tests/e2e/system-reset.py — 整机复位：连续 reboot、sysrq-b 时 AP 全部重新上线，设备回到上电值，--no-reboot
#
# 判据：
#   - 每次启动都重新进入 shell，所有 AP 都重新上线（/sys/devices/system/cpu/online
#     是 0-N）：AP 的 MP_STATE 没回到 UNINITIALIZED 时，新内核发 INIT/SIPI 唤不醒它；
#   - 每次启动的设备探测结果一致：PCI/平台/serio 设备列表、磁盘容量、
#     /proc/interrupts 的中断源名字取一个哈希，几次启动的哈希必须相同。设备
#     状态或中断线电平没复位时，探测会走到不同的分支（驱动报错、中断源缺失）；
#   - 磁盘镜像在复位前后保持打开：第一次启动写进盘的标记，之后每次启动都读得到；
#   - 复位过程中按 Ctrl-A x，VMM 退出，guest 不会再启动一次；
#   - --no-reboot 时复位请求让 VMM 退出，panic=-1 不会无限重启。
# gdb 跨越复位的用例在 gdbstub suite 里，那里有 gdb 的前置检查。

import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Guest, Suite

SERIAL64 = str(vmtest.ROOT / "build" / "serial64.bin")
SMP = 4
REBOOTS = 3


def cmdline_case(t: Suite) -> None:
    t.head("命令行约束")

    with t.case("--no-reboot 只能和 --mode linux 一起用") as c:
        p = t.start("long64", t.paths.vmm, "--mode", "long64",
                    "--no-reboot", SERIAL64)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--no-reboot requires --mode linux")


def boot_lines(text: str) -> list[str]:
    return re.findall(r"BOOT cpus=[^ ]+ probe=[0-9a-f]{8} disk=[A-Za-z0-9]*", text)


def reboots_case(t: Suite, g: Guest) -> None:
    t.head("整机复位")

    # 每次启动打印一行 BOOT：在线 CPU、探测结果的哈希、盘上的标记。标记由命令
    # 替换展开，回显的命令行里只有 $(...)，不会被误认
    boot_cmd = ("echo BOOT cpus=$(cat /sys/devices/system/cpu/online) "
                "probe=$( (ls /sys/bus/pci/devices /sys/bus/platform/devices /sys/bus/serio/devices; "
                "cat /sys/block/sda/size; awk '{print $NF}' /proc/interrupts) | md5sum | cut -c1-8) "
                "disk=$(head -c 6 /dev/sda)")

    with t.case(f"--smp {SMP}：连续 {REBOOTS} 次 reboot -f，每次启动 AP 全部上线、探测结果一致") as c:
        g.run("printf MARK42 | dd of=/dev/sda conv=fsync 2>/dev/null")
        seen = []
        for _ in range(REBOOTS):
            seen.append(g.out(boot_cmd))
            with g.reboot():
                g.start("reboot -f")
        seen.append(g.out(boot_cmd))
        c.eq("exit code", g.poweroff(), 0)
        lines = [m for text in seen for m in boot_lines(text)]
        c.eq("BOOT lines", len(lines), REBOOTS + 1)
        c.eq("all BOOT lines identical", len(set(lines)), 1)
        c.has(seen[0], f"cpus=0-{SMP - 1} ")
        c.has(seen[0], "disk=MARK42")
        c.has(g.log, f"reset: guest reset #{REBOOTS} done")
        c.lacks(g.log, f"guest reset #{REBOOTS + 1}")
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "stopped with error")
        c.lacks(g.log, "reset: failed")


def sysrq_case(t: Suite, g: Guest) -> None:
    # sysrq-b 走 emergency_restart：不先停其它 CPU，直接经 i8042 复位，复位时
    # 每个 AP 都在跑忙循环。AP 的状态没有回到上电状态（UNINITIALIZED）时，它在
    # 新装载的内核上接着执行上一次启动的指令，新内核等不到它报到。reboot -f
    # 测不出这一点：那条路径先让 AP 停在 hlt 里，新内核的 INIT 会把 AP 复位
    with t.case("sysrq-b：AP 正在运行时复位，下一次启动所有 AP 仍然上线") as c:
        g.run("for i in 1 2 3; do (while :; do :; done) & done")
        with g.reboot():
            g.start("echo b > /proc/sysrq-trigger")
        after = g.out("echo AFTER-SYSRQ cpus=$(cat /sys/devices/system/cpu/online)")
        c.eq("exit code", g.poweroff(), 0)
        c.has(g.console, "sysrq: Resetting")
        c.has(g.log, "reset: guest reset #1 done")
        c.eq("online CPUs after sysrq-b", after, f"AFTER-SYSRQ cpus=0-{SMP - 1}")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "stopped with error")


def device_reset_case(t: Suite, g: Guest) -> None:
    # 设备寄存器回到上电值：Linux 启动时会重新初始化它驱动的设备，看不出设备
    # 有没有复位，所以改的是没有驱动碰的地方：pci-test 的 scratch 寄存器和
    # 配置空间的 cache line size（规范第 6.2.4 节：软件写、硬件只是记住，复位后为 0）
    P = "/sys/bus/pci/devices/0000:00:01.0"
    set_b = f"B=$(head -1 {P}/resource | cut -c1-18)"
    cls = f"$(dd if={P}/config bs=1 skip=12 count=1 2>/dev/null | od -An -tx1 | tr -d ' ')"

    with t.case("设备寄存器和 PCI 配置空间回到上电值") as c:
        g.run(set_b + f"; devmem $((B + 4)) 32 0x12345678; "
              f"printf '\\x10' | dd of={P}/config bs=1 seek=12 conv=notrunc 2>/dev/null")
        before = g.out(set_b + "; echo BEFORE-$(devmem $((B + 4)))-" + cls)
        with g.reboot():
            g.start("reboot -f")
        after = g.out(set_b + "; echo AFTER-$(devmem $((B + 4)))-" + cls)
        c.eq("exit code", g.poweroff(), 0)
        c.eq("scratch and cache line before reset", before, "BEFORE-0x12345678-10")
        c.eq("scratch and cache line after reset", after, "AFTER-0x00000000-00")
        c.has(g.log, "reset: guest reset #1 done")


def irqchip_reset_case(t: Suite, g: Guest) -> None:
    # 中断控制器同样会被 Linux 重新初始化，只有 8259 的 ELCR（端口 0x4D0，决定
    # IRQ 0-7 是边沿还是电平触发）例外：Linux 只改 ACPI 用的那一根线所在的
    # 0x4D1。上电值是 0，写入的 0x20 是 IRQ 5
    elcr = "$(dd if=/dev/port bs=1 skip=1232 count=1 2>/dev/null | od -An -tx1 | tr -d ' ')"

    with t.case("中断控制器回到上电值") as c:
        first = g.out("echo FIRST-" + elcr + "; printf '\\x20' | dd of=/dev/port "
                      "bs=1 seek=1232 conv=notrunc 2>/dev/null")
        before = g.out("echo BEFORE-" + elcr)
        with g.reboot():
            g.start("reboot -f")
        after = g.out("echo AFTER-" + elcr)
        c.eq("exit code", g.poweroff(), 0)
        c.eq("ELCR at power-on", first.splitlines()[0] if first else "", "FIRST-00")
        c.eq("ELCR before reset", before, "BEFORE-20")
        c.eq("ELCR after reset", after, "AFTER-00")


def bzimage_case(t: Suite, g: Guest) -> None:
    # bzImage 的内核由 guest 里的解压器写到内存里，复位后重新装载的是压缩
    # 镜像，解压器在上一次启动留下的内存上再解压一次
    with t.case("bzImage：reboot -f 之后重新解压并进入 shell") as c:
        with g.reboot():
            g.start("reboot -f")
        second = g.out("echo SECOND-BOOT-$((6*7))")
        c.eq("exit code", g.poweroff(), 0)
        c.has(g.log, "reset: guest reset #1 done")
        c.eq("second boot", second, "SECOND-BOOT-42")
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")


def ctrl_a_case(t: Suite, g: Guest) -> None:
    t.head("复位过程中的停机请求")

    # 复位会清掉每个 vCPU 的停机标志，落在复位窗口里的 Ctrl-A x 要靠一个复位
    # 也不离开的状态记住。日志里出现复位请求时 vCPU 线程还在退出、VM 还没重新
    # 装载，这时发出的按键落在窗口里；按键迟到、复位已经完成时也必须退出，所以
    # 不论落在哪一边，第二次启动都不该走到 init
    with t.case("guest 复位过程中按 Ctrl-A x：VMM 退出，不会再启动一次") as c:
        g.start("reboot -f")
        g.log.wait("guest requested reset via")
        g.type("\x01x")
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, "Ctrl-A x, terminating")
        inits = g.console.text.count("Run /init as init process")
        c.eq("init started once", inits, 1)


def no_reboot_cases(t: Suite, rebooted: Guest, panicked: Guest) -> None:
    t.head("--no-reboot")

    with t.case("reboot -f 让 VMM 退出") as c:
        rebooted.start("reboot -f")
        c.eq("exit code", rebooted.wait_exit(), 0)
        c.has(rebooted.log, "guest requested reset via i8042")
        c.has(rebooted.log, "--no-reboot: stopping instead of resetting")
        c.lacks(rebooted.log, "guest reset #")

    # panic=-1（默认命令行）让 panic 立刻请求复位，--no-reboot 时只启动一次
    with t.case("panic 后退出，不会无限重启") as c:
        c.eq("exit code", panicked.wait_exit(), 0)
        c.has(panicked.console, "Kernel panic - not syncing: VFS: Unable to mount root fs")
        c.has(panicked.log, "--no-reboot: stopping instead of resetting")
        c.lacks(panicked.log, "guest reset #")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    cmdline_case(t)
    if not setup:
        return
    disk = t.disk("disk.img", 64 << 20)
    reboots = t.vmm("reboots", "--drive", f"id=d0,file={disk}", "--device", "ahci,drive=d0",
                    "--device", "pci-test", smp=SMP)
    sysrq = t.vmm("sysrq", smp=SMP)
    registers = t.vmm("registers", "--device", "pci-test")
    elcr = t.vmm("elcr")
    interrupted = t.vmm("interrupted", smp=SMP, stdin=subprocess.PIPE)
    rebooted = t.vmm("no-reboot", "--no-reboot")
    panicked = t.vmm("panic", "--no-reboot", append="rdinit=/nonexistent")
    reboots_case(t, reboots)
    sysrq_case(t, sysrq)
    device_reset_case(t, registers)
    irqchip_reset_case(t, elcr)
    if Path(t.paths.bzimage).is_file():
        bzimage_case(t, t.vmm("bzimage", kernel=t.paths.bzimage, smp=2, mem="512M"))
    else:
        t.skip("bzImage 复位", "run tools/build_guest_kernel.sh or set BZIMAGE=/path/to/bzImage")
    ctrl_a_case(t, interrupted)
    no_reboot_cases(t, rebooted, panicked)


def manual_guide() -> None:
    vmtest.guide(
        "观察整机复位",
        "build/vmm --mode linux --smp 4 --mem 512M --initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
        "[guest /]# reboot -f",
        "日志依次出现 'guest requested reset via i8042' 和 'reset: guest reset #1 done'，\n"
        "内核从 [    0.000000] 重新打印启动信息，回到 shell；Ctrl-A x 退出")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
