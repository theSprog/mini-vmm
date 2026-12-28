#!/usr/bin/env python3
# tests/e2e/net-stream.py — --netdev stream 和 dgram：经 passt 上网，和另一台虚拟机（本 VMM 或 QEMU）直接相连，对方晚来、中途离开再回来
#
#   第一组：三台虚拟机，MAIN 有四块网卡，每块直接连着另一台，各用一种方式，每条线一个网段：
#
#     MAIN eth0 10.1.0.1 ── stream，unix，MAIN 监听 ───── 10.1.0.2 PEER（virtio-net）
#     MAIN eth1 10.1.1.1 ── dgram，UDP ────────────────── 10.1.1.2 PEER（e1000）
#     MAIN eth2 10.1.2.1 ── stream，TCP，QEMU 监听 ────── 10.1.2.2 QEMU
#     MAIN eth3 10.1.3.1 ── dgram，unix ───────────────── 10.1.3.2 QEMU
#
#   第二组：guest 的网线接到独立的进程 passt，passt 以普通进程的身份待在 tests/internet.sh 的 namespace
#   vmm 里，替 guest 访问外面。
#
# 判据：传输的内容用 sha256 核对，guest 自己的错误计数为 0；QEMU 和 passt 是没有改过的程序，说明协议
# 的格式对。帧在每个位置被切断、流控、长度错误由单元测试 netdev_stream_test 验证。
#
# 需要非特权 user namespace；第一组还要 QEMU，第二组还要 passt 和 dnsmasq，缺了相关用例 SKIP。

import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from tcp_peer import digest
from vmnet import (BYTES_PORT, ECHO_PORT, HASH_PORT, PasstNetwork, bad_packets, ready,
                   sha256, upload)
from vmtest import Guest, Netns, Suite

SMALL, BIG = 4 << 20, 20 << 20

UDP_A = "local.type=inet,local.host=127.0.0.1,local.port=5001,remote.type=inet,remote.host=127.0.0.1,remote.port=5002"
UDP_B = "local.type=inet,local.host=127.0.0.1,local.port=5002,remote.type=inet,remote.host=127.0.0.1,remote.port=5001"
NO_BAD_FRAMES = r"netdev {}: rx .* 0 errors; tx .* 0 errors"


# ------------------------------------------------------------------ 虚拟机之间
def boot_vms(t: Suite, ns: Netns) -> tuple[Guest, Guest, Guest]:
    w = t.work
    peer = t.vmm("peer", "--netdev", f"stream,id=n0,addr.type=unix,addr.path={w}/s0,reconnect-ms=20",
                 "--device", "virtio-net-pci,netdev=n0",
                 "--netdev", f"dgram,id=n1,{UDP_B}", "--device", "e1000,netdev=n1,mac=52:54:00:00:01:02",
                 wrap=ns.wrap)
    qemu = t.qemu("qemu", "-netdev", "stream,id=n0,server=on,addr.type=inet,addr.host=127.0.0.1,addr.port=5003",
                  "-device", "virtio-net-pci,netdev=n0,mac=52:54:00:00:02:02",
                  "-netdev", f"dgram,id=n1,local.type=unix,local.path={w}/d3b,remote.type=unix,remote.path={w}/d3a",
                  "-device", "virtio-net-pci,netdev=n1,mac=52:54:00:00:03:02", wrap=ns.wrap)
    # 网卡的次序就是 --device 的次序
    main = t.vmm("main",
                 "--netdev", f"stream,id=n0,server=on,addr.type=unix,addr.path={w}/s0",
                 "--device", "virtio-net-pci,netdev=n0,mac=52:54:00:00:00:01",
                 "--netdev", f"dgram,id=n1,{UDP_A}", "--device", "virtio-net-pci,netdev=n1,mac=52:54:00:00:01:01",
                 "--netdev", "stream,id=n2,addr.type=inet,addr.host=127.0.0.1,addr.port=5003,reconnect-ms=20",
                 "--device", "virtio-net-pci,netdev=n2,mac=52:54:00:00:02:01",
                 "--netdev", f"dgram,id=n3,local.type=unix,local.path={w}/d3a,remote.type=unix,remote.path={w}/d3b",
                 "--device", "virtio-net-pci,netdev=n3,mac=52:54:00:00:03:01", wrap=ns.wrap)
    return main, peer, qemu


def serve(g: Guest, *addresses: str) -> str:
    """Give the NICs their addresses, start the servers, return the sha256 of the file they send."""
    g.run("ip link set lo up")
    for i, address in enumerate(addresses):
        g.run(f"ip link set eth{i} up; ip addr add {address}/24 dev eth{i}")
    g.run(f"head -c {SMALL} /dev/urandom > /tmp/file")
    g.start(f"tcpsvd 0 {HASH_PORT} sha256sum")
    g.start(f"tcpsvd 0 {BYTES_PORT} cat /tmp/file")
    return sha256(g, "cat /tmp/file")


def vm_cases(t: Suite) -> None:
    main, peer, qemu = boot_vms(t, Netns(t))
    main.run(f"ip link set lo up; head -c {SMALL} /dev/urandom > /tmp/up")
    sent = sha256(main, "cat /tmp/up")
    files = {peer: serve(peer, "10.1.0.2", "10.1.1.2"), qemu: serve(qemu, "10.1.2.2", "10.1.3.2")}

    def link(i: int, other: Guest) -> None:
        there = f"10.1.{i}.2"
        main.run(f"ip link set eth{i} up; ip addr add 10.1.{i}.1/24 dev eth{i}")
        # 对方的服务是在后台启动的，网线也可能刚接上
        main.run(f"until nc -z {there} {BYTES_PORT}; do sleep 0.1; done")
        c.has(main.out(f"ping -c 20 -i 0.05 -s 1400 {there}"), "20 packets transmitted, 20 packets received")
        c.eq("sha256 of the upload", main.out(f"nc {there} {HASH_PORT} < /tmp/up").split()[0], sent)
        c.eq("sha256 of the download", sha256(main, f"nc {there} {BYTES_PORT} < /dev/null"), files[other])

    with t.case("stream，unix：和另一台 mini-vmm 直接相连，连接的一方可以先启动") as c:
        link(0, peer)
    with t.case("dgram，UDP：对方是一块 e1000") as c:
        link(1, peer)
    with t.case("stream，TCP：和 QEMU 直接相连") as c:
        link(2, qemu)
    with t.case("dgram，unix：和 QEMU 直接相连") as c:
        link(3, qemu)
    with t.case("三台虚拟机的内核都没有收到坏包，字节流上没有丢帧") as c:
        for g in main, peer, qemu:
            c.eq(f"damaged packets in {g.name}", bad_packets(g), 0)
            c.eq(f"exit code of {g.name}", g.poweroff(), 0)
        c.match(main.log, NO_BAD_FRAMES.format("n0"))
        c.match(main.log, NO_BAD_FRAMES.format("n2"))
        c.match(peer.log, NO_BAD_FRAMES.format("n0"))


# ------------------------------------------------------------------ passt
class Passt:
    def __init__(self, t: Suite) -> None:
        self.net = PasstNetwork(t)
        self.sock = self.net.sock
        # guest 不等它：网卡先有，passt 后来
        self.guest = t.vmm("nat", "--device", "virtio-net-pci,netdev=n0", "--netdev",
                           f"stream,id=n0,addr.type=unix,addr.path={self.sock},reconnect-ms=20",
                           mem="512M", append="ip=dhcp", wrap=self.net.wrap)
        self.guest.log.wait("netdev n0: cannot connect to .*, trying again")
        self.start()

    def start(self) -> None:
        self.proc = self.net.t.start("passt", *self.net.at("vmm"), "passt", "-f", "-q", "-s", self.sock)


def passt_cases(t: Suite, p: Passt) -> None:
    g, far = p.guest, p.net.FAR

    with t.case("guest 从 passt 得到地址和 65520 的 MTU，经它解析域名") as c:
        c.eq("MTU", g.out("cat /sys/class/net/eth0/mtu"), "65520")
        c.has(g.log, f"connected, to {p.sock}")
        g.run("cp /proc/net/pnp /etc/resolv.conf")
        c.match(g.out("nslookup far.test"), f"^Address.*{far}$")

    with t.case("经 passt 的 TCP 和 UDP：两个方向的内容都对") as c:
        sent = upload(g, BIG)
        c.eq("upload", g.out(f"nc {far} {HASH_PORT} < /tmp/up"), sent)
        c.eq("sha256 of the download", sha256(g, f"echo {BIG} | nc {far} {BYTES_PORT}"),
             digest(BIG))
        c.eq("UDP answer", g.out(f"echo question | nc -u -w 2 {far} {ECHO_PORT}"), "question")

    with t.case("passt 中途退出时 guest 照常运行、连不出去，重新启动后网络恢复") as c:
        ask = f"echo 1 | timeout 1 nc {far} {BYTES_PORT} > /dev/null"
        p.proc.stop()
        c.true("the guest reaches far without passt", g.run(ask, check=False).rc != 0)
        c.has(g.log, f"disconnected from {p.sock}: it closed the connection")
        p.start()
        g.run(f"until {ask}; do sleep 0.1; done")
        c.eq("upload", g.out(f"nc {far} {HASH_PORT} < /tmp/up"), sent)

    with t.case("guest 的内核没有收到坏包，经 passt 时网卡没有丢帧") as c:
        c.eq("damaged packets", bad_packets(g), 0)
        c.eq("exit code", g.poweroff(), 0)
        c.match(g.log, NO_BAD_FRAMES.format("n0"))


# ------------------------------------------------------------------
def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    if not ready(t, "net-stream"):
        return
    # 第二组的 guest 先启动，第一组跑的时候它已经在准备
    missing = [p for p in ("passt", "dnsmasq") if not shutil.which(p)]
    passt = None if missing else Passt(t)

    t.head("虚拟机之间")
    if shutil.which("qemu-system-x86_64"):
        vm_cases(t)
    else:
        t.skip("虚拟机之间", "qemu-system-x86_64 is not installed")

    t.head("passt")
    if passt:
        passt_cases(t, passt)
    else:
        t.skip("passt", f"not installed: {' '.join(missing)}")


def manual_guide() -> None:
    vmtest.guide("和 QEMU、TAP、user 比较吞吐",
                 f"python3 {vmtest.TESTS}/net_compare.py --backends passt,qemu-passt,user,tap --offload on",
                 "passt 两行的数字接近，说明瓶颈在 passt 和 socket，不在 VMM。机器上不能有别的负载，否则数字没有意义")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
