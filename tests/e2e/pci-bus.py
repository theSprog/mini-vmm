#!/usr/bin/env python3
# tests/e2e/pci-bus.py — conf1 配置空间、BAR 探测与路由、PCI0 窗口、INTx 路由
#
#   0xCF8/0xCFC 配置空间、host bridge、BAR 探测与路由、DSDT 的 PCI0 窗口、
#   INTx 路由（ACPI _PRT 与 MP table 一致）
#
# 被测设备是 --device pci-test 挂上的 pci-test（1234:0002，src/devices/pci/pci_test.c）：
# BAR0 是 4KiB MEM32，BAR1 是 16 字节 IO，寄存器 0x0 是魔数 0x74736574，
# 0x4 是两个 BAR 共用的 scratch，0x8 读出访问走的是哪个 BAR。
#
# 访问 BAR 用 initramfs 里的 /sbin/devmem（tools/guest/devmem.c）：x86 的
# /dev/mem 的 read()/write() 拒绝非 RAM 地址，只能 mmap。
#
# 判据的来源：内核日志里的配置方式、PCI0 窗口、BAR 分配和中断路由；lspci
# 的枚举结果；devmem 读出的魔数、scratch 和 BAR 编号；以及 --exit-stats 报告
# 里 pci-test 两个 BAR 的读写次数。

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Guest, Suite

SERIAL64 = str(vmtest.ROOT / "build" / "serial64.bin")
MEM = "512M"
D = "/sys/bus/pci/devices/0000:00:01.0"

# BAR 地址是 VMM 按固件职责预分配的：MMIO 从 MMIO hole 起点 0xC0000000，
# IO 从 0x1000 起，见 src/pci/pci.c。MOVED 是测试改写 BAR0 后的新地址。
BAR0 = 0xC0000000
MOVED = 0xC0100000


def acpi_boot(t: Suite, g: Guest) -> None:
    t.head("ACPI 启动：枚举、BAR、中断")

    results = {}
    with t.case("guest 启动并正常关机") as c:
        results["dmesg"] = g.run("dmesg", check=False)
        results["lspci"] = g.run("lspci", check=False)
        results["irq_before"] = g.run(f"cat {D}/irq", check=False)
        results["enable"] = g.run(f"echo 1 > {D}/enable", check=False)
        results["irq_after"] = g.run(f"cat {D}/irq", check=False)
        results["magic"] = g.run(f"devmem {BAR0}", check=False)
        results["bar_id"] = g.run(f"devmem {BAR0 + 8}", check=False)
        results["write_scratch"] = g.run(f"devmem {BAR0 + 4} 32 0x12345678", check=False)
        results["io"] = g.run(f"dd if={D}/resource1 bs=4 count=3 2>/dev/null | od -An -tx4",
                              check=False)
        results["move_bar"] = g.run(
            f"printf '\\x00\\x00\\x10\\xc0' | dd of={D}/config bs=4 seek=4 conv=notrunc 2>/dev/null",
            check=False)
        results["moved"] = g.run(f"devmem {MOVED}", check=False)
        results["old"] = g.run(f"devmem {BAR0}", check=False)
        results["disable"] = g.run(
            f"printf '\\x00\\x00' | dd of={D}/config bs=2 seek=2 conv=notrunc 2>/dev/null",
            check=False)
        results["off_moved"] = g.run(f"devmem {MOVED}", check=False)
        results["off_io"] = g.run(f"dd if={D}/resource1 bs=4 count=1 2>/dev/null | od -An -tx4",
                                  check=False)
        c.eq("exit code", g.poweroff(), 0)
        for name, r in results.items():
            c.eq(f"{name} exit code", r.rc, 0)
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "stopped with error")

    # 同一次启动的输出给多个用例断言，每个用例只看自己关心的那几行
    lspci = results["lspci"].out
    dmesg = results["dmesg"].out

    with t.case("conf1 配置空间：内核选用 type 1，lspci 看到 host bridge 和 pci-test") as c:
        # 没有 0xCF8/0xCFC 时内核打印 "PCI: Fatal: No config space access function found"
        c.has(g.console, "PCI: Using configuration type 1 for base access")
        c.has(lspci, "00:00.0 Class 0600: 1234:0001")
        c.has(lspci, "00:01.0 Class ff00: 1234:0002")
        c.lacks(g.console, "No config space access function")

    with t.case("DSDT 描述 PCI0 的窗口，BAR 原样收下，不重新分配") as c:
        # 窗口来自 DSDT 里 PCI0 的 _CRS（src/boot/acpi.c）。BAR 不在窗口里时内核
        # 打印 "BAR 0 [mem ...]: can't claim; no compatible bridge window"，再重新
        # 分配并打印 "BAR 0 [mem ...]: assigned"，没有空间时是 "can't assign; no
        # space"（drivers/pci/setup-res.c）。这些行的格式随内核版本变过，换 guest
        # 内核时要把 _CRS 窗口故意挪开一次，确认下面的断言仍然命中
        c.has(g.console, "ACPI: PCI Root Bridge [PCI0] (domain 0000 [bus 00-ff])")
        c.has(g.console, "root bus resource [io  0x0000-0x0cf7 window]")
        c.has(g.console, "root bus resource [io  0x0d00-0xffff window]")
        c.has(g.console, "root bus resource [mem 0xc0000000-0xfeafffff window]")
        c.has(g.console, "pci 0000:00:01.0: BAR 0 [mem 0xc0000000-0xc0000fff]")
        c.has(g.console, "pci 0000:00:01.0: BAR 1 [io  0x1000-0x100f]")
        c.lacks(g.console, "can't claim")
        c.lacks(g.console, "]: assigned")
        c.lacks(g.console, "can't assign")
        # 排除 RTC 闹钟那一条：平台不实现可选的 RTC_STS/RTC_EN（ACPI 6.5 4.8.2.4），
        # rtc-cmos 装 ACPI 固定事件处理函数时 ACPICA 写 RTC_EN 读回 0，必然报一次
        errors = [line for line in dmesg.splitlines()
                  if "ACPI Error" in line and "enable RealTimeClock" not in line]
        c.eq("ACPI errors", errors, [])

    with t.case("BAR 路由：MMIO 和 IO 落到同一个设备，改写 BAR 后跟着走，关 decode 后都不响应") as c:
        c.eq("MMIO magic", results["magic"].out.strip(), "0x74736574")
        c.eq("BAR index through MMIO", results["bar_id"].out.strip(), "0x00000000")
        c.eq("IO BAR reads", results["io"].out.split(),
             ["74736574", "12345678", "00000001"])
        c.eq("MMIO magic after moving BAR0", results["moved"].out.strip(), "0x74736574")
        c.eq("old BAR0 address after moving", results["old"].out.strip(), "0xFFFFFFFF")
        c.eq("BAR0 after disabling decode", results["off_moved"].out.strip(), "0xFFFFFFFF")
        c.eq("IO BAR after disabling decode", results["off_io"].out.strip(), "ffffffff")
        c.match(g.log, r"^  pci-test\.bar0 +MMIO +[1-9][0-9]* +[1-9][0-9]*$")
        c.match(g.log, r"^  pci-test\.bar1 +PIO +[1-9][0-9]* +0$")

    with t.case("INTx：ACPI 启动经 _PRT 分到 GSI 17") as c:
        # ACPI 模式下 IRQ 在 pci_enable_device 时才经 _PRT 分配，之前 sysfs 里是 0
        # 或 255 都合法；GSI 17 = 16 + (slot 1 + INTA - 1) % 4，见 pci_intx_gsi()
        c.has(g.console, "PCI: Using ACPI for IRQ routing")
        c.eq("IRQ after enabling the device", results["irq_after"].out.strip(), "17")


def noacpi_case(t: Suite, g: Guest) -> None:
    t.head("acpi=off 启动：中断路由改由 MP table 给出")

    # acpi=off 时没有 ACPI S5，用 i8042 复位加 --no-reboot 退出
    with t.case("MP table 的 PCI 中断项与 _PRT 一致：同样是 GSI 17") as c:
        g.run(f"echo 1 > {D}/enable")
        irq = g.out(f"cat {D}/irq")
        g.start("reboot -f")
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, "guest requested reset via i8042")
        c.has(g.console, "PCI->APIC IRQ transform: INT A -> IRQ 17")
        c.eq("IRQ after enabling the device", irq, "17")
        c.lacks(g.console, "Kernel panic")


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")

    with t.case("--device 只能和 --mode linux 一起用") as c:
        p = t.start("long64", t.paths.vmm, "--mode", "long64",
                    "--device", "pci-test", SERIAL64)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--device requires --mode linux")

    # 参数错误必须在创建 VM 之前报出：输出里不能出现 KVM 初始化的日志
    with t.case("--device 的属性名拼错：启动前报错并列出合法属性") as c:
        p = t.start("bad-prop", *t.vmm_argv(["--device", "pci-test,bar=1"]))
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--device pci-test,bar=1: unknown property 'bar' (valid: ")
        c.lacks(p.err.text + p.out.text, "KVM API")

    with t.case("--device 的 driver 不存在") as c:
        p = t.start("bad-driver", *t.vmm_argv(["--device", "pci-tset"]))
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "unknown driver 'pci-tset' (see --device help)")
        c.lacks(p.err.text + p.out.text, "KVM API")

    with t.case("--device help 列出可用的 driver") as c:
        p = t.start("help", t.paths.vmm, "--device", "help")
        c.eq("exit code", p.wait(), 0)
        c.match(p.out, r"^  pci-test +PCI bus test device")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    if not setup:
        return
    acpi = t.vmm("acpi", "--device", "pci-test", "--exit-stats", "-", mem=MEM)
    noacpi = t.vmm("noacpi", "--no-reboot", "--device", "pci-test",
                   append="acpi=off", mem=MEM)
    acpi_boot(t, acpi)
    noacpi_case(t, noacpi)
    cmdline_cases(t)


def manual_guide() -> None:
    vmtest.guide(
        "看 guest 怎样探测 BAR 大小",
        "./build/vmm --mode linux --mem 512M --device pci-test --trace-pio /tmp/pio.txt \\\n"
        "    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
        "grep -n -A26 'W4 80000804' /tmp/pio.txt | sed -n '/W2 0000/,/W2 0003/p'",
        "先往 COMMAND（0x04）写 0 关掉 decode，再对 BAR0（0x10）依次：读原值\n"
        "c0000000、写 ffffffff、读回 fffff000、写回原值，最后恢复 COMMAND 为 0003。\n"
        "读回值低位 0 的个数就是大小：fffff000 -> 4KiB。关 decode 是因为全 1 那一刻\n"
        "BAR 指向 0xfffff000，打开着 decode 就会和那里的其他设备冲突")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
