#!/usr/bin/env python3
# tests/e2e/vhost-net.py — vhost-net 后端的 virtio-net：feature 与用户态后端相同、每对一个线程、收发不唤醒 I/O 线程、控制命令改 TAP、收包时复位、MMIO transport
#
# 交给 vhost 的参数、停止和恢复的次序由单元测试 vhost_net_test 验证，TAP 的过滤
# 和排空由 netdev_test 在真实 TAP 上验证；这里验证真实的 vmm、vhost-net、多队列
# TAP 和 Linux 驱动之间的配合，并和 vhost=off 对照：guest 看到的设备相同，
# 而 VMM 的 I/O 线程不再为收发醒来。

import os
import sys
from pathlib import Path
from typing import NamedTuple

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmnet import ready
from vmtap import GUEST, HOST, MAC, NEW_MAC, Tap
from vmm_counters import io_wakeups, msix_messages, voluntary
from vmtest import Case, Guest, Suite

PAIRS, FLOWS, FILTER = 4, 64, 200
FEATURES = "cat /sys/class/net/eth0/device/features"


def workers(g: Guest) -> list[int]:
    # vhost-<打开设备的线程号> 随内核配置是 VMM 的线程或独立内核线程。线程号属于最外层 pid
    # namespace，所以 VMM 自己的线程只认前缀。别的进程可能在遍历 /proc 期间退出。
    pid = g.proc.popen.pid
    tasks = [p for p in Path(f"/proc/{pid}/task").iterdir() if (p / "comm").read_text().startswith("vhost-")]
    for comm in Path("/proc").glob("[0-9]*/comm"):
        try:
            if comm.read_text().strip() == f"vhost-{pid}":
                tasks.append(comm.parent)
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue
    return [voluntary(p) for p in tasks]


class Sample(NamedTuple):
    features: str
    threads: int
    io: int
    vhost: int
    sent: int


def compare(c: Case, m: Tap) -> Sample:
    g = m.g
    bits = g.out(FEATURES)
    # 对照组也得读到协商结果，两个空串相等不能证明切换后端没有改变设备。
    c.match(bits, r"\A[01]*1[01]*\Z")
    c.eq("channels", g.out("ethchan eth0"), f"CHANNELS max={PAIRS} combined={PAIRS}")
    m.up()
    # monitor 和 testagent 的串口也由 I/O 线程处理。把 monitor、下载命令正文和哈希输出放在
    # 唤醒次数的采样窗口之外，避免把分批送回串口的字节当成网卡收发的开销。
    # 同样的 16 MiB 连续下载四次，摊薄命令本身进出串口的固定开销；用户态后端一次唤醒
    # 能处理多少帧随调度而变，只传一次时它也可能只醒几十次。
    g.run(f"""cat > /tmp/get <<'EOF'
set -eo pipefail
for i in 1 2 3 4; do wget -q -O - http://{HOST}:8080/blob | sha256sum; done > /tmp/sums
EOF""")
    before = workers(g)
    sent = msix_messages(g, "virtio-net-pci")
    io = io_wakeups(g)
    g.run("sh /tmp/get")
    io = io_wakeups(g) - io
    sent = msix_messages(g, "virtio-net-pci") - sent
    after = workers(g)
    c.eq("downloads", g.out("cat /tmp/sums").splitlines(), [f"{m.peer.blob_sha256}  -"] * 4)
    m.upload(c)
    c.eq("exit code", g.poweroff(), 0)
    return Sample(bits, len(after), io, sum(after) - sum(before), sent)


def control(t: Suite, m: Tap) -> None:
    g = m.g
    m.pinned(t)
    # 命令归还之后设备不能再往多出来的接收队列放包，所以增量必须正好是 0。
    with t.case(f"ethtool -L combined 1：host 发 {FLOWS} 条流加一次下载，只有接收队列 0 有中断") as c:
        c.eq("channels", g.out("ethchan eth0 1"), f"CHANNELS max={PAIRS} combined=1")
        m.tap_queues(c, 1)
        before = m.irqs()
        m.udp(FLOWS)
        m.download(c)
        delta = m.delta(before)
        c.true(f"interrupts only on input.0: {delta}", delta[0] > 0 and not any(delta[1:]))
    with t.case(f"ethtool -L combined {PAIRS}：接收队列 3 又在接收") as c:
        c.eq("channels", g.out(f"ethchan eth0 {PAIRS}"), f"CHANNELS max={PAIRS} combined={PAIRS}")
        m.tap_queues(c, PAIRS)
        before = m.irqs()
        m.download(c, 3)
        c.true("no interrupts on input.3", m.delta(before)[3] > 0)
    with t.case(f"接收过滤：{FILTER} 个发往别人 MAC 的帧在 TAP 上被丢掉，promisc 之后全部收到") as c:
        filtered = m.filter_round(c, MAC, FILTER)
        g.run("ip link set eth0 promisc on")
        promisc = m.filter_round(c, MAC, FILTER)
        g.run("ip link set eth0 promisc off")
        c.true(f"filtered: {filtered}", filtered < FILTER // 2)
        c.true(f"promisc: {promisc}", promisc >= FILTER)
    with t.case(f"运行中改 MAC：host 按新 MAC {NEW_MAC} 发的 ping 得到应答") as c:
        g.run(f"ip link set eth0 address {NEW_MAC}")
        c.eq("new MAC", g.out("cat /sys/class/net/eth0/address"), NEW_MAC)
        m.filter_round(c, NEW_MAC, FILTER)
    with t.case("关掉 rx-gro-hw（GUEST_OFFLOADS_SET）之后下载和上传照样完整") as c:
        c.has(g.out("ethfeat eth0 rx-gro-hw off"), "rx-gro-hw: off")
        m.download(c)
        m.upload(c)
        c.eq("exit code", g.poweroff(), 0)


def reset(t: Suite, m: Tap) -> None:
    with t.case("驱动解绑后 TAP 只挂一个队列，重新绑定后照常收发") as c:
        m.up()
        m.download(c)
        m.rebind(c)
        m.download(c)
    # vhost 没停干净时可能往新内核的内存里写。等 ping 确实开始发包，再让 guest 复位。
    with t.case("host 不停发包时 reboot -f，新内核照常启动和收发") as c:
        ping = m.ns.start("flood", "stdbuf", "-oL", "ping", "-f", "-w", 60, GUEST)
        ping.out.wait(r"^PING [^\n]*\n\.")
        with m.g.reboot():
            m.g.start("reboot -f")
        m.up()
        m.download(c)
        m.upload(c)
        c.true("ping stopped during reboot", ping.popen.poll() is None)
        ping.kill()
        c.eq("exit code", m.g.poweroff(), 0)
        c.lacks(m.g.log, "needs reset")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    with t.case("--netdev help 列出 vhost") as c:
        p = t.start("help", t.paths.vmm, "--netdev", "help")
        c.eq("exit code", p.wait(), 0)
        c.has(p.out, "vhost=on|off")
    if not setup:
        return
    tap = ["--netdev", "tap,id=n0,ifname=t0,vhost=on", "--device"]
    with t.case("vhost=on 和 packed=on 不能一起用") as c:
        c.refuses("handed over as split virtqueues", *tap, "virtio-net-pci,netdev=n0,packed=on")
    with t.case("e1000 不能用 vhost=on 的 netdev") as c:
        c.refuses("vhost=on needs a virtio NIC", *tap, "e1000,netdev=n0")
    if not ready(t, "guest 网络用例"):
        return
    try:
        os.close(os.open("/dev/vhost-net", os.O_RDWR))
    except OSError as e:
        t.skip("vhost-net 用例", f"{e}: load the vhost_net module and give this user read-write access")
        return

    def boot(name: str, dev: str = "virtio-net-pci", vhost: str = "on") -> Tap:
        return Tap(t, name, f"{dev},mac={MAC}", queues=PAIRS, smp=PAIRS, netdev=f",vhost={vhost}")

    plain, kernel, ctrl, reboot = boot("plain", vhost="off"), boot("kernel"), boot("control"), boot("reset")
    with t.case("vhost=off：收发由 I/O 线程处理，没有 vhost 线程") as c:
        off = compare(c, plain)
        c.eq("vhost threads", off.threads, 0)
    with t.case("vhost=on：guest 协商到的 feature 和通道数与 vhost=off 相同，两个方向的数据完整") as c:
        on = compare(c, kernel)
        c.eq("negotiated features", on.features, off.features)
    # 下载期间 I/O 线程只为串口和 monitor 醒来，用户态后端则每批帧、每次补 buffer 都要醒。
    with t.case("每对队列一个 vhost 线程；下载期间 I/O 线程醒来次数不到 vhost=off 时的十分之一，vhost 线程醒来") as c:
        c.eq("vhost threads", on.threads, PAIRS)
        c.true(f"I/O thread wakeups: on={on.io}, off={off.io}", on.io * 10 < off.io)
        c.true(f"vhost wakeups: {on.vhost}", on.vhost > 0)
    # 只比下载期间的增量。向量路由建立前收到的帧（如 IPv6 组播）靠 I/O 线程中转，可能到下载
    # 开始后才被处理。eventfd 合并计数，每向量至多一次；若下载仍走中转，则每批帧都要发消息。
    with t.case("中断由 vhost 经 irqfd 直接进 KVM：下载期间 VMM 自己没有中转") as c:
        c.true(f"MSI-X messages: {on.sent}", 0 <= on.sent <= PAIRS * 2 + 1)

    # 每台 512 MiB，等对照组退出才有位置启动另外两台。
    relay = boot("relay", "virtio-net-pci,irqfd=off,ioeventfd=off")
    mmio = boot("mmio", "virtio-net-mmio")
    with t.case("控制队列：启用网卡"):
        ctrl.up()
    control(t, ctrl)
    reset(t, reboot)
    with t.case("irqfd=off,ioeventfd=off：中断由 I/O 线程中转，数据完整") as c:
        relay.up()
        relay.download(c)
        c.true("no MSI-X messages", msix_messages(relay.g, "virtio-net-pci") > 0)
        relay.upload(c)
        c.eq("exit code", relay.g.poweroff(), 0)
    with t.case("virtio-net-mmio：同一套 vhost 代码换 transport，feature 相同，数据完整") as c:
        c.eq("negotiated features", mmio.g.out(FEATURES), off.features)
        mmio.up()
        mmio.download(c)
        mmio.upload(c)
        c.eq("exit code", mmio.g.poweroff(), 0)


def manual_guide() -> None:
    vmtest.guide("用户态后端与 vhost-net 的吞吐对比（Arch guest，iperf3）",
                 "python3 tests/net_iperf.py --devices virtio-net-pci --netdev-props vhost=off --netdev-props vhost=on",
                 "同一镜像分别用两种后端跑 TCP 两个方向和 UDP 小包，每行给出吞吐和每单位流量的 exit 次数")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
