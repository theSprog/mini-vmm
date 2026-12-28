#!/usr/bin/env python3
# tests/e2e/pvpanic.py — pvpanic：DSDT 描述的 QEMU0001 被驱动绑定，guest panic 时 VMM 以退出码 3 退出，对照组走复位路径
#
# --device pvpanic 在端口 0x505 挂上 panic 通知设备，DSDT 里用 _HID "QEMU0001" 描述它；guest 的
# pvpanic-mmio 驱动绑定后，panic 时往端口写 PANICKED，VMM 记录事件并以退出码 3 退出，和正常关机、
# --no-reboot 下的复位（退出码 0）区分开。
#
# 判据的来源：
#   端口语义：QEMU docs/specs/pvpanic.rst（读返回设备认识的位，写时忽略不认识的位），位定义 Linux
#   include/uapi/misc/pvpanic.h（bit 0 PANICKED、bit 1 CRASH_LOADED、bit 2 SHUTDOWN）。
#   驱动行为：drivers/misc/pvpanic/pvpanic-mmio.c 把 capability 设成“驱动认识的位 & 读端口的值”，
#   events 初值等于 capability，两者在 sysfs 里以十六进制给出。较新的驱动三个位都认识（capability 7），
#   更早的驱动没有 SHUTDOWN（capability 3）。pvpanic.c 的 panic notifier 在没有装载 kdump 内核时发
#   PANICKED，并且只发 events 里打开的位。
#   SHUTDOWN 挂在 SYS_OFF_PRIO_LOW 的 sys_off handler 上，ACPI 的关机 handler 优先级是
#   SYS_OFF_PRIO_FIRMWARE（include/linux/reboot.h），S5 能用时 guest 根本不会发 SHUTDOWN。
#   对照组：同一个 sysrq-c，不挂设备或者 guest 把 events 清零时，panic 只能走 panic=-1 的复位路径，
#   --no-reboot 下退出码 0。这证明退出码 3 来自驱动的那次端口写，而不是 VMM 从串口输出里认出了
#   "Kernel panic"。
#   guest 侧直接读写端口用 /dev/port（CONFIG_DEVPORT，偏移就是端口号，每个字节一次 inb/outb），
#   不经过驱动，用来检验驱动不会发出的取值。
#   发行版内核里驱动是模块，靠 udev 按 ACPI modalias（acpi:QEMU0001:）自动加载。

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Guest, Suite

PORT = 0x505
SYSFS = "/sys/bus/platform/devices/QEMU0001:00"
S5 = r"guest requested poweroff via ACPI S5 \(port 0x604, value 0x[0-9a-f]+\)"


def outb(value: int) -> str:
    """A command that writes one byte to the pvpanic port through /dev/port."""
    return f"printf '\\{value:03o}' | dd of=/dev/port bs=1 seek={PORT} count=1 2>/dev/null"


def panic(g: Guest) -> int:
    """Trigger a guest panic through sysrq and return the VMM's exit code."""
    g.start("echo c > /proc/sysrq-trigger")
    return g.wait_exit()


def main_case(t: Suite, g: Guest) -> None:
    with t.case("驱动绑定，端口语义，CRASH_LOADED 不打断 guest，sysrq-c 以退出码 3 结束") as c:
        c.eq("driver", g.out(f"basename $(readlink {SYSFS}/driver)"), "pvpanic-mmio")
        c.eq("capability", g.out(f"cat {SYSFS}/capability"), "7")
        c.eq("events", g.out(f"cat {SYSFS}/events"), "7")
        c.eq("port 0x505 read",
             g.out(f"dd if=/dev/port bs=1 skip={PORT} count=1 2>/dev/null | od -An -tx1"), "07")
        # 0xf8 没有一个认识的位：整个写入被忽略，guest 继续
        g.run(outb(0xf8))
        c.eq("guest after an unrecognized write", g.out("echo $((40+1))"), "41")
        # 0xfa = 不认识的高位 | CRASH_LOADED：只留下 CRASH_LOADED，guest 继续
        g.run(outb(0xfa))
        c.eq("guest after CRASH_LOADED", g.out("echo $((40+2))"), "42")
        c.eq("exit code", panic(g), 3)
        c.has(g.console, "Kernel panic - not syncing: sysrq triggered crash")
        c.has(g.log, "pvpanic: ignored write 0xf8 (no recognized event bits)")
        c.has(g.log, "pvpanic: guest panicked and handles it itself "
                     "(events 0x02: CRASH_LOADED), guest keeps running")
        c.has(g.log, "pvpanic: guest panicked (events 0x01: PANICKED), exiting with code 3")
        # panic=-1 的复位请求没有机会发出
        c.lacks(g.log, "guest requested reset")


def no_device_case(t: Suite, g: Guest) -> None:
    with t.case("不挂设备：DSDT 里没有 QEMU0001，panic 走复位路径，退出码 0") as c:
        c.lacks(g.out("ls /sys/bus/acpi/devices"), "QEMU0001")
        c.eq("exit code", panic(g), 0)
        c.has(g.console, "Kernel panic - not syncing: sysrq triggered crash")
        c.has(g.log, "--no-reboot: stopping instead of resetting")
        c.lacks(g.log, "pvpanic:")


def events_off_case(t: Suite, g: Guest) -> None:
    with t.case("guest 关掉 events：驱动不写端口，panic 走复位路径，退出码 0") as c:
        g.run(f"echo 0 > {SYSFS}/events")
        c.eq("events", g.out(f"cat {SYSFS}/events"), "0")
        c.eq("exit code", panic(g), 0)
        c.has(g.console, "Kernel panic - not syncing: sysrq triggered crash")
        c.has(g.log, "--no-reboot: stopping instead of resetting")
        c.lacks(g.log, "pvpanic: guest panicked")


def shutdown_case(t: Suite, g: Guest) -> None:
    # 驱动只在 ACPI 关机没生效时才发 SHUTDOWN，这台机器上造不出这种情形，所以由 guest 直接写端口
    with t.case("写 SHUTDOWN：VMM 按关机处理，退出码 0") as c:
        g.start(outb(0x04))
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, "pvpanic: guest reported shutdown (events 0x04: SHUTDOWN), powering off")


def both_case(t: Suite, g: Guest) -> None:
    # 驱动不会同时发两个位，这里检验设备自己定的优先级：两者同时出现时按 panic 处理
    with t.case("PANICKED|SHUTDOWN 同时写入：按 panic 处理，退出码 3") as c:
        g.start(outb(0x05))
        c.eq("exit code", g.wait_exit(), 3)
        c.has(g.log, "pvpanic: guest panicked (events 0x05: PANICKED|SHUTDOWN), "
                     "exiting with code 3")


def duplicate_case(t: Suite) -> None:
    with t.case("两个 pvpanic：端口固定，第二个被拒绝") as c:
        c.refuses("--device pvpanic: only one pvpanic device (port 0x505) is supported",
                  "--device", "pvpanic", "--device", "pvpanic")


def arch_poweroff_case(t: Suite, g: Guest) -> None:
    with t.case("模块自动加载，capability 7；poweroff 走 S5，不发 SHUTDOWN") as c:
        c.eq("driver", g.out(f"basename $(readlink {SYSFS}/driver)"), "pvpanic-mmio")
        c.eq("capability", g.out(f"cat {SYSFS}/capability"), "7")
        c.eq("events", g.out(f"cat {SYSFS}/events"), "7")
        c.eq("pvpanic_mmio module", g.out("grep -c '^pvpanic_mmio ' /proc/modules"), "1")
        g.start("systemctl poweroff")
        c.eq("exit code", g.wait_exit(), 0)
        c.match(g.log, S5)
        c.lacks(g.log, "pvpanic: guest reported shutdown")


def arch_panic_case(t: Suite, g: Guest) -> None:
    with t.case("sysrq-c：退出码 3") as c:
        c.eq("exit code", panic(g), 3)
        c.has(g.console, "Kernel panic - not syncing: sysrq triggered crash")
        c.has(g.log, "pvpanic: guest panicked (events 0x01: PANICKED), exiting with code 3")


def busybox_cases(t: Suite) -> None:
    config = Path(t.paths.vmlinux).with_name(".config")
    if config.is_file() and "CONFIG_PVPANIC_MMIO=y" not in config.read_text().splitlines():
        # 早于本里程碑构建的 guest 内核没有驱动，用例会以“驱动没绑定”的样子失败，看不出真正的原因
        t.skip("BusyBox guest 用例",
               f"{t.paths.vmlinux} was built without CONFIG_PVPANIC_MMIO=y: "
               "rerun tools/build_guest_kernel.sh")
        return
    main = t.vmm("main", "--device", "pvpanic", smp=2)
    no_device = t.vmm("no-device", "--no-reboot")
    events_off = t.vmm("events-off", "--no-reboot", "--device", "pvpanic")
    shutdown = t.vmm("shutdown", "--device", "pvpanic")
    both = t.vmm("both", "--device", "pvpanic")

    t.head("BusyBox guest (driver built in)")
    main_case(t, main)
    t.head("control group: the same panic without pvpanic")
    no_device_case(t, no_device)
    events_off_case(t, events_off)
    t.head("SHUTDOWN event")
    shutdown_case(t, shutdown)
    both_case(t, both)
    t.head("command line")
    duplicate_case(t)


def arch_cases(t: Suite) -> None:
    t.head("Arch guest (distro kernel, driver as a module)")
    poweroff = t.arch("poweroff", "--device", "pvpanic")
    if poweroff is None:
        return
    panic_guest = t.arch("panic", "--device", "pvpanic")
    if panic_guest is None:
        return
    arch_poweroff_case(t, poweroff)
    arch_panic_case(t, panic_guest)


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    busybox_cases(t)
    arch_cases(t)


def manual_guide() -> None:
    vmtest.guide("让 guest panic",
                 "./build/vmm --mode linux --mem 256M --device pvpanic \\\n"
                 "    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux; echo exit=$?\n"
                 "# guest 里\n"
                 "cat /sys/bus/platform/devices/QEMU0001:00/capability\n"
                 "echo c > /proc/sysrq-trigger",
                 "capability 是 7；panic 后 VMM 打印 'pvpanic: guest panicked (events 0x01:\n"
                 "PANICKED), exiting with code 3'，shell 里 exit=3。去掉 --device pvpanic 再来一次，\n"
                 "guest 按 panic=-1 复位、重新启动")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
