#!/usr/bin/env python3
# tests/e2e/virtio-net.py — virtio-net：协商、双向 ping 和 TCP（GSO、校验和）、接收过滤、改 MAC、环满暂停恢复、关 rx-gro-hw、整机复位
#
#   没改过的 Linux virtio_net 驱动绑上 virtio-net-pci（后端是带 IFF_VNET_HDR
#   的 TAP）：协商出的 feature、双向 ping、TCP 双向传输（哈希一致、GSO 帧
#   确实走了、两端校验和错误为 0）、接收过滤（不是自己的单播被设备丢掉，
#   promisc 之后收到）、运行中改 MAC、UDP 洪泛时环满暂停再恢复；guest 关掉
#   rx-gro-hw 之后 TAP 不再给它 GSO 帧；split irqchip 下整机复位之后 MAC
#   恢复、收发照常
#
# 网络头的规则、接收 buffer 的用法、过滤和控制队列命令由单元测试
# virtio_net_test 验证；这里验证真实的 vmm 程序、真实的 TAP 和真实的
# Linux 驱动之间的配合。

import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmnet import ready
from vmtap import GUEST, HOST, MAC, NEW_MAC, Tap
from vmtest import Case, Suite

FILTER = 200
# guest 网卡 down 时驱动不处理接收队列。填满 256 项的环、再填满 tun 的队列（txqueuelen 1000），
# host 内核就开始丢包。这个数量足够保证后端因环满暂停。
FLOOD = 3000
ADDR = "cat /sys/class/net/eth0/address"


def command_line(t: Suite) -> None:
    tap = ["--netdev", "tap,id=n0,ifname=t0", "--device"]
    with t.case("--device virtio-net-pci 必须指定 netdev=") as c:
        c.parse_error("--device virtio-net-pci: missing property 'netdev'", *tap, "virtio-net-pci")
    with t.case("mac= 不能是组播地址") as c:
        c.parse_error("mac '01:00:5e:00:00:01' is a multicast address", *tap,
                    "virtio-net-pci,netdev=n0,mac=01:00:5e:00:00:01")
    with t.case("--device help 列出 virtio-net-pci") as c:
        p = t.start("help", t.paths.vmm, "--device", "help")
        c.eq("exit code", p.wait(), 0)
        c.match(p.out, "^  virtio-net-pci +virtio NIC")


def tcp_errors(snmp: str) -> int:
    fields, values = [s.split() for s in snmp.splitlines() if s.startswith("Tcp:")]
    return int(values[fields.index("InCsumErrors")])


def shutdown(c: Case, m: Tap) -> None:
    # 哈希一致还不够：校验和错的段被对端丢弃后会重传，数据最后照样完整到达。
    c.eq("guest InCsumErrors", tcp_errors(m.g.out("cat /proc/net/snmp")), 0)
    c.eq("exit code", m.g.poweroff(), 0)
    c.eq("host InCsumErrors", tcp_errors(m.ns.run("cat", "/proc/net/snmp")), 0)


def host_drops(m: Tap) -> int:
    # tun 的 ptr_ring 满了，丢包记在接口的 tx dropped；qdisc 的丢包记在 tc 的 drops。
    link = json.loads(m.ns.run("ip", "-j", "-s", "link", "show", "tap0"))
    qdisc = json.loads(m.ns.run("tc", "-j", "-s", "qdisc", "show", "dev", "tap0"))
    return link[0]["stats64"]["tx"]["dropped"] + sum(q.get("drops", 0) for q in qdisc)


def flood(m: Tap) -> None:
    m.g.run("ip link set eth0 down")
    before = m.received()
    dropped = host_drops(m)
    m.udp(FLOOD, flows=False)
    # VMM 没见到这些包，只能扣掉洪泛期间的增量，别让前面传输的丢包掩盖设备丢帧。
    lost = host_drops(m) - dropped
    m.up(address=False)
    # 驱动消费、补 buffer 并 kick 才恢复读 TAP。丢了 kick 就等不到 ping 应答；应答回来时，
    # 排在 ping 前面的帧都已交给 guest。若环满时设备直接丢帧而不返回 FULL，增量就不够。
    # 这里只设下限，因为还会收到 ping 和同时段的其他流量。
    m.ns.run("ping", "-c", 1, "-W", 5, GUEST)
    after = m.received()
    if after - before < FLOOD - lost:
        raise vmtest.Failed(f"rx_packets {before} -> {after}, want at least {FLOOD} - {lost} more")


def main_cases(t: Suite, m: Tap) -> None:
    g = m.g
    with t.case("驱动探测：virtio_net 绑定，MAC 来自 mac=，协商到设备提供的全部 feature") as c:
        c.eq("driver", g.out("basename $(readlink /sys/class/net/eth0/device/driver)"), "virtio_net")
        c.eq("MAC", g.out(ADDR), MAC)
        m.features(c)
        m.up()
    with t.case("guest 和 host 互相 ping 通") as c:
        m.ping(c)
    with t.case("host -> guest TCP：64 MiB 随机数据，guest 端哈希与 host 一致") as c:
        m.download(c)
    with t.case("guest -> host TCP：16 MiB 随机数据，host 端哈希与 guest 一致") as c:
        m.upload(c, 16)

    # 非混杂模式下只有 ping 和零星组播（IPv6 ND/MLD）通过。设备的丢包数在关机时才能读到。
    with t.case(f"接收过滤：{FILTER} 个发往别人 MAC 的帧被设备丢掉，promisc 之后全部收到") as c:
        filtered = m.filter_round(c, MAC, FILTER)
        g.run("ip link set eth0 promisc on")
        promisc = m.filter_round(c, MAC, FILTER)
        g.run("ip link set eth0 promisc off")
        c.true(f"filtered: {filtered}", filtered < FILTER // 2)
        c.true(f"promisc: {promisc}", promisc >= FILTER)
    # 控制队列 MAC_ADDR_SET 没更新过滤地址时，发往新 MAC 的帧会被丢掉。
    with t.case(f"运行中改 MAC：host 按新 MAC {NEW_MAC} 发的 ping 得到应答") as c:
        g.run(f"ip link set eth0 address {NEW_MAC}")
        c.eq("new MAC", g.out(ADDR), NEW_MAC)
        m.filter_round(c, NEW_MAC, 0)
    with t.case(f"guest 网卡 down 时 host 发 {FLOOD} 个 UDP 包：后端因环满暂停，up 之后除 host 内核丢的外 guest 一个不少地收到") as c:
        flood(m)
    with t.case("中断：接收队列有自己的 MSI-X 向量，计数在涨") as c:
        irqs = g.out("cat /proc/interrupts")
        c.match(irqs, r": +[1-9]\d* +PCI-MSIX-[0-9:.]+ +[0-9]+-edge +virtio0-input\.0")
        c.has(irqs, "virtio0-output.0")

    with t.case("offload：两个方向都走了 GSO，host 和 guest 的 TCP 校验和错误都为 0") as c:
        shutdown(c, m)
        # 两个方向都有大帧整帧经过网络头，而不是 TAP 或 guest 先切成了小帧。
        c.match(g.log, r"netdev n0: gso frames rx [1-9]\d*, tx [1-9]\d*")
    with t.case("后端统计：过滤丢包数和环满暂停次数") as c:
        stats = g.log.wait(r"netdev n0: rx \d+ frames, (\d+) dropped by the NIC, (\d+) pauses")
        c.true(f"NIC drops: {stats[1]}", int(stats[1]) >= FILTER)
        # 收齐不代表测到了流控，环必须至少满过一次，让后端暂停读 TAP。
        c.true("RX ring never full", int(stats[2]) > 0)


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    command_line(t)
    if not setup or not ready(t, "guest 网络用例"):
        return
    main = Tap(t, "main", blob=64)
    off = Tap(t, "off", blob=64)
    reset = Tap(t, "reset", blob=64, extra=("--kernel-irqchip", "split"))
    main_cases(t, main)
    # GUEST_OFFLOADS_SET 去掉 TSO4/6、保留 CSUM，TAP 跟着只开 CSUM，host 先切成 MTU 大小再交给 TAP。
    with t.case("TAP 不再交 GSO 帧，下载照样完整，校验和没有错") as c:
        off.up()
        c.has(off.g.out("ethfeat eth0 rx-gro-hw off"), "rx-gro-hw: off")
        off.download(c)
        shutdown(c, off)
        c.match(off.g.log, r"netdev n0: gso frames rx 0,")
    with t.case("reboot -f 之后 MAC 回到 mac= 的值，驱动重新协商，收发照常") as c:
        g = reset.g
        reset.up()
        g.run(f"ip link set eth0 address {NEW_MAC}")
        c.eq("MAC before reboot", g.out(ADDR), NEW_MAC)
        reset.download(c)
        with g.reboot():
            g.start("reboot -f")
        c.eq("MAC after reboot", g.out(ADDR), MAC)
        reset.up()
        reset.download(c)
        c.has(g.out(f"ping -c 3 -W 2 {HOST}"), "3 packets transmitted, 3 packets received, 0% packet loss")
        c.has(g.out("cat /proc/interrupts"), "virtio0-input.0")
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.log, "needs reset")


def manual_guide() -> None:
    vmtest.guide("和 e1000 比较每帧的 exit 次数和吞吐（Arch guest，iperf3）",
                 "python3 tests/net_iperf.py --help",
                 "同一镜像分别挂 e1000 和 virtio-net-pci，跑 iperf3 TCP 两个方向和 UDP 小包，\n"
                 "按 VMM 的 --exit-stats 算每帧的 exit 次数")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
