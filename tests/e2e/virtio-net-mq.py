#!/usr/bin/env python3
# tests/e2e/virtio-net-mq.py — virtio-net 多队列：协商 MQ、绑定 CPU 的流回到同号接收队列、多条流分到各队列、改对数与设备复位时 TAP 队列挂上摘下、queues=1 设备不变
#
# 队列编号、控制队列的位置、VQ_PAIRS_SET 的检查由单元测试 virtio_net_test
# 验证，多队列 TAP 的分流和挂摘由 netdev_test 在真实 TAP 上验证；这里验证
# 真实的 vmm 程序、真实的多队列 TAP 和真实的 Linux 驱动之间的配合。

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmnet import ready
from vmtap import GUEST, Tap
from vmtest import Suite

PAIRS = 4
# tun 对没有流表记录的流按哈希选队列。按独立均匀散列估算，64 条流漏掉任一队列的概率至多 4 × (3/4)^64。
FLOWS = 64


def command_line(t: Suite) -> None:
    with t.case("queues= 超出范围") as c:
        c.parse_error("queues", "--netdev", "tap,id=n0,ifname=t0,queues=17",
                    "--device", "virtio-net-pci,netdev=n0")
    with t.case("--netdev help 列出 queues") as c:
        p = t.start("help", t.paths.vmm, "--netdev", "help")
        c.eq("exit code", p.wait(), 0)
        c.match(p.out, "^  tap .*queues")


def multi(t: Suite, m: Tap) -> None:
    g = m.g
    with t.case(f"驱动协商 MQ，用满 {PAIRS} 对，每个接收队列一个 MSI-X 向量，TAP 挂着 {PAIRS} 个队列") as c:
        m.features(c)
        c.eq("channels", g.out("ethchan eth0"), f"CHANNELS max={PAIRS} combined={PAIRS}")
        c.eq("input vectors", g.out("grep -ac virtio0-input /proc/interrupts"), str(PAIRS))
        m.up()
        m.tap_queues(c, PAIRS)

    m.pinned(t)
    with t.case(f"host 发来 {FLOWS} 条流：每个接收队列都有中断") as c:
        before = m.irqs()
        m.udp(FLOWS)
        m.ns.run("ping", "-c", 1, "-W", 5, GUEST)
        delta = m.delta(before)
        c.true(f"interrupts on all queues: {delta}", all(n > 0 for n in delta))

    # VirtIO Network Device 规定 VQ_PAIRS_SET 生效后不能再往多出来的接收队列放包。
    # 仍然绑在 CPU 2 上下载，这次连队列 2 的中断增量也必须正好是 0。
    with t.case("ethtool -L combined 1：TAP 摘下其余队列，下载只用接收队列 0") as c:
        c.eq("channels", g.out("ethchan eth0 1"), f"CHANNELS max={PAIRS} combined=1")
        m.tap_queues(c, 1)
        before = m.irqs()
        m.download(c, 2)
        delta = m.delta(before)
        c.true(f"interrupts only on input.0: {delta}", delta[0] > 0 and not any(delta[1:]))

    with t.case(f"ethtool -L combined {PAIRS}：TAP 队列重新挂上，回包又进绑定 CPU 的队列") as c:
        c.eq("channels", g.out(f"ethchan eth0 {PAIRS}"), f"CHANNELS max={PAIRS} combined={PAIRS}")
        m.tap_queues(c, PAIRS)
        before = m.irqs()
        m.download(c, 3)
        c.true("no input.3 interrupts", m.delta(before)[3] > 0)

    with t.case(f"驱动解绑（设备复位）后 TAP 只挂一个队列，重新绑定后回到 {PAIRS} 对") as c:
        m.rebind(c)
        before = m.irqs()
        m.download(c, 1)
        c.true("no input.1 interrupts", m.delta(before)[1] > 0)
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.log, "needs reset")

    with t.case("host 侧每个 TAP 队列都有收发（netdev 关闭时的分队列计数）") as c:
        for q in range(PAIRS):
            c.match(g.log, rf"netdev n0: queue {q} rx [1-9]\d* frames, tx [1-9]\d* frames")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    command_line(t)
    if not setup or not ready(t, "guest 网络用例"):
        return
    one = Tap(t, "single", queues=1, smp=PAIRS)
    mq = Tap(t, "mq", queues=PAIRS, smp=PAIRS)
    with t.case("e1000 拒绝 queues>1 的 netdev") as c:
        c.refuses("the 82540EM has one", "--netdev", "tap,id=n0,ifname=t0,queues=2", "--device", "e1000,netdev=n0")
    with t.case("单队列：不提供 MQ，协商结果和单队列网卡相同，驱动只看到一个通道") as c:
        one.features(c)
        c.eq("channels", one.g.out("ethchan eth0"), "CHANNELS max=1 combined=1")
        one.up()
        one.download(c)
        c.eq("exit code", one.g.poweroff(), 0)
    multi(t, mq)


def manual_guide() -> None:
    vmtest.guide("单队列与多队列的吞吐对比（Arch guest，iperf3 -P）",
                 "python3 tests/net_iperf.py --help",
                 "同一镜像分别用 queues=1 和 queues=N（--smp N），跑 iperf3 -P N 两个方向；\n"
                 "网卡没有写 iothreads= 时，各对队列都在同一个 I/O 线程上处理，多队列不会带来明显的吞吐提升")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
