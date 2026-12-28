#!/usr/bin/env python3
# tests/e2e/usernet-udp.py — guest 经 host 访问外面：UDP、DNS、ping、traceroute、路径 MTU、分片和 ICMP 错误
#
# 判据来自协议栈之外：回答由另一个 namespace 里的程序给出，ICMP 错误由那里的内核（路由器）发出，
# 收下它们的是没改过的 guest 内核，错误的类型、发出者和学到的 MTU 都由 guest 的 socket 报告。
# 流的时限、分片的各种畸形由单元测试 usernet_flow_test、usernet_frag_test 和 fuzz target
# usernet_fuzz 验证。
#
# 需要非特权 user namespace 和 dnsmasq，缺了整个 suite SKIP；tcpdump 没有安装时，读 pcap 的
# 用例 SKIP。

import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from usernet import DNS, FAR, FAR2, GATEWAY, GUEST, MTU, VMM, dump, errors, hops, sockets, udp_error
from vmnet import Internet, counters, ready
from vmtest import Guest, Suite


R1 = "192.0.2.1"
R2 = "198.51.100.2"
FLOWS = 256


def flows(t: Suite, g: Guest) -> None:
    with t.case("UDP 往返，回答的来源和 guest 发往的地址一致") as c:
        c.eq("echo", g.out(f"udpping {FAR} 7000 100"), "UDP 100 ok")
    with t.case("guest 的一个端口对外是一个端口，发给不同的目标也不变；另一个端口对外不同") as c:
        seen = []
        for sport, port in ((4000, 7001), (4000, 7002), (4001, 7001)):
            line = g.out(f"udpping -p {sport} -t {FAR} {port} 1")
            c.match(line, rf"^UDP 1 reply {re.escape(VMM)}:\d+$")
            seen.append(line)
        c.eq("source seen by two destinations", seen[0], seen[1])
        c.true("different ports", seen[0] != seen[2])
    with t.case(f"{GATEWAY} 上的服务就是 host 自己 127.0.0.1 上的服务") as c:
        c.eq("local echo", g.out(f"udpping {GATEWAY} 7003 200"), "UDP 200 ok")


def routes(t: Suite, g: Guest) -> None:
    for how, opts in (("traceroute -n", ""), ("traceroute -I", "-I")):
        with t.case(f"{how}：每一跳都是真正的路由器") as c:
            c.eq("hops", hops(g, f"traceroute {opts} -n -q 1 -w 5 -m 8 {FAR}"), [GATEWAY, R1, R2, FAR])
    with t.case("外面报告的不可达到了 guest 的 socket，类型和发出者都是原来的") as c:
        for host, reason, source in [(FAR, "ECONNREFUSED icmp 3/3", FAR), ("203.0.113.99", "EHOSTUNREACH icmp 3/1", R2),
                                     ("198.18.0.1", "EHOSTUNREACH icmp 3/13", R1),
                                     ("100.64.0.1", "ENETUNREACH icmp 3/0", GATEWAY)]:
            reply = udp_error(c, g, f"{host} 9 10")
            c.eq(host, reply.split(" mtu ")[0], f"UDP 10 error {reason} from {source}")
            c.has(reply, " mtu ")


def fragments(t: Suite, g: Guest, base: int) -> None:
    with t.case("允许分片时，太大的数据报由路上的路由器切开，来回都完整") as c:
        c.eq("echo", g.out(f"udpping -f {FAR} 7000 1400"), "UDP 1400 ok")
    with t.case("guest 不许分片，路上的 MTU 又太小：guest 得知这条路的 MTU，下一次自己拒绝") as c:
        c.eq("remote", udp_error(c, g, f"-d {FAR} 7000 1401"), f"UDP 1401 error EMSGSIZE icmp 3/4 from {R2} mtu {MTU}")
        c.eq("local", udp_error(c, g, f"-d {FAR} 7000 1402"), f"UDP 1402 error EMSGSIZE local mtu {MTU}")

    with t.case("guest 自己切开的数据报重组后送出，大的回答切开后送回") as c:
        for host, port, size in ((FAR, 7000, 1403), (FAR, 7000, 9000), (GATEWAY, 7003, 65507)):
            c.eq(host, g.out(f"udpping {host} {port} {size}"), f"UDP {size} ok")
        for host in (FAR, GATEWAY):
            g.run(f"ping -c 1 -W 5 -s 5000 {host}")
        c.match(g.monitor("info usernet"), r" frag\.reassembled [1-9]")

    with t.case(f"流的数目有上限：guest 用了更多端口，每个都通，host 的 socket 不超过 {FLOWS} 个") as c:
        out = g.out(f"for p in $(seq 10000 {10000 + FLOWS + 49}); do udpping -p $p {FAR} 7000 20 || exit 1; done")
        c.eq("echoes", out.splitlines(), ["UDP 20 ok"] * (FLOWS + 50))
        # 扣掉网络后端的 socketpair 和测试用的串口、monitor，剩下的都是流表里的 socket。
        c.eq("flow sockets", sockets(g) - base, FLOWS)

    with t.case("guest 没有丢掉任何坏包，协议栈也没有收到坏包") as c:
        c.eq("errors", errors(g, "Ip", "Icmp", "Udp"), 0)
        c.eq("reassembly failures", counters(g.out("cat /proc/net/snmp"), "Ip")["ReasmFails"], 0)
        c.eq("exit code", g.poweroff(), 0)
        c.eq("total ping warnings", g.log.text.count("the guest cannot ping other hosts"), 1)
        c.match(g.log, r"user network:.* frag\.reassembled ")
        for bad in ("frag.bad", "frag.timeout", "frag.evicted", ".bad_"):
            c.lacks(g.log, bad)


def auto_tests(t: Suite) -> None:
    if not t.setup() or not ready(t, "usernet-udp", "dnsmasq"):
        return
    net = Internet(t)
    net.peer("far", "udp_peer.py", 7000, "7001=who", "7002=who")
    net.peer("vmm", "udp_peer.py", "127.0.0.1:7003")
    net.shell("start_dns $FAR $FAR && start_dns $FAR2 $FAR2")
    path = t.work / "n0.pcap"
    g = t.vmm("udp", "--netdev", f"user,id=n0,pcap={path}", "--device", "virtio-net-pci,netdev=n0",
              mem="512M", append="ip=dhcp", wrap=net.at("vmm"))

    with t.case("host 不许打开 ping socket 时，guest 立刻得知被禁止，警告只有一次，网关照样回答") as c:
        # 新的 namespace 默认不许任何人打开 ping socket。
        g.wait_boot()
        base = sockets(g)
        for _ in range(2):
            c.eq("ping denied", g.run(f"ping -c 1 -W 2 {FAR}", check=False).rc, 1)
        g.run(f"ping -c 1 -W 5 {GATEWAY}")
        c.eq("warnings", g.log.text.count("the guest cannot ping other hosts"), 1)
        net.shell("ip netns exec vmm sysctl -qw net.ipv4.ping_group_range='0 0'")
    flows(t, g)
    with t.case("ping 外面的主机") as c:
        c.has(g.out(f"ping -c 3 -W 5 {FAR}"), "3 packets transmitted, 3 packets received, 0% packet loss")
    with t.case(f"guest 经 {DNS} 解析名字；host 换了域名服务器，下一次查询就用新的") as c:
        g.run(f"echo nameserver {DNS} > /etc/resolv.conf")
        first = g.out("ping -c 1 -W 5 far.test")
        c.match(first, "^" + re.escape(f"PING far.test ({FAR})"))
        (net.work / "resolv.conf").write_text(f"nameserver {FAR2}\n")
        out = g.out("ping -c 1 -W 5 far.test")
        c.match(out, "^" + re.escape(f"PING far.test ({FAR2})"))
        c.match(out, "^" + re.escape(f"64 bytes from {FAR2}: seq=0 "))
    routes(t, g)
    fragments(t, g, base)
    if not shutil.which("tcpdump"):
        t.skip("pcap", "tcpdump is not installed")
        return
    with t.case("tcpdump 读得懂每一帧，协议栈算的校验和都对") as c:
        source = f"(src net 10.0.2.0/28 and not src {GUEST} or src net not 10.0.2.0/24)"
        text = dump(path, source)
        c.match(text, rf"{re.escape(FAR)}\.7000 > {re.escape(GUEST)}\.\d+: \[udp sum ok\]")
        c.has(text, f"ICMP {FAR} udp port 9 unreachable")
        for bad in ("bad cksum", "wrong icmp cksum", "truncated"):
            c.lacks(text, bad)
        # ICMP 差错引用的是 guest 的原包，它的 UDP 校验和可能留给了网卡。
        udp = dump(path, f"udp and {source}")
        c.has(udp, "udp sum ok")
        c.lacks(udp, "bad udp cksum")


def manual_guide() -> None:
    vmtest.guide("从 guest 访问真正的互联网",
                 "./build/vmm --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 "
                 "--append ip=dhcp --initrd build/initramfs.cpio.gz guest-kernel/vmlinux",
                 f"guest 里 echo nameserver {DNS} > /etc/resolv.conf，然后 ping、nslookup、traceroute -n 任何名字。\n"
                 f"和 host 相比，traceroute 多出第一跳 {GATEWAY}。ping 要求 host 上当前用户的组在\n"
                 "sysctl net.ipv4.ping_group_range 范围里")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
