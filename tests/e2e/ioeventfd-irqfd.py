#!/usr/bin/env python3
# tests/e2e/ioeventfd-irqfd.py — ioeventfd 与 irqfd：virtio 队列通知不进用户态、MSI-X 经 GSI 路由注入，改目标 CPU 时路由跟上，与关闭快路的对照组比较 exit
#
#   virtio-*-pci 的队列通知走 ioeventfd：guest 写 notify 地址由 KVM 直接唤醒
#   设备线程，不再以 MMIO exit 回到用户态
#   MSI-X 走 GSI 路由 + irqfd：设备线程写 eventfd，KVM 按路由注入；guest 改
#   向量的目标 CPU 时路由跟着更新
#   两条快路各有一个设备属性（ioeventfd=on|off、irqfd=on|off），关掉就是
#   对照组：同一个二进制、同一个 guest，只差这两个属性
#
# 判据的来源：
#   通知：virtio-blk 的每个请求都要 guest 写一次 notify（EVENT_IDX 打开时
#     设备处理期间的请求可以不写）。exit-stats 按设备记用户态 MMIO exit，
#     bar0 的写 exit 里除了初始化时写 common cfg 的那些，就是 notify。快路
#     打开时 notify 不进用户态，bar0 写 exit 远少于 guest 数到的完成中断；
#     关掉时 notify 每次都是一个 exit，写 exit 不少于完成中断。
#   中断：info pci 打印每个设备发出的 MSI-X 消息数，括号里是其中经 irqfd 的
#     那部分；info irqchip 打印 GSI 路由表的条目数和整表提交次数。
#   改路由：blk-mq 的队列向量是内核托管的（managed affinity），写
#     smp_affinity 会被拒绝，所以用 virtio-rng 的 input 向量。guest 改它的
#     目标 CPU 时会先屏蔽这一项、改地址再解除屏蔽，VMM 在解除屏蔽时把新消息
#     写进路由，于是提交次数加一、中断落到新 CPU 上。路由没跟上时 KVM 照旧
#     按旧地址注入，中断还在原来的 CPU 上。
#
# irqfd 摘挂时机和 GSI 表的内容由单元测试 pci_bus_test 验证，ioeventfd 的
# 注册地址和长度由 virtio_pci_test 验证。

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmm_counters import stat_col
from vmtest import Suite

MAKEFILE = str(vmtest.ROOT / "Makefile")


def commits(reply: str) -> list[int]:
    found = []
    for line in reply.splitlines():
        m = re.search(r"^gsi routing: .*, (\d+) commits$", line)
        if m:
            found.append(int(m.group(1)))
    return found


def cmdline_case(t: Suite) -> None:
    t.head("命令行约束")

    with t.case("ioeventfd 和 irqfd 只认 on 和 off") as c:
        for prop, value, want in (
            ("ioeventfd", "maybe", "property 'ioeventfd' must be 'on' or 'off', not 'maybe'"),
            ("irqfd", "1", "property 'irqfd' must be 'on' or 'off', not '1'"),
        ):
            p = t.start("bad-opt", t.paths.vmm, "--mode", "linux",
                        "--device", f"virtio-rng-pci,{prop}={value}",
                        "--initrd", MAKEFILE, MAKEFILE)
            c.eq("exit code", p.wait(), 1)
            c.has(p.err, want)


def fastpath_case(t: Suite, mode: str, fp: str, g: vmtest.Guest, stats: Path) -> None:
    with t.case(f"[{mode}] ioeventfd={fp} irqfd={fp}：virtio-blk 读写，virtio-rng 改目标 CPU") as c:
        same = g.run("dd if=/dev/urandom of=/tmp/a bs=4k count=256 2>/dev/null; "
                     "dd if=/tmp/a of=/dev/vda bs=4k oflag=direct 2>/dev/null; "
                     "dd if=/dev/vda of=/tmp/b bs=4k count=256 iflag=direct 2>/dev/null; "
                     "cmp /tmp/a /tmp/b && echo DATA-SAME")
        c.eq("data round trip", same.out.strip(), "DATA-SAME")
        blk_irqs = int(g.out(
            "dd if=/dev/vda of=/dev/null bs=4k count=500 iflag=direct 2>/dev/null; "
            "awk '/virtio0-req/ {s += $2 + $3} END {print s}' /proc/interrupts"))
        irq = int(g.out("awk -F: '/virtio1-input/ {print $1 + 0}' /proc/interrupts"))
        before = [int(x) for x in g.out(
            "awk '/virtio1-input/ {print $2, $3}' /proc/interrupts").split()]
        before_irqchip = g.monitor("info irqchip")
        g.run(f"echo 2 > /proc/irq/{irq}/smp_affinity; "
              "dd if=/dev/hwrng of=/dev/null bs=64 count=200 2>/dev/null")
        after = [int(x) for x in g.out(
            "awk '/virtio1-input/ {print $2, $3}' /proc/interrupts").split()]
        after_irqchip = g.monitor("info irqchip")
        info_pci = g.monitor("info pci")
        c.eq("exit code", g.poweroff(), 0)
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")

        c.true(f"guest counted virtio-blk completions ({blk_irqs})", blk_irqs >= 500)
        # 改目标 CPU 之后读 200 次。rng 核心层可能用上一次读剩下的数据，中断数
        # 不一定正好 200，但几乎全部落在 CPU1
        c0 = after[0] - before[0]
        c1 = after[1] - before[1]
        c.true(f"virtio-rng interrupts after re-targeting: CPU0 +{c0}, CPU1 +{c1} "
               "(CPU1 should take nearly all)", c1 >= 100 and c0 < 10)

        bar0_w = stat_col(stats, "virtio-blk-pci.bar0", 4)
        first = commits(before_irqchip)
        last = commits(after_irqchip)
        first_c = first[0] if first else None
        last_c = last[-1] if last else None
        if fp == "on":
            c.has(g.log, "virtio-blk-pci: queue notifications via ioeventfd, MSI-X via irqfd")
            c.has(g.log, "virtio-rng-pci: queue notifications via ioeventfd, MSI-X via irqfd")
            c.true(f"bar0 write exits ({bar0_w}) below a tenth of the completions ({blk_irqs})",
                   bar0_w is not None and bar0_w * 10 < blk_irqs)
            # 每条消息都经 irqfd：括号里的数等于总数
            c.match(info_pci, r"^00:01\.0 virtio-blk-pci: MSI-X via irqfd, "
                              r"messages sent ([0-9]+) \(irqfd \1\), dropped 0$")
            c.match(info_pci, r"^00:02\.0 virtio-rng-pci: MSI-X via irqfd, "
                              r"messages sent ([1-9][0-9]*) \(irqfd \1\), dropped 0$")
            c.match(after_irqchip, r"^gsi routing: [0-9]+ base entries, 4 MSI routes \(GSI 24-\)")
            c.true(f"re-targeting the rng vector committed the routing table "
                   f"({first_c} -> {last_c})",
                   first_c is not None and last_c is not None and last_c > first_c)
        else:
            c.has(g.log, "virtio-blk-pci: queue notifications via MMIO exits, "
                         "MSI-X via KVM_SIGNAL_MSI")
            # 次数不会正好相等：设备处理队列期间不要求通知，这时提交的请求没有 exit，
            # 但有中断。host 越忙这样的请求越多。这里只要和快路差着量级
            c.true(f"bar0 write exits ({bar0_w}) at least half of the completions ({blk_irqs})",
                   bar0_w is not None and bar0_w * 2 >= blk_irqs)
            c.match(info_pci, r"^00:01\.0 virtio-blk-pci: MSI-X via KVM_SIGNAL_MSI, "
                              r"messages sent [1-9][0-9]* \(irqfd 0\)")
            c.match(after_irqchip, r"^gsi routing: [0-9]+ base entries, 0 MSI routes")
            # 没有 MSI 路由时改目标 CPU 不碰路由表
            c.true(f"routing table untouched without irqfd ({first_c} -> {last_c})",
                   first_c is not None and last_c is not None and last_c == first_c)


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    cmdline_case(t)
    if not setup:
        return
    t.head("快路与对照组")
    guests = {}
    # 四台 guest 各用一块盘，一起引导（总内存 1 GiB）
    for mode in ("on", "split"):
        for fp in ("on", "off"):
            disk = t.disk(f"disk-{mode}-{fp}.img", 16 << 20)
            stats = t.work / f"stats-{mode}-{fp}.txt"
            guests[(mode, fp)] = (t.vmm(
                f"fp-{mode}-{fp}", "--kernel-irqchip", mode,
                "--drive", f"id=d0,file={disk}",
                "--device", f"virtio-blk-pci,drive=d0,num-queues=1,ioeventfd={fp},irqfd={fp}",
                "--device", f"virtio-rng-pci,ioeventfd={fp},irqfd={fp}",
                "--exit-stats", str(stats), smp=2, mem="256M"), stats)
    for mode in ("on", "split"):
        for fp in ("on", "off"):
            g, stats = guests[(mode, fp)]
            fastpath_case(t, mode, fp, g, stats)


def manual_guide() -> None:
    vmtest.guide(
        "virtio-blk 和 virtio-net 打开、关闭快路的吞吐和 exit 对比",
        "python3 tests/blk_fio.py --devices virtio-blk-pci \\\n"
        "    --dev-props ioeventfd=on,irqfd=on --dev-props ioeventfd=off,irqfd=off \\\n"
        "    --dev-props ioeventfd=off,irqfd=on --dev-props ioeventfd=on,irqfd=off\n"
        "python3 tests/net_iperf.py --devices virtio-net-pci \\\n"
        "    --dev-props ioeventfd=on,irqfd=on --dev-props ioeventfd=off,irqfd=off \\\n"
        "    --dev-props ioeventfd=off,irqfd=on --dev-props ioeventfd=on,irqfd=off",
        "ioeventfd=on 的行 dev_exits 接近 0；关掉 ioeventfd 时队列深度 1 每个请求一次 exit，深度大时 EVENT_IDX 省掉一部分，吞吐明显下降。\n"
        "只关 irqfd 时 exit 次数不变，吞吐差别和反复跑同一组的波动同量级，要多跑几次再下结论")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
