#!/usr/bin/env python3
# tests/e2e/emu-net.py — --netdev tap 后端的命令行约束
#
#   --netdev tap 后端的命令行约束；e1000 在真实 guest 里探测、连通、
#   TCP 双向传输、网卡自己的统计和自检、INTx 计数，以及 --trace-mmio 记录的寄存器访问
#
# 后端的收发和流控由单元测试 netdev_test、e1000 的寄存器语义和 offload
# 由 e1000_test 验证；这里验证真实的 vmm 程序和真实的 Linux e1000 驱动。
# TAP、对端和 VMM 在独立的 user + net namespace 里运行，无需 root，也不会改动 host 的网络配置。

import json
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from usernet import GUEST, MAC, static_address, wait_for
from vmnet import NetPeer, counters, ready, tap
from vmtest import ROOT, Case, Guest, Netns, Suite


HOST = "10.0.2.1"
UPLOAD_MIB = 16
TRACE = ROOT / "tools/trace_decode.py"
# BAR0 在 PCI MMIO hole 起点，ICR 偏移 0xc0。
ICR = "c00000c0"
# 驱动默认的 256 项接收环在 guest 跟得上时可能一次也不满。用驱动允许的最小值 E1000_MIN_RXD：
# 两次补缓冲之间往往就有上百帧，既能触发后端暂停读 TAP，又让 RDH 多次回绕。
RX_DESCS = 48
PACKETS = 200000
# 发往 guest 上没有人监听的端口。调大发送缓冲，避免 sendto 因为 socket 缓冲满而失败。
SEND = """import socket, sys
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
    for _ in range(int(sys.argv[2])):
        s.sendto(b"x" * 18, (sys.argv[1], 9))
"""


def options(t: Suite) -> None:
    with t.case("--netdev 只能和 --mode linux 一起用") as c:
        p = t.start("vmm", t.paths.vmm, "--mode", "long64", "--netdev", "tap,id=n0,ifname=t0",
                    ROOT / "build/serial64.bin")
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--netdev requires --mode linux")
    with t.case("没有网卡引用的 --netdev 是错误") as c:
        c.parse_error("--netdev tap,id=n0,ifname=t0: not used by any --device "
                      "(a NIC needs netdev=n0)",
                      "--netdev", "tap,id=n0,ifname=t0")
    with t.case("--netdev 的属性名拼错：启动前报错并列出合法属性") as c:
        c.parse_error("--netdev tap,id=n0,ifnmae=t0: unknown property 'ifnmae' (valid: ",
                      "--netdev", "tap,id=n0,ifnmae=t0")
    with t.case("--netdev 的类型不存在") as c:
        c.parse_error("unknown type 'bridge' (see --netdev help)", "--netdev", "bridge,id=n0")
    with t.case("--netdev help 列出可用的类型") as c:
        p = t.start("help", t.paths.vmm, "--netdev", "help")
        c.eq("exit code", p.wait(), 0)
        c.match(p.out, "^  tap +host TAP interface")


def transfers(t: Suite, g: Guest, ns: Netns, peer: NetPeer) -> None:
    with t.case("驱动探测：EEPROM 里的 MAC 就是 mac= 配置的，链路 1000M 全双工") as c:
        static_address(g)
        log = g.out("dmesg")
        c.has(log, f"e1000 0000:00:01.0 eth0: (PCI:33MHz:32-bit) {MAC}")
        c.has(log, "e1000 0000:00:01.0 eth0: Intel(R) PRO/1000 Network Connection")
        c.has(log, "NIC Link is Up 1000 Mbps Full Duplex")
        c.lacks(g.log, "unimplemented register")
    with t.case("guest 和 host 互相 ping 通") as c:
        c.has(g.out(f"ping -c 3 -W 2 {HOST}"), "3 packets transmitted, 3 packets received, 0% packet loss")
        c.match(ns.run("ping", "-c", "3", "-W", "2", GUEST), "^3 packets transmitted, 3 received, 0% packet loss")
    with t.case("host -> guest TCP：64 MiB 随机数据，guest 端哈希与 host 一致") as c:
        c.eq("download", peer.download(g), peer.blob_sha256)
    with t.case(f"guest -> host TCP：{UPLOAD_MIB} MiB 随机数据（走 TSO 和校验和 offload），host 端哈希与 guest 一致") as c:
        c.eq("upload", *peer.upload(g, UPLOAD_MIB << 20))
    # 校验和错的段被丢弃后，发送方可能按 MSS 重传。单段不走 TSO，校验和又算对了，内容仍然完整。
    # 所以还要看两端的 TCP 校验和错误计数。host 的 namespace 是新建的，计数只来自这一次传输。
    with t.case("TCP 校验和错误计数：host 和 guest 都为 0（offload 算出的校验和被对端接受）") as c:
        c.eq("host InCsumErrors", counters(ns.run("cat", "/proc/net/snmp"), "Tcp")["InCsumErrors"], 0)
        c.eq("guest InCsumErrors", counters(g.out("cat /proc/net/snmp"), "Tcp")["InCsumErrors"], 0)


def hardware_stats(g: Guest) -> dict[str, int]:
    return {k: int(v) for k, v in (line.split(": ") for line in g.out("ethdiag eth0 stats").splitlines())}


def diagnostics(t: Suite, g: Guest) -> None:
    # 驱动在软件里自己数过一遍收发，硬件计数读自设备的统计寄存器，两者的来源互相独立。
    with t.case("ethtool -S：网卡数出来的收发包数、字节数和驱动自己数的一致，TSO 有计数，没有错误") as c:
        # 两次软件计数之间没有别的帧经过时才能比，IPv6 的邻居发现之类随时会插进来。
        sw = "cat /sys/class/net/eth0/statistics/rx_packets /sys/class/net/eth0/statistics/rx_bytes " \
             "/sys/class/net/eth0/statistics/tx_packets"

        def snapshot():
            before, hw, after = g.out(sw), hardware_stats(g), g.out(sw)
            return ([int(n) for n in after.split()], hw) if before == after else None

        (rx_packets, rx_bytes, tx_packets), hw = wait_for(snapshot, 10, "no traffic while reading the counters")
        c.eq("rx_packets", hw["rx_packets"], rx_packets)
        c.eq("tx_packets", hw["tx_packets"], tx_packets)
        # 硬件按线上的长度数，含 4 字节 FCS；驱动不算它。
        c.eq("rx_bytes", hw["rx_bytes"], rx_bytes + 4 * rx_packets)
        c.true("want TSO", hw["tx_tcp_seg_good"] > 0)
        c.eq("failures", [k for k in ("rx_errors", "rx_missed_errors", "tx_tcp_seg_failed") if hw[k]], [])
    with t.case("ethtool -t offline：寄存器、EEPROM、中断、环回和链路五项自检都通过，之后照常通信") as c:
        report = g.run("ethdiag eth0 offline", check=False, timeout=60).out
        results = dict(line.split(": ") for line in report.splitlines() if ": " in line)
        # 环回一项里，13 是收回来的帧不对；14 是 64 帧全对，但驱动比对它们用了两个时钟节拍以上，
        # 说明 vCPU 中途没有得到 CPU，和网卡无关（e1000_run_loopback_test）。
        loopback = results.pop("Loopback test  (offline)")
        c.true(f"loopback result {loopback}", loopback in ("0", "14"))
        c.eq("other results", list(results.values()), ["0"] * 4)
        g.run('until [ "$(cat /sys/class/net/eth0/carrier)" = 1 ]; do usleep 100000; done', timeout=10)
        c.has(g.out(f"ping -c 1 -W 5 {HOST}"), "1 packets received")


def flood(c: Case, g: Guest, ns: Netns) -> None:
    rx = "cat /sys/class/net/eth0/statistics/rx_packets"
    before = int(g.out(rx))
    ns.run("ip", "neigh", "replace", GUEST, "lladdr", MAC, "dev", "tap0")
    ns.run("python3", "-I", "-c", SEND, GUEST, PACKETS)

    def accounted():
        # TAP 的发送方向先经 qdisc，再进 tun 的 ptr_ring。接收环满、后端停读时，host 的这两处都可能丢包。
        # tun_net_xmit 遇到满环记入接口的 tx dropped，qdisc 丢的另记在 tc 的 drops。两者都没到过 VMM，
        # 要分别扣掉；读一次不够，qdisc 里还排着的帧之后仍可能被丢。
        link = json.loads(ns.run("ip", "-j", "-s", "link", "show", "tap0"))[0]
        qdisc = json.loads(ns.run("tc", "-j", "-s", "qdisc", "show", "dev", "tap0"))
        drops = link["stats64"]["tx"]["dropped"] + sum(q.get("drops", 0) for q in qdisc)
        after = int(g.out(rx))
        c.suite.events.add("flood", f"rx {before} -> {after}, host dropped {drops}")
        # guest 没有“收完了”的信号。增量可以略多，因为同时还有 ARP、IPv6 等流量。
        # 前端环满时要返回 FULL 让后端停读；若直接丢帧，host 和 guest 都不记这笔丢包，增量就达不到下限。
        return after - before >= PACKETS - drops

    wait_for(accounted, 10, "all UDP packets except host drops")


def decode(path: Path, *options: str) -> str:
    return subprocess.check_output(["python3", TRACE, path, *options], text=True, timeout=60)


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    options(t)
    if not setup or not ready(t, "guest 网络用例"):
        return
    ns = tap(t, HOST)
    peer = NetPeer(ns, HOST, 64)
    path = t.work / "mmio.txt"
    g = t.vmm("e1000", "--netdev", "tap,id=n0,ifname=tap0", "--device", f"e1000,netdev=n0,mac={MAC}",
              "--trace-mmio", path, append=f"e1000.RxDescriptors={RX_DESCS}", mem="512M", wrap=ns.wrap)
    transfers(t, g, ns, peer)
    diagnostics(t, g)
    with t.case(f"host -> guest UDP 洪泛 {PACKETS} 个包：除 host 内核丢的外 guest 一个不少地收到，后端因环满暂停过") as c:
        flood(c, g, ns)
        # 关机前读 guest 计数，关机后才有完整的 MMIO trace 和后端统计。
        interrupts = g.out("grep -a eth0 /proc/interrupts")
        no_buffer = hardware_stats(g)["rx_no_buffer_count"]
        packets = sum(map(int, g.out("cat /sys/class/net/eth0/statistics/[rt]x_packets").split()))
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.log, "unimplemented register")
        # 上传命令结束时 host 的 TCP 连接可能还没关闭，关机后再核一次，覆盖最后的段和重传。
        c.eq("final host InCsumErrors", counters(ns.run("cat", "/proc/net/snmp"), "Tcp")["InCsumErrors"], 0)
        # 没有暂停说明环从没满过，流控没测到。
        pauses = int(re.search(r"netdev n0: rx \d+ frames, \d+ dropped by the NIC, (\d+) pauses", g.log.text)[1])
        # 每次暂停都有一帧在等。反过来不成立：后端停读之前会马上重试一次，这时成功就不算暂停，
        # 但那一帧确实遇到过环满，网卡要计入 RNBC。
        c.true(f"RNBC={no_buffer}, pauses={pauses}", 0 < pauses <= no_buffer)
    with t.case("INTx 经 IOAPIC 送达：/proc/interrupts 计数与 ICR 读次数、收发包数对得上") as c:
        c.match(interrupts, r"^ *17: .*IO-APIC +17-fasteoi +eth0")
        irqs = int(interrupts.split()[1])
        reads = decode(path, "--addr", ICR).count(" R4 ")
        # e1000_intr() 每次先读一次 ICR。复位和关中断时驱动还会主动清几次；NAPI 把一批包合到一次中断。
        c.true(f"irqs={irqs}, reads={reads}, packets={packets}", 0 < irqs <= reads <= irqs + 16 and irqs <= packets)
    with t.case("--trace-mmio 记下了 e1000 BAR0 的寄存器访问") as c:
        summary = decode(path, "--dev", "e1000.bar0", "--summary")
        c.match(summary, rf"^e1000\.bar0 +{ICR} +R4 +[1-9]")
        c.match(summary, r"^e1000\.bar0 +c0003818 +W4 +[1-9]")


def manual_guide() -> None:
    vmtest.guide("预先建好一个普通用户可以打开的 TAP",
                 "sudo ip tuntap add dev tap0 mode tap user $(id -un)\nsudo ip addr add 10.0.2.1/24 dev tap0\n"
                 "sudo ip link set tap0 up",
                 "之后 --netdev tap,id=n0,ifname=tap0 不需要 root。没有预先建好时，\n"
                 "vmm 报 'Operation not permitted' 并给出同样的建议命令")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
