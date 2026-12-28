#!/usr/bin/env python3
# tests/e2e/acpi-events.py — ACPI 固定电源按钮：monitor 按键 → SCI → KEY_POWER，W1C 后 SCI 只触发一次，logind 经 S5 关机
#
# monitor 的 system_powerdown 按下按钮：PM1_STS.PWRBTN_STS 置位，guest 打开了 PWRBTN_EN 时 SCI（GSI 9，
# 电平）拉高；guest 的 ACPI 驱动读状态、写 1 清零、SCI 落下，按钮驱动报出 KEY_POWER。
#
# 判据的来源（ACPI 6.5，ref/ACPI_Spec_6_5_Aug29.pdf）：
#   FADT PWR_BUTTON 清 0 表示固定功能电源按钮（Table 5.10），Linux 为它建 LNXPWRBN 设备，输入设备名是
#   "Power Button"（drivers/acpi/button.c），按一次报 KEY_POWER 按下、松开两个事件。
#   SCI 是共享、电平、低有效（FADT SCI_INT，Table 5.9）；MADT 里没有 ISO 时 Linux 照这个默认配置 IOAPIC
#   引脚 9，/proc/interrupts 里的流控是 fasteoi（电平）而不是 edge。
#   每按一次，SCI 中断计数和 ff_pwr_btn 都正好加 1：PWRBTN_STS 写 1 清零之后 SCI 落下（Table 4.11），不会
#   在 EOI 之后重新触发。写 1 清零坏掉时电平一直有效，计数会一路涨上去。
#   FACS 里有全局锁，PM1_EN.GBL_EN 能写进去，ACPICA 不报全局锁不存在（它靠写使能位再读回探测固定事件的
#   硬件，drivers/acpi/acpica/evglock.c）。
#   guest 没打开 PWRBTN_EN 时按钮只锁存状态位、不发 SCI（4.8.2.2.1.1），monitor 的回复要说出这一点。
# 内核 irqchip 和 split irqchip 各跑一遍：SCI 分别经 KVM 的 IOAPIC 和用户态 IOAPIC（remote IRR、EOI 广播），
# 电平中断的确认路径不同。寄存器逐位、逐字节的语义由单元测试 acpi_pm_test 验证。

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Guest, Suite

KEY_POWER = 116
S5 = r"guest requested poweroff via ACPI S5 \(port 0x604, value 0x[0-9a-f]+\)"


def sci(g: Guest) -> tuple[int, str, str]:
    """Of the SCI: interrupts of all CPUs, flow control, name."""
    line = re.search(r"^ *9:(.*)", g.out("cat /proc/interrupts"), re.M)[1].split()
    return sum(int(n) for n in line if n.isdigit()), line[-2], line[-1]


def presses_seen(g: Guest) -> int:
    return int(g.out("cat /sys/firmware/acpi/interrupts/ff_pwr_btn").split()[0])


def button(t: Suite, mode: str, g: Guest) -> None:
    with t.case(f"按两次电源按钮：每次一个 KEY_POWER 按下/松开，SCI 正好一次（{mode}）") as c:
        # 固定功能按钮只有一个 LNXPWRBN，没有 PNP0C0C 之类的设备
        c.eq("button devices", g.out("ls /sys/bus/acpi/devices | grep LNXPWRBN"), "LNXPWRBN:00")
        c.eq("errors about the global lock",
             g.run("dmesg | grep -a 'Global Lock\\|GlobalLock'", check=False).out, "")
        before, flow, name = sci(g)
        c.eq("SCI", (flow, name), ("9-fasteoi", "acpi"))
        c.eq("presses at the start", presses_seen(g), 0)
        for n in (1, 2):
            # evkey 返回时设备已经打开，两个事件都在它的 FIFO 里等着
            g.run(f"mkfifo /tmp/pb{n} && evkey 'Power Button' 2 /tmp/pb{n}")
            reply = g.monitor("system_powerdown")
            # 按下时 guest 已打开 PWRBTN_EN（bit 8）和 GBL_EN（bit 5），SCI 拉高
            c.has(reply, "power button pressed: PM1_STS=0x0100 PM1_EN=0x0120 SCI=1")
            c.has(reply, f"presses since reset: {n}, SCI raised {n} times")
            c.lacks(reply, "PWRBTN_EN is clear")
            c.eq("events", g.out(f"cat /tmp/pb{n}"), f"key {KEY_POWER} 1\nkey {KEY_POWER} 0")
            c.eq("SCI count", sci(g)[0], before + n)
            c.eq("ff_pwr_btn", presses_seen(g), n)
        c.has(g.log, "acpi: power button pressed (PM1_STS=0x0100 PM1_EN=0x0120 SCI=1)")
        c.eq("exit code", g.poweroff(), 0)
        c.match(g.log, S5)


def disabled(t: Suite, g: Guest) -> None:
    with t.case("acpi=off：按钮只锁存 PWRBTN_STS，不发 SCI，回复说明原因") as c:
        c.eq("exit code without ACPI", g.run("test -d /sys/firmware/acpi", check=False).rc, 1)
        reply = g.monitor("system_powerdown")
        c.has(reply, "power button pressed: PM1_STS=0x0100 PM1_EN=0x0000 SCI=0")
        c.has(reply, "PWRBTN_EN is clear: the guest has not enabled the fixed power button, no SCI raised")
        c.has(reply, "presses since reset: 1, SCI raised 0 times")
        g.run("true")
        # 没有 ACPI 时 guest 的 poweroff 只能停机
        g.monitor("quit")
        c.eq("exit code", g.wait_exit(), 0)


def logind(t: Suite, g: Guest) -> None:
    with t.case("logind 收到 KEY_POWER，systemd 正常关机，经 S5 退出") as c:
        # agent 可能比 logind 先就绪，那时按键没有人听。start 等到 logind 报告就绪才返回，它在那
        # 之前已经打开按钮设备；journald 异步写日志，--sync 等它写完
        g.run("systemctl start systemd-logind && journalctl --sync")
        c.match(g.out("journalctl -b -u systemd-logind --no-pager"),
                r"Watching system buttons on /dev/input/event\d+ \(Power Button\)")
        c.has(g.monitor("system_powerdown"), "power button pressed: PM1_STS=0x0100 PM1_EN=0x0120 SCI=1")
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.console, "reboot: Power down")
        c.match(g.log, S5)


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    guests = {mode: t.vmm(mode, "--kernel-irqchip", mode, smp=2) for mode in ("on", "split")}
    acpi_off = t.vmm("off", append="acpi=off")
    arch = t.arch("logind", append="ignore_loglevel")

    for mode, g in guests.items():
        t.head(f"BusyBox guest，--kernel-irqchip {mode}")
        button(t, mode, g)
    t.head("guest 没有打开 PWRBTN_EN")
    disabled(t, acpi_off)
    if arch:
        t.head("Arch guest：systemd-logind 按电源键关机")
        logind(t, arch)


def manual_guide() -> None:
    vmtest.guide("手动按电源按钮",
                 "./build/vmm --mode linux --mem 256M --monitor /tmp/mon.sock --initrd build/initramfs.cpio.gz "
                 "guest-kernel/vmlinux\n"
                 "# guest 里\ncat /sys/firmware/acpi/interrupts/ff_pwr_btn\n"
                 "# 另一个终端\npython3 tests/monitor_client.py /tmp/mon.sock system_powerdown",
                 "monitor 回复 PM1_STS=0x0100 PM1_EN=0x0120 SCI=1；guest 里 ff_pwr_btn 的计数加一，\n"
                 "/proc/interrupts 里 IRQ 9（acpi，9-fasteoi）加一。BusyBox 里没有守护进程处理按键，guest 继续\n"
                 "运行；Arch guest 会正常关机，VMM 打印 guest requested poweroff via ACPI S5 后退出")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
