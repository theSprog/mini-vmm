#!/usr/bin/env python3
# tests/e2e/legacy-devices.py — 传统设备探测、PIO trace 结构、退出路径
#
#   - 四个传统设备都被探测出来，而且一次超时都没有；guest 自报的
#     串口型号与中断计数也对得上
#   - PIO trace 的结构：PIT 不落用户态、0x87 读回 0xFF、S5 分两次写
#   - 串口输入：远长于 FIFO 的命令完整到达 shell（FIFO 满时输入留在 chardev）
#   - 退出路径：reboot -f 走 i8042 的 0xFE 脉冲
#
# 这些断言都是“驱动探测走对了分支”的证据。失败时先看 --trace-pio 的记录。

import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Suite

MEM = "512M"
# 串口输入用例的命令参数长度：远大于串口 FIFO，又在 guest 的 tty 一行的上限（N_TTY_BUF_SIZE）之内
LONG_BYTES = 900


def probe_case(t: Suite, g: vmtest.Guest) -> None:
    t.head("设备探测的结论")

    with t.case("四个传统设备都被正确探测，且一次超时都没有") as c:
        ser0 = g.out("sed -n 's/^0: uart:\\([^ ]*\\).*/\\1/p' /proc/tty/driver/serial_8250")
        ser1 = g.out("sed -n 's/^1: uart:\\([^ ]*\\).*/\\1/p' /proc/tty/driver/serial_8250")
        ser2 = g.out("sed -n 's/^2: uart:\\([^ ]*\\).*/\\1/p' /proc/tty/driver/serial_8250")
        ser3 = g.out("sed -n 's/^3: uart:\\([^ ]*\\).*/\\1/p' /proc/tty/driver/serial_8250")
        irq4 = g.out("awk '$1 == \"4:\" { print $2 }' /proc/interrupts")
        irq1 = g.out("awk '$1 == \"1:\" { print $2 }' /proc/interrupts")
        irq8 = g.out("awk '$1 == \"8:\" { print $2 }' /proc/interrupts")
        c.eq("exit code", g.poweroff(), 0)

        # 串口：ACPI 的 COM1 给出端口和 IRQ 4，autoconfig 认成 16550A。
        # 行首是注册这个口的设备名（serial8250 平台设备或 ACPI 的 PNP0501 设备
        # 00:00），取决于内核里两条探测路径谁先跑，不钉住。
        c.match(g.console, r"ttyS0 I/O:0x3f8 \(irq = 4, base_baud = 115200\) is a 16550A")
        c.eq("ttyS0 uart", ser0, "16550A")
        # COM2 是 testagent 用的 isa-serial；COM3/COM4 没人应答，必须是 unknown
        # 而不是被误认
        c.match(g.console, r"ttyS1 I/O:0x2f8 \(irq = 3, base_baud = 115200\) is a 16550A")
        c.eq("ttyS1 uart", ser1, "16550A")
        c.eq("ttyS2 uart", ser2, "unknown")
        c.eq("ttyS3 uart", ser3, "unknown")
        c.lacks(g.console, "ttyS2 I/O:0x3e8")
        c.lacks(g.console, "ttyS3 I/O:0x2e8")
        # 8250 探测失败时的两条典型日志
        c.lacks(g.console, "LSR safety check engaged")
        c.lacks(g.console, "detected caps")

        # i8042：KBD 口在，AUX 口不在，全程不超时
        c.has(g.console, "serio: i8042 KBD port at 0x60,0x64 irq 1")
        c.has(g.console, "AT Translated Set 2 keyboard")
        c.lacks(g.console, "i8042 AUX port")
        c.lacks(g.console, "Can't read CTR")
        c.lacks(g.console, "Unable to get stable CTR read")
        c.lacks(g.console, "No controller found")

        # RTC：探测通过并把系统时间设上；y3k 说明 FADT 的世纪寄存器索引对上了
        c.has(g.console, "rtc_cmos rtc_cmos: registered as rtc0")
        c.has(g.console, "rtc_cmos rtc_cmos: setting system clock to ")
        c.has(g.console, "alarms up to one day, y3k, 114 bytes nvram")
        c.lacks(g.console, "Unable to read current time from RTC")
        c.lacks(g.console, "broken or not accessible")
        c.lacks(g.console, "only 24-hr supported")
        c.lacks(g.console, "Reading current time from RTC took around")

        # TSC：检测到 KVM 的 guest 直接从 kvmclock 取频率，不做 PIT 校准。否则走 PIT 校准，三种结局都合法，
        # 走哪条取决于读一次端口 0x61 的耗时和抖动，不取决于 PIT 的计时对不对
        if "kvm-clock: Using msrs" in g.console.text:
            c.has(g.console, "tsc: Detected ")
        else:
            c.true("TSC calibrated", any(s in g.console.text for s in (
                "tsc: Fast TSC calibration using PIT",
                "tsc: Using PIT calibration value",
                "tsc: Unable to calibrate against PIT")))

        # 中断确实在走：串口和键盘都有计数，RTC 我们不产生中断
        c.match(irq4, r"^[1-9][0-9]*$")
        # 键盘每个应答字节产生一次边沿，所以计数 = guest 读到的应答字节数，取决于
        # atkbd 发了哪些命令。钉住的内核在读计数之前发的是 F2（GETID，应答 FA AB 83）
        # 和 F5、ED 00、F3 00、F4、ED 00、F3 00（各应答一个 FA）：3 + 10 = 13。
        # 换内核后计数变了，用 --trace-pio 数 i8042-data 0060 的 W1/R1 序列重新核对，
        # 不要直接改成新的数
        c.eq("keyboard IRQ 1 count", irq1, "13")
        c.eq("RTC IRQ 8 count", irq8, "0")

        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "stopped with error")


def trace_case(t: Suite, trace: Path) -> None:
    t.head("PIO trace 的结构")

    with t.case("trace 里 PIT 端口的归属、0x87 读回 0xFF、S5 分两次写") as c:
        lines = trace.read_text().splitlines()
        c.true("trace has lines", len(lines) > 0)
        rows = [line.split() for line in lines if line.split()]
        # kernel irqchip：0x40-0x43 和 0x61 由 KVM 内核态 PIT 接管
        # （KVM_PIT_SPEAKER_DUMMY），一条都不该落到用户态；split irqchip：PIT 在
        # 用户态，guest 编程 PIT（至少有 clockevent 的设置和关闭）必然出现在 trace 里
        pit = [r for r in rows if len(r) >= 3 and r[2] in ("0040", "0041", "0042", "0043", "0061")]
        if os.environ.get("IRQCHIP") == "split":
            c.true("PIT accesses reach user space in split mode", len(pit) > 0)
        else:
            c.eq("PIT accesses stay in the kernel irqchip", len(pit), 0)
        # 0x87 = DMA_PAGE_0，i8237A_init_ops() 靠读回 0xFF 判定没有 8237
        dma = [f"{r[3]}-{r[4]}" for r in rows if len(r) >= 5 and r[2] == "0087"]
        c.true("DMA page register reads 0xff", "R1-ff" in dma)
        # ACPI S5：先写 SLP_TYP，再写 SLP_TYP|SLP_EN（hwsleep.c 的两次写）
        s5 = [r[4] for r in rows if len(r) >= 5 and r[2] == "0604" and r[3] == "W2"]
        c.eq("last two writes to the S5 port", s5[-2:], ["1401", "3401"])


def long_input_case(t: Suite, g: vmtest.Guest) -> None:
    t.head("串口输入")

    # 一条命令一次写进 VMM 的 stdin，guest 来不及读时，放不进串口 FIFO 的部分
    # 留在 chardev 的暂存里等 guest 读走（反压），而不是丢掉。命令比 FIFO
    # （SERIAL_RX_BUF）长得多，丢了任何一个字节 wc 的结果都对不上
    with t.case(f"比串口 FIFO 长得多的命令完整到达 shell（{LONG_BYTES} 字节的参数）") as c:
        g.wait_shell()
        g.type(f"echo LONG-$(echo {'x' * LONG_BYTES} | wc -c)\n")
        length = g.console.wait(r"^LONG-(\d+)\r?\n").group(1)
        c.eq("bytes that reached the shell, with the newline", int(length), LONG_BYTES + 1)
        c.eq("exit code", g.poweroff(), 0)


def exit_path_case(t: Suite, g: vmtest.Guest, trace: Path) -> None:
    t.head("两条退出路径")

    with t.case("reboot -f 走 i8042 的 0xFE 脉冲") as c:
        g.start("reboot -f")
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.console, "reboot: Restarting system")
        c.has(g.log, "guest requested reset via i8042")
        # trace 的最后一行就是触发退出的那次写，见 io_bus.c 里 io_bus_dispatch_pio
        # 记 trace 的位置
        last = trace.read_text().splitlines()[-1].split()
        c.eq("last trace line", "-".join(last[1:5]), "i8042-cmd-0064-W1-fe")
        c.lacks(g.console.text + g.log.text, "guest requested poweroff")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    if not setup:
        return
    probe_trace = t.work / "probe.trace"
    reboot_trace = t.work / "reboot.trace"
    probe = t.vmm("probe", "--trace-pio", str(probe_trace), mem=MEM)
    long = t.vmm("long", mem=MEM, stdin=subprocess.PIPE)
    reboot = t.vmm("reboot", "--no-reboot", "--trace-pio", str(reboot_trace), mem=MEM)
    probe_case(t, probe)
    trace_case(t, probe_trace)
    long_input_case(t, long)
    exit_path_case(t, reboot, reboot_trace)


def manual_guide() -> None:
    vmtest.guide(
        "把一次启动的寄存器序列录下来并逐段读",
        "./build/vmm --mode linux --mem 512M --trace-pio /tmp/pio.txt \\\n"
        "    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
        "./tools/trace_decode.py /tmp/pio.txt --summary\n"
        "./tools/trace_decode.py /tmp/pio.txt --console | less\n"
        "./tools/trace_decode.py /tmp/pio.txt --dev unhandled --syms guest-kernel/vmlinux",
        "--summary: 串口占 98% 左右，没有 0x40-0x43 / 0x61\n"
        "--console: 每行日志对应的 trace 行号区间，用来定位某条消息前后发生了什么\n"
        "--dev unhandled --syms: 0x87 读一次，来自 i8237A_init_ops；0x2f8/0x3e8/0x2e8\n"
        "  各 6 次，来自 io_serial_in/io_serial_out（8250 驱动探测 COM2-4，没有\n"
        "  设备时读回 0xff）。0xcf8 归 pci-conf1-addr，不在这里；没有 0x80：KVM 在\n"
        "  CPUID 里报 KVM_FEATURE_NOP_IO_DELAY，guest 的 paravirt_ops_setup() 据此\n"
        "  把 pv_info.io_delay 置假，slow_down_io() 不再写 0x80")
    vmtest.guide(
        "确认串口是中断驱动而不是轮询",
        "# guest 里：\ncat /proc/interrupts | grep ttyS0\ncat /proc/tty/driver/serial_8250",
        "IRQ 4 的计数随输出增长；serial 里是 uart:16550A ... RTS|CTS|DTR|DSR|CD\n"
        "如果 IRQ 4 恒为 0，检查 MCR.OUT2 门控和 IIR 的 THRI 语义")
    vmtest.guide(
        "不模拟 RTC 的代价（改代码后重编，仅供对照）",
        "# 把 src/machine.c 里的 rtc_attach(vm) 去掉再编译，然后：\n"
        "./build/vmm --mode linux --mem 512M --trace-pio /tmp/pio-nortc.txt \\\n"
        "    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux",
        "多出约 8 万次 0x70/0x71 访问、启动慢约 2 秒\n"
        "日志里出现 Unable to read current time from RTC\n"
        "和 rtc_cmos rtc_cmos: broken or not accessible")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
