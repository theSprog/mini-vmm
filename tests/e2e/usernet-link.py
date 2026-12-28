#!/usr/bin/env python3
# tests/e2e/usernet-link.py — --netdev user：无需特权，e1000 和 virtio-net 都能 ping 通网关，tcpdump 能读 pcap
#
#   guest 手工配好 10.0.2.15/24，和 VMM 进程里的网关 10.0.2.2 通信：各种长度的 ping、网关反过来
#   问 guest 的地址、地址冲突探测、改 MAC。每次启动同时存 pcap，另外用 TAP 启动一次存 pcap
#
# 判据都来自协议栈之外：没改过的 Linux 网络栈和 BusyBox 的 ping、arping 收不收它的帧，guest 的
# 错误计数，以及 tcpdump 对 pcap 里每一帧的解析和校验和检查。畸形的帧 Linux 不会发，由单元测试
# usernet_test 和 fuzz target usernet_fuzz 验证。
#
# 除了 TAP 那次启动（在 unshare -rn 的 namespace 里），都直接以当前用户运行，不建任何网卡。
# tcpdump 没有安装时，读 pcap 的用例 SKIP。

import json
import os
import re
import shutil
from collections import Counter
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from usernet import GATEWAY, GUEST, MAC, dump, errors, fds, static_address
from vmnet import counters, ready, tap
from vmtest import Guest, Suite


GW_MAC = "52:55:0a:00:02:02"
HOST = "10.0.2.1"
PING = "3 packets transmitted, 3 packets received, 0% packet loss"
REPLIES = "icmp[icmptype] == icmp-echoreply"


def pcap(t: Suite, g: Guest, ip: str, mac: str) -> None:
    path = t.work / f"{g.name}.pcap"
    if not shutil.which("tcpdump"):
        t.skip(f"{g.name}：pcap", "tcpdump is not installed")
        return
    with t.case(f"{g.name}：pcap 里的帧数和 netdev 报告的一样，tcpdump 读到文件末尾，没有坏校验和") as c:
        counts = re.search(r"netdev n0: rx (\d+) frames, (\d+) dropped by the NIC.*; tx (\d+) frames", g.log.text)
        if not counts:
            raise vmtest.Failed("missing netdev statistics")
        c.eq("frames in the file", len(dump(path, verbose=False).splitlines()), sum(map(int, counts.groups())))
        text = dump(path)
        for bad in ("truncated", "bad cksum", "wrong icmp cksum", "invalid"):
            c.lacks(text, bad)

    with t.case(f"{g.name}：pcap 里每个 echo request 都在它的 reply 之前，MAC 地址是对的") as c:
        text = dump(path, f"icmp and host {ip} and host {GUEST}", verbose=False)
        c.true("want at least 3 replies", len(dump(path, REPLIES, False).splitlines()) >= 3)
        c.match(text, rf"{MAC} > {mac}, .* {re.escape(GUEST)} > {re.escape(ip)}: ICMP echo request")
        c.match(text, rf"{mac} > {MAC}, .* {re.escape(ip)} > {re.escape(GUEST)}: ICMP echo reply")
        # 以 id 和 seq 配对。只比总数会放过先答后问，或一条答了两次、另一条没答。
        pending = Counter()
        for kind, key in re.findall(r"echo (request|reply), (id \d+, seq \d+)", text):
            if kind == "reply":
                c.true(f"reply before request: {key}", pending[key] > 0)
                pending[key] -= 1
            else:
                pending[key] += 1
        c.true("no echo pairs", pending)
        c.eq("unanswered requests", sum(pending.values()), 0)


def user_cases(t: Suite, g: Guest) -> None:
    nic = g.name
    path = t.work / f"{nic}.pcap"
    with t.case(f"{nic}：不需要特权，也没有打开 TAP") as c:
        static_address(g)
        if os.getuid():
            c.match(Path(f"/proc/{g.proc.popen.pid}/status").read_text(), r"^CapEff:\s+0+$")
        c.true("opened TAP", not any("net/tun" in fd for fd in fds(g)))

    with t.case(f"{nic}：guest 没问过网关的地址时，网关自己去问 guest 的") as c:
        # 第一次 ping 之前写死网关的地址，网关就无从得知 guest 的 MAC。
        g.run(f"arp -s {GATEWAY} {GW_MAC}")
        g.run(f"ping -c 1 -W 5 -s 56 {GATEWAY}")
        if shutil.which("tcpdump"):
            c.has(dump(path, "arp", False), f"Request who-has {GUEST} tell {GATEWAY},")

    with t.case(f"{nic}：ping 通网关，MAC 是 {GW_MAC}") as c:
        g.run(f"arp -d {GATEWAY}")
        c.has(g.out(f"ping -c 3 -W 5 {GATEWAY}"), PING)
        c.eq("neighbor", g.out(f"ip neigh show {GATEWAY}").split()[4], GW_MAC)

    with t.case(f"{nic}：没有数据、一个字节、正好填满 MTU 的 ping 都通"):
        for n in (0, 1, 1472):
            g.run(f"ping -c 1 -W 5 -s {n} {GATEWAY}")

    with t.case(f"{nic}：arping 得到回答；探测网关的地址得知已被占用，探测没人用的地址得知空闲") as c:
        g.run(f"arping -c 2 -I eth0 {GATEWAY}")
        c.eq("DAD in use", g.run(f"arping -D -c 2 -I eth0 {GATEWAY}", check=False).rc, 1)
        g.run("arping -D -c 1 -w 1 -I eth0 10.0.2.99")

    with t.case(f"{nic}：guest 改了 MAC 之后照常通信"):
        g.run("ip link set eth0 down && ip link set eth0 address 52:54:00:ab:cd:01 && ip link set eth0 up")
        g.run(f"ping -c 1 -W 5 -s 100 {GATEWAY}")

    with t.case(f"{nic}：别的地址没有人回答，广播 ping 也没有") as c:
        # 广播也送到 guest 自己，Linux 不回答并记一次 InErrors，所以先读计数。
        c.eq("unused address", g.run("ping -c 1 -W 1 10.0.2.99", check=False).rc, 1)
        nic_errors = sum(map(int, g.out("cat /sys/class/net/eth0/statistics/*_errors").split()))
        bad = errors(g, "Ip", "Icmp") + counters(g.out("cat /proc/net/snmp"), "Icmp")["InErrors"]
        c.eq("broadcast", g.run("ping -c 1 -W 1 10.0.2.255", check=False).rc, 1)
        if nic == "virtio-net-pci":
            # 在关机前取副本，排除只在关闭文件时才把缓存写出去的实现。
            shutil.copyfile(path, t.work / "live.pcap")
        c.eq("exit code", g.poweroff(), 0)
        c.match(g.log, r"user network:.* icmp\.broadcast 1( |$)")

    # BusyBox 的 ping 用原始 socket，在内核校验之前就拿到了回答。只有内核计数能发现坏校验和。
    with t.case(f"{nic}：guest 没有看到任何错误，网关也没有收到坏帧") as c:
        c.eq("NIC and IP/ICMP errors", (nic_errors, bad), (0, 0))
        for layer in ("ipv4", "icmp", "arp", "eth"):
            c.lacks(g.log, f"{layer}.bad")
    pcap(t, g, GATEWAY, GW_MAC)


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    with t.case("--netdev help 列出 user，并说明 pcap=") as c:
        p = t.start("help", t.paths.vmm, "--netdev", "help")
        c.eq("exit code", p.wait(), 0)
        c.match(p.out, r"^  user +a gateway inside this process at 10\.0\.2\.2 with DHCP and DNS")
        c.has(p.out, "Every type whose frames pass this process takes pcap=FILE")
    with t.case("pcap= 不能和 vhost=on 一起用") as c:
        c.parse_error("pcap= does not work with vhost=on", "--netdev",
                      f"tap,id=n0,ifname=t0,vhost=on,pcap={t.work}/x",
                      "--device", "virtio-net-pci,netdev=n0")
    if not setup:
        return
    users = [t.vmm(nic, "--netdev", f"user,id=n0,pcap={t.work}/{nic}.pcap", "--device",
                   f"{nic},netdev=n0,mac={MAC}", mem="512M") for nic in ("e1000", "virtio-net-pci")]
    tapped, mac = None, ""
    if ready(t, "TAP 后端的 pcap"):
        ns = tap(t, HOST)
        mac = json.loads(ns.run("ip", "-j", "link", "show", "tap0"))[0]["address"]
        tapped = t.vmm("tap", "--netdev", f"tap,id=n0,ifname=tap0,pcap={t.work}/tap.pcap", "--device",
                       f"virtio-net-pci,netdev=n0,mac={MAC}", mem="512M", wrap=ns.wrap)
    for g in users:
        user_cases(t, g)
    if shutil.which("tcpdump"):
        with t.case("运行中的 pcap 已经能读，之前的 ping 都在里面") as c:
            path = t.work / "live.pcap"
            c.lacks(dump(path), "truncated")
            c.true("want all ping replies", len(dump(path, REPLIES, False).splitlines()) >= 8)
    if tapped:
        with t.case("tap：guest 和 host 互通") as c:
            static_address(tapped)
            c.has(tapped.out(f"ping -c 3 -W 5 {HOST}"), PING)
            c.eq("exit code", tapped.poweroff(), 0)
        pcap(t, tapped, HOST, mac)


def manual_guide() -> None:
    vmtest.guide("用 Wireshark 看 guest 的每一帧",
                 "./build/vmm --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 "
                 "--initrd build/initramfs.cpio.gz guest-kernel/vmlinux",
                 f"guest 里 ip link set eth0 up; ip addr add {GUEST}/24 dev eth0; ping {GATEWAY}。\n"
                 "另开终端运行 tail -c +1 -f /tmp/n0.pcap | tcpdump -nn -e -r -，每个 ping 立刻出现两行；\n"
                 "退出后用 wireshark /tmp/n0.pcap 打开，逐层展开首部")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
