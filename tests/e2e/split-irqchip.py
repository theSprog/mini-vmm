#!/usr/bin/env python3
# tests/e2e/split-irqchip.py — split irqchip：用户态 PIC/IOAPIC/PIT、level EOI 退出、XT-PIC、PIT 补发策略与内核态对照
# suite: alone
#
#   --kernel-irqchip split 时 PIC、IOAPIC、PIT 在用户态，LAPIC 留在 KVM；
#   level 中断的 EOI 经 KVM_EXIT_IOAPIC_EOI 回到用户态 IOAPIC；PIT 的补发
#   策略在两种模式下都由 --pit-reinject 选择
#
# 两种模式下现有 e2e 全部通过由 IRQCHIP=split make test 证明（见
# tests/vmm_irqchip.sh），这里只验证 split 特有的机制，并且每个用例在
# 两种模式下各跑一遍，内核态 irqchip 就是对照组。
#
# 判据的来源：
#   level EOI：AHCI 在 pci=nomsi 下走 INTx，IOAPIC 17 号脚是 level。用户态
#     IOAPIC 投递一次之后 remote IRR 置位，在 EOI 清掉它之前这根线不会再
#     投递（82093AA datasheet 3.2.4 RTE bit 14）。所以 guest 收到不止一次
#     ahci 中断、libata 没有超时，本身就证明 EOI 回来了；exit-stats 里的
#     IOAPIC_EOI 次数不少于 guest 数到的 ahci 中断数，是同一件事在 host 侧的
#     计数。内核态 irqchip 下这条 exit 不会出现。
#   让 guest 用 PIT：KVM 在 KVM_GET_SUPPORTED_CPUID 里报告 TSC_DEADLINE_TIMER，
#     加上 KVM 一直报告的 ARAT，Linux 的 apic_needs_pit()（arch/x86/kernel/
#     apic/apic.c）在检查 noapictimer 之前就返回 false，pit_timer_init() 把
#     PIT 停掉。此时 noapictimer 让 guest 没有任何 tick 来源，启动卡死；noapic
#     时 timer 也走 LAPIC，IRQ0 一次不响。所以凡是要 PIT 出 tick 的用例都加
#     lapic=notscdeadline，清掉 guest 看到的 TSC_DEADLINE_TIMER
#   XT-PIC：noapic 时 Linux 只用 8259A，timer 和串口的中断都经 PIC 的 INT
#     输出、KVM_INTERRUPT 注入（ExtINT），/proc/interrupts 的芯片名是 XT-PIC。
#   PIT 计时：pitprobe（tools/guest/pitprobe.c）让 PIT 通道 2 数 10ms，用 TSC
#     量窗口长度。kvmclock 打开时 guest 的 "tsc: Detected" 来自 KVM 报的
#     TSC 频率，与 PIT 无关，所以两者相符说明 PIT 的时间基准是准的。
#   补发策略：guest 以 lapic=notscdeadline noapictimer nohz=off highres=off
#     启动，tick 只来自 PIT 且保持周期模式，每个 IRQ0 让 jiffies 加一
#     （kernel/time/tick-common.c tick_periodic 的 do_timer(1)），而
#     CLOCK_MONOTONIC 来自 TSC/kvmclock，不受丢 tick 影响。host 上 SIGSTOP 整个 VMM 1 秒模拟“完全得不到 CPU”的
#     过载：补发打开时积压的 tick 在恢复后逐个补上，jiffies 与单调时钟之差
#     回到 0；关闭时这 1 秒的 tick 合并成一个，jiffies 落后约 1000。

import re
import signal
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import ROOT, Case, Guest, Suite

MODES = ("on", "split")
PERIODIC = "lapic=notscdeadline noapictimer nohz=off highres=off"


def command_line(t: Suite) -> None:
    with t.case("--kernel-irqchip off 指向 user-lapic 里程碑") as c:
        c.parse_error("--kernel-irqchip off (LAPIC in user space) is not implemented yet; "
                      "it belongs to the user-lapic milestone", "--kernel-irqchip", "off")
    with t.case("--kernel-irqchip 只认 on 和 split") as c:
        c.refuses("--kernel-irqchip must be on or split: userspace", "--kernel-irqchip", "userspace")
    with t.case("--pit-reinject 只认 on 和 off") as c:
        c.refuses("--pit-reinject must be on or off: yes", "--pit-reinject", "yes")
    with t.case("裸 payload 没有中断控制器，两个选项都要求 --mode linux") as c:
        for option, value in (("--kernel-irqchip", "split"), ("--pit-reinject", "off")):
            p = t.start("bare", t.paths.vmm, "--mode", "long64", option, value, ROOT / "build/serial64.bin")
            c.eq("exit code", p.wait(), 1)
            c.has(p.err, f"{option} requires --mode linux")


def shutdown(c: Case, g: Guest) -> None:
    c.eq("exit code", g.poweroff(), 0)
    c.has(g.log, "guest requested poweroff via ACPI S5")
    c.lacks(g.console, "Kernel panic")


def main_boot(t: Suite, mode: str, g: Guest) -> None:
    with t.case(f"[{mode}] AHCI INTx、pitprobe、info irqchip") as c:
        irqs = g.out("grep ahci /proc/interrupts")
        count, = re.findall(r": +(\d+) +IO-APIC +17-fasteoi", irqs)
        ahci = int(count)
        c.true(f"AHCI interrupts: {ahci}", ahci >= 2)
        # OUT2 每轮都要升起。10ms 窗口折算的频率应在 kvmclock 报的 TSC 频率的 1% 以内。
        med, = re.findall(r"^pitprobe: \d+/20 accepted, .* = (\d+) MHz$", g.out("pitprobe 20"), re.M)
        mhz = int(g.console.wait(r"tsc: Detected (\d+)\.\d+ MHz")[1])
        c.true(f"PIT: {med} MHz, TSC: {mhz} MHz", mhz > 0 and abs(mhz - int(med)) * 100 <= mhz)
        info = g.monitor("info irqchip")
        shutdown(c, g)
        # libata 等不到命令完成时打印 qc timeout，可能是 level 中断只来了一次。
        c.lacks(g.console, "qc timeout")
        c.has(g.console, "ata1: SATA link up")
        if mode == "split":
            c.match(info, r"^pit: reinject on, ticks \d+")
            eoi, = re.findall(r"ioapic eoi exits (\d+)", info)
            pins, = re.findall(r"ioapic delivered:(.*)", info)
            pin = int(pins.split()[17])
            c.true(f"EOI exits: {eoi}, AHCI: {ahci}", int(eoi) >= ahci)
            c.true(f"pin 17 deliveries: {pin}, AHCI: {ahci}", pin >= ahci)
        else:
            c.match(info, r"^kernel irqchip: PIC \+ IOAPIC \+ PIT \+ LAPIC in KVM$")
            c.match(info, "^pit: reinject on$")

    with t.case(f"[{mode}] exit-stats：PIC/PIT/IOAPIC 的 exit 和 IOAPIC_EOI") as c:
        stats = (t.work / f"{mode}.stats").read_text()
        if mode == "split":
            eoi, = re.findall(r"^ +IOAPIC_EOI +(\d+)", stats, re.M)
            c.true(f"IOAPIC_EOI: {eoi}, AHCI: {ahci}", int(eoi) >= ahci)
            # kvmclock 启动不读 PIT 计数，但 Linux 会给通道 0 装数（clockevent）。
            c.match(stats, r"^ +pit +PIO +\d+ +[1-9]\d*$")
            c.match(stats, r"^ +nmisc +PIO +[1-9]\d* ")
            c.match(stats, r"^ +ioapic +MMIO +\d+ +[1-9]\d*$")
            c.match(stats, r"^  pic-master +PIO +[1-9]\d* +[1-9]\d*$")
        else:
            for name in ("IOAPIC_EOI", "pic-master", "nmisc"):
                c.lacks(stats, name)


def legacy(t: Suite, mode: str, pic: Guest, pit: Guest) -> None:
    with t.case(f"[{mode}] noapic：所有 ISA 中断走 8259A（XT-PIC）") as c:
        # 从第一个串口送入命令，让 ttyS0 收到输入中断。testagent 用的是 ttyS1。
        pic.wait_shell()
        pic.type("grep -E 'timer|ttyS0' /proc/interrupts\n")
        pic.console.wait(r"^ +0: +[1-9]\d* +XT-PIC +timer")
        pic.console.wait(r"^ +4: +[1-9]\d* +XT-PIC +ttyS0")
        if mode == "split":
            c.match(pic.monitor("info irqchip"), r"extint injected [1-9]\d*")
        shutdown(c, pic)
    with t.case(f"[{mode}] no-kvmclock：TSC 经 PIT 校准") as c:
        shutdown(c, pit)
        # PIT 读延迟和抖动决定走快路还是慢路。慢路的样本也可能全部作废，内核退回 refined-jiffies。
        c.lacks(pit.console, "kvm-clock: Using msrs")
        path = pit.console.wait("tsc: (Fast TSC calibration using PIT|Using PIT calibration value|"
                                "Unable to calibrate against PIT)")
        t.say(f"   calibration path: {path[0]}")


def ticks(g: Guest) -> tuple[int, int, int]:
    # jiffies 和 IRQ0 次数在不同文件里。两次读取之间如果 vCPU 被调度走，补发的 tick 只算进
    # 后读的那个。用两次 IRQ0 读数夹住 timer_list，偏差超过两次就重采，限制次数防止一直采不到。
    sample = g.out("""for i in $(seq 0 100); do
    awk 'FNR==1 {f++} /^now at/ {n=$3} /^jiffies:/ {j=$2} $1=="0:" {if(f==1)a=$2;else b=$2}
         END {if(b-a>2)exit 1; print n, j, b}' /proc/interrupts /proc/timer_list /proc/interrupts && exit 0
done
exit 1""")
    if not re.fullmatch(r"\d+ \d+ \d+", sample):
        raise vmtest.Failed(f"invalid tick sample: {sample!r}")
    ns, jiffies, irqs = map(int, sample.split())
    return ns, jiffies, irqs


def reinject(t: Suite, mode: str, policy: str, g: Guest) -> None:
    with t.case(f"[{mode}] --pit-reinject {policy}：VMM 停 1 秒后的 tick 数与漂移") as c:
        n0, j0, i0 = ticks(g)
        proc = g.proc.popen
        proc.send_signal(signal.SIGSTOP)
        try:
            time.sleep(1)  # 故意剥夺 VMM 一秒 CPU，制造 1000 个积压的 tick。
        finally:
            proc.send_signal(signal.SIGCONT)
        # 两种策略的测量窗口一样长：停机 1 秒，恢复运行 2 秒，每个 IRQ0 应贡献一个 jiffy。
        time.sleep(2)
        n1, j1, i1 = ticks(g)
        ms, jd, irq = (n1 - n0) // 1_000_000, j1 - j0, i1 - i0
        drift = ms - jd
        t.say(f"   elapsed {ms} ms, jiffies +{jd}, IRQ0 +{irq}, drift {drift} ms")
        c.true(f"IRQ0 +{irq}, jiffies +{jd}", abs(irq - jd) <= 10)
        c.true(f"drift: {drift} ms", abs(drift) <= 50 if policy == "on" else drift >= 500)
        if mode == "split":
            info = g.monitor("info irqchip")
            c.match(info, f"^pit: reinject {policy}, ")
            merged, = re.findall(r"coalesced (\d+),", info)
            if policy == "on":
                backlog, = re.findall(r"backlog (\d+),", info)
                c.eq("coalesced", int(merged), 0)
                c.true(f"backlog: {backlog}", int(backlog) <= 2)
            else:
                c.true(f"coalesced: {merged}", int(merged) >= 500)
        shutdown(c, g)


def auto_tests(t: Suite) -> None:
    ready = t.setup()
    command_line(t)
    if not ready:
        return
    # 常规启动与周期 tick 实验分开，每批不超过 2 GiB；测漂移时也避免其它 guest 集中启动。
    guests = {}
    for mode in MODES:
        args = ("--kernel-irqchip", mode)
        disk = t.disk(f"{mode}.img", 16 << 20)
        main = t.vmm(mode, *args, "--drive", f"id=d0,file={disk}", "--device", "ahci,drive=d0",
                     "--exit-stats", t.work / f"{mode}.stats", append="pci=nomsi")
        pic = t.vmm(f"pic-{mode}", *args, append="noapic lapic=notscdeadline", stdin=subprocess.PIPE)
        pit = t.vmm(f"pit-{mode}", *args, append="no-kvmclock")
        guests[mode] = main, pic, pit
    for mode, (main, pic, pit) in guests.items():
        main_boot(t, mode, main)
        legacy(t, mode, pic, pit)

    periodic = {(mode, policy): t.vmm(f"{mode}-{policy}", "--kernel-irqchip", mode, "--pit-reinject", policy,
                                     append=PERIODIC) for mode in MODES for policy in ("on", "off")}
    for (mode, policy), g in periodic.items():
        reinject(t, mode, policy, g)


def manual_guide() -> None:
    vmtest.guide("在 host 真实过载下对比补发策略",
                 r"""# 另开终端制造负载：stress-ng --cpu $(nproc) --timeout 60
./build/vmm --mode linux --kernel-irqchip split --pit-reinject off \
    --append 'lapic=notscdeadline noapictimer nohz=off highres=off' \
    --monitor /tmp/mon.sock \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
# guest 里每隔几秒看一次：
awk '/^now at/{n=$3} /^jiffies:/{j=$2} END{print n/1e6 - j}' /proc/timer_list
# host 上：socat - UNIX-CONNECT:/tmp/mon.sock，输入 info irqchip""",
                 """reinject off 时差值随负载持续增大，info irqchip 的 coalesced 增长；
换成 --pit-reinject on 差值保持在几毫秒内，acks 跟着 irqs 增长""")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
