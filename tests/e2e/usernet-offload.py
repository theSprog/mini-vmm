#!/usr/bin/env python3
# tests/e2e/usernet-offload.py — --netdev user 和网卡分工：virtio-net 上校验和与分段留给对方，两个方向都走大段；关掉之后和 e1000 上，每一帧都是完整的
#
# 收下大段的 guest 不检查留给网卡的校验和，也不管段是不是切得开，填错了也照样收到正确的内容。所以有
# 一组用例让 Arch guest 把包转发给自己里面的另一个 namespace，中间的虚拟网卡关掉所有 offload：guest
# 内核只好按协议栈的说明切段、填校验和，再由另一端逐段检查。协议栈怎样处理重传、窗口和对端的 MSS 由
# 单元测试 usernet_offload_test 验证。
#
# 需要非特权 user namespace、dnsmasq 和 tcpdump，缺了整个 suite SKIP；没有 Arch 镜像时那一组 SKIP，
# 见 tools/build_arch_image.sh。

import hashlib
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from usernet import BIG, FAR, FAR2, FAR6, GUEST, distro, dump, ipv6_ready, online, poweroff
from tcp_peer import digest
from vmnet import Internet, counters, ready, sha256, upload
from vmtest import Case, Guest, Suite


# 以太网首部加上 1500 字节的 MTU。tcpdump 的 greater 包含边界。
LARGE = "greater 1515"
FEATURES = ("tx-checksum-ip-generic", "tx-tcp-segmentation", "tx-tcp6-segmentation")
INNER = "10.0.2.100"
INNER6 = "fd6d:766d:6d00::100"
INSIDE = "ip netns exec inside "


def boot(t: Suite, nic: str) -> Guest:
    net = Internet(t)
    net.shell("add_ipv6")
    net.peer("far", "tcp_peer.py", *(f"{peer}:{port}" for port in ("7000=hash", "7001=bytes")
                                     for peer in (FAR, FAR2, FAR6)))
    return t.vmm(nic, "--netdev", f"user,id=n0,pcap={t.work}/{nic}.pcap", "--device",
                 f"{nic},netdev=n0", mem="512M", append="ip=dhcp", wrap=net.at("vmm"))


def frames(path: Path, expr: str) -> int:
    return len(dump(path, "tcp and " + expr, verbose=False).splitlines())


def healthy(c: Case, g: Guest, prefix: str = "") -> None:
    v6 = dict(line.split() for line in g.out(prefix + "cat /proc/net/snmp6").splitlines())
    tcp = counters(g.out(prefix + "cat /proc/net/snmp"), "Tcp")
    c.eq("IPv6 errors", (v6["Ip6InHdrErrors"], v6["Ip6InTruncatedPkts"]), ("0", "0"))
    c.eq("TCP errors", (tcp["InErrs"], tcp["InCsumErrors"]), (0, 0))


def transfer(c: Case, g: Guest) -> None:
    ipv6_ready(g)
    want = upload(g, BIG)
    # 前一半用网卡的 offload，关掉之后和另一个地址再来一遍，抓包里凭地址分得开。
    peers = (FAR, FAR6) if g.name == "e1000" else (FAR, FAR6, FAR2)
    for peer in peers:
        if peer == FAR2:
            for feature in (*FEATURES, "rx-gro-hw"):
                c.eq(feature, g.out(f"ethfeat eth0 {feature} off"), f"{feature}: off")
        c.eq(f"upload to {peer}", g.out(f"nc {peer} 7000 < /tmp/up"), want)
        c.eq(f"download from {peer}", sha256(g, f"echo {BIG} | nc {peer} 7001"), digest(BIG))
    healthy(c, g)
    c.eq("exit code", g.poweroff(), 0)
    c.lacks(g.log, ".bad_")


def forward(c: Case, g: Guest, net: Internet) -> None:
    www = net.work / "www"
    data = os.urandom(BIG)
    (www / "file").write_bytes(data)
    (www / "ethfeat").write_bytes(subprocess.check_output(
        ["bsdtar", "-xOf", c.suite.paths.initrd, "./sbin/ethfeat"], timeout=30))
    nic = online(g, ipv6=True)
    g.run(f"curl -fsS http://{FAR}:8080/ethfeat -o /tmp/ethfeat && chmod +x /tmp/ethfeat")
    c.eq("driver", g.out(f"basename $(readlink /sys/class/net/{nic}/device/driver)"), "virtio_net")

    # guest 替里面的 namespace 应答 ARP 和邻居请求，再把包转发给它。
    g.run("ip netns add inside && ip link add outer type veth peer name inner netns inside && "
          f"ip link set outer up && {INSIDE}ip link set inner up && {INSIDE}ip addr add {INNER}/24 dev inner && "
          f"{INSIDE}ip addr add {INNER6}/64 dev inner nodad")
    for feature in FEATURES:
        c.eq(feature, g.out(f"/tmp/ethfeat outer {feature} off"), f"{feature}: off")
    g.run("sysctl -qw net.ipv4.ip_forward=1 net.ipv6.conf.all.forwarding=1 net.ipv6.conf.all.proxy_ndp=1 "
          f"net.ipv4.conf.{nic}.proxy_arp=1 && ip route add {INNER} dev outer && ip -6 route add {INNER6} dev outer && "
          f"ip -6 neigh add proxy {INNER6} dev {nic}")
    link = g.out("ip -6 -o addr show dev outer scope link").split()[3].split("/")[0]
    g.run(f"{INSIDE}ip route add default via {GUEST} && {INSIDE}ip -6 route add default via {link} dev inner")
    for peer in (FAR, f"[{FAR6}]"):
        got = sha256(g, f"{INSIDE}curl -fsS -g 'http://{peer}:8080/file'")
        c.eq(peer, got, hashlib.sha256(data).hexdigest())
    healthy(c, g, INSIDE)
    sizes = g.out("nstat -asz IpFragFails Ip6InTooBigErrors")
    for key in ("IpFragFails", "Ip6InTooBigErrors"):
        c.match(sizes, rf"^{key}\s+0\s")

    # 确实在这里切开了：到达的段不比文件除以 MTU 少，协议栈发出的帧却大。
    segments = int(g.out(f"{INSIDE}cat /sys/class/net/inner/statistics/rx_packets"))
    c.true(f"want single segments, got {segments}", segments >= 2 * BIG // 1500)
    poweroff(c, g)
    for peer in (INNER, INNER6):
        c.true(f"large frames to {peer}", frames(net.work / "n0.pcap", f"dst host {peer} and {LARGE}"))


def auto_tests(t: Suite) -> None:
    if not t.setup() or not ready(t, "usernet-offload", "dnsmasq", "tcpdump"):
        return
    virtio = boot(t, "virtio-net-pci")
    e1000 = boot(t, "e1000")
    net = Internet(t)
    net.shell("add_ipv6")
    arch = distro(t, net, f",pcap={net.work}/n0.pcap", "virtio-net-pci", ipv6=True)
    path = t.work / "virtio-net-pci.pcap"
    with t.case("virtio-net：上传和下载的内容都对，IPv4 和 IPv6，打开和关闭 offload") as c:
        transfer(c, virtio)
    with t.case("打开时两个方向都有超过 MTU 的帧，IPv4 和 IPv6 都有") as c:
        for peer in (FAR, FAR6):
            for way in ("src", "dst"):
                c.true(f"large frames with {way} {peer}", frames(path, f"{way} host {peer} and {LARGE}"))
    with t.case("关闭之后没有一帧超过 MTU") as c:
        c.true("want frames", frames(path, f"host {FAR2}"))
        c.eq("large frames", frames(path, f"host {FAR2} and {LARGE}"), 0)
    with t.case("e1000：内容都对，没有一帧超过 MTU，协议栈自己算的校验和都对") as c:
        transfer(c, e1000)
        path = t.work / "e1000.pcap"
        c.eq("large frames", frames(path, LARGE), 0)
        text = dump(path, f"tcp and (src host {FAR} or src host {FAR6})")
        c.eq("checksums", set(re.findall(r"cksum 0x[0-9a-f]+ \(([a-z]+)", text)), {"correct"})
        c.lacks(text, "truncated")
        # 校验和值本身也可能以 bad 结尾，例如 cksum 0xabad (correct)。
        c.eq("tcpdump errors", re.findall(r"bad [a-z]+", text), [])
    if arch:
        with t.case("Arch guest 把大段转发出去：内核切得开，另一端逐段检查，没有一段的校验和是错的") as c:
            forward(c, arch, net)


def manual_guide() -> None:
    vmtest.guide("比较各种网络后端的吞吐、CPU 开销和 exit 次数",
                 "python3 tests/net_compare.py --help",
                 "每个后端各启动一个 guest，用 iperf3 跑上传和下载。机器上不能有别的负载，否则数字没有意义")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
