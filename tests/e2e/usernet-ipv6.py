#!/usr/bin/env python3
# tests/e2e/usernet-ipv6.py — IPv6 自动配置、ping、UDP、DNS 和 TCP；host 失去 IPv6 时程序退回 IPv4
#
# 判据来自协议栈之外：地址、路由和重复地址检测的结论由没改过的 guest 内核给出；回答和内容来自另一个
# namespace 里的程序；ICMPv6 错误由那里的路由器发出；连不上时 guest 看到的错误，和在 VMM 所在的
# namespace 里直接运行同一个 BusyBox 得到的比较。扩展首部链、重叠的分片、邻居发现消息的各种畸形由单元
# 测试 usernet_ipv6_test、usernet_ndp_test 和 fuzz target usernet_fuzz 验证。
#
# 需要非特权 user namespace 和 dnsmasq，缺了整个 suite SKIP；没有 Arch 镜像时那一组 SKIP，见
# tools/build_arch_image.sh。

import hashlib
import os
import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from usernet import (BIG, DNS, DNS6, FAR, FAR6, GATEWAY6, MAC, MTU, connect_errors, distro, dump,
                     errors, hops, install, ipv6_ready, online, poweroff, udp_error)
from tcp_peer import digest
from vmnet import Internet, ready, sha256, upload
from vmtest import Guest, Suite


# 从 MAC 推出接口标识：第一个字节的 0x02 位取反，中间插入 ff:fe。
GUEST6 = "fd6d:766d:6d00:0:5054:ff:feab:cdef"
LL = "fe80::2"
R1 = "2001:db8:1::1"
R2 = "2001:db8:2::2"
ERRORS = [(FAR6, "ECONNREFUSED icmp 1/4", FAR6), ("2001:db8:3::99", "EHOSTUNREACH icmp 1/3", R2),
          ("2001:db8:f::1", "EACCES icmp 1/1", R1), ("2001:db9::1", "ENETUNREACH icmp 1/0", GATEWAY6)]
DROP = "ip -n vmm -6 addr flush dev v0 scope global && ip -n vmm -6 route flush 2001:db8::/32"


def addresses(t: Suite, g: Guest) -> None:
    with t.case("guest 不经 DHCP 得到地址、默认路由和 MTU，重复地址检测通过") as c:
        ipv6_ready(g)
        addr = g.out("ip -6 addr show dev eth0")
        c.has(addr, f"inet6 {GUEST6}/64 scope global dynamic")
        c.lacks(addr, "tentative")
        c.lacks(addr, "dadfailed")
        c.match(g.out("ip -6 route"), f"^default via {LL} dev eth0 ")
        c.eq("MTU", g.out("cat /proc/sys/net/ipv6/conf/eth0/mtu"), "1500")
    with t.case("guest 想用网关的地址：协议栈说已经有人在用，guest 内核放弃它") as c:
        g.run(f"ip addr add {GATEWAY6}/64 dev eth0")
        g.run(f"until ip -6 addr show dev eth0 | grep -q '{GATEWAY6}/64 .*dadfailed'; do usleep 100000; done",
              timeout=20)
        c.match(g.out("ip -6 addr show dev eth0"), f"inet6 {GATEWAY6}/64 .*dadfailed")
        g.run(f"ip addr del {GATEWAY6}/64 dev eth0")


def datagrams(t: Suite, g: Guest) -> None:
    with t.case("ping 网关的两种地址和外面的主机") as c:
        for addr in (GATEWAY6, f"{LL}%eth0", FAR6):
            c.has(g.out(f"ping -c 2 -W 5 {addr}"), " 0% packet loss")
    with t.case("traceroute6：每一跳都是真正的路由器") as c:
        c.eq("hops", hops(g, f"traceroute6 -n -q 1 -w 5 -m 8 {FAR6}"), [GATEWAY6, R1, R2, FAR6])
    with t.case(f"UDP 往返；{GATEWAY6} 上的服务就是 host 自己 ::1 上的服务；外面看到的是 host 的地址") as c:
        c.eq("echo", g.out(f"udpping {FAR6} 7000 100"), "UDP 100 ok")
        c.eq("local", g.out(f"udpping {GATEWAY6} 7004 200"), "UDP 200 ok")
        c.match(g.out(f"udpping -t {FAR6} 7001 1"), r"^UDP 1 reply \[2001:db8:1::2\]:\d+$")
    with t.case("外面报告的不可达到了 guest 的 socket，类型和发出者都是原来的") as c:
        for host, reason, source in ERRORS:
            reply = udp_error(c, g, f"{host} 9 10")
            c.eq(host, reply.split(" mtu ")[0], f"UDP 10 error {reason} from {source}")
            c.has(reply, " mtu ")
    with t.case("路上的 MTU 太小：guest 得知这条路的 MTU，下一次自己拒绝，或者自己切开") as c:
        c.eq("fits", g.out(f"udpping -d {FAR6} 7000 1252"), "UDP 1252 ok")
        c.eq("remote", udp_error(c, g, f"-d {FAR6} 7000 1253"), f"UDP 1253 error EMSGSIZE icmp 2/0 from {R2} mtu {MTU}")
        c.eq("local", udp_error(c, g, f"-d {FAR6} 7000 1254"), f"UDP 1254 error EMSGSIZE local mtu {MTU}")
        for host, port, n in ((FAR6, 7000, 1255), (FAR6, 7000, 9000), (GATEWAY6, 7004, 65507)):
            c.eq(host, g.out(f"udpping {host} {port} {n}"), f"UDP {n} ok")
        for host in (FAR6, GATEWAY6):
            g.run(f"ping -c 1 -W 5 -s 5000 {host}")
        info = g.monitor("info usernet")
        c.lacks(info, "frag.bad")
        c.lacks(info, "frag.timeout")
    with t.case("guest 经 IPv6 和经 IPv4 问域名，都由 host 的域名服务器回答") as c:
        for dns in (DNS6, DNS):
            g.run(f"echo nameserver {dns} > /etc/resolv.conf")
            reply = g.out("ping -c 1 -W 5 six.test")
            c.eq("DNS answer", re.findall(r"^PING six\.test \(([^)]+)\)", reply, re.M), [FAR6])


def streams(t: Suite, g: Guest, net: Internet) -> None:
    with t.case("TCP 上传：外面和 host 自己收到的内容都和 guest 发出的一致，读完之后的回答也到了") as c:
        want = upload(g, BIG)
        for peer in (f"{FAR6} 7002", f"{GATEWAY6} 7004"):
            c.eq(peer, g.out(f"nc {peer} < /tmp/up"), want)
    with t.case("TCP 下载：guest 收到的内容和外面发出的一致") as c:
        c.eq("download", sha256(g, f"echo {BIG} | nc {FAR6} 7003"), digest(BIG))
    with t.case("连不上时 guest 看到的错误和 VMM 所在的主机直接连接时一样：拒绝、不可达、禁止、没有路由、没有回应") as c:
        connect_errors(c, g, net, [host for host, _, _ in ERRORS] + ["2001:db8:f::2"])
    with t.case(f"{DNS6} 只有 DNS 一个服务，别的端口都拒绝") as c:
        r = g.run(f"nc -vv {DNS6} 80", check=False)
        c.eq("exit code", r.rc, 1)
        c.has(r.err, "Connection refused")


def disconnect(t: Suite, g: Guest, net: Internet) -> None:
    # 只失去全局地址时本机的 ::1 仍然存在；关掉整个 IPv6 后内核报的是没有能当源地址的地址。
    for n, change, title in (
        (300, DROP, "host 的 IPv6 断了：guest 立刻得知没有路由，IPv4 和网关上的服务照样可用"),
        (400, "ip netns exec vmm sysctl -qw net.ipv6.conf.all.disable_ipv6=1",
         "host 关掉了整个 IPv6：guest 得到的错误一样，IPv4 照样可用"),
    ):
        with t.case(title) as c:
            net.shell(change)
            c.eq("UDP", udp_error(c, g, f"{FAR6} 7000 {n}"),
                 f"UDP {n} error ENETUNREACH icmp 1/0 from {GATEWAY6} mtu {MTU}")
            r = g.run(f"nc -vv -w 30 {FAR6} 7003", check=False)
            c.eq("TCP", r.rc, 1)
            c.match(r.err, r"^nc: .*: Network (is )?unreachable")
            if n == 300:
                ping = g.run(f"ping -c 1 -W 5 {FAR6}", check=False)
                c.eq("ping", ping.rc, 1)
                c.has(ping.out, "100% packet loss")
                c.eq("loopback", g.out(f"udpping {GATEWAY6} 7004 300"), "UDP 300 ok")
            c.eq("IPv4", sha256(g, f"echo 100000 | nc {FAR} 7003"), digest(100000))


def wire(t: Suite, g: Guest) -> None:
    with t.case("guest 没有丢掉任何坏包，协议栈也没有收到坏包") as c:
        counts = dict(line.split() for line in g.out("cat /proc/net/snmp6").splitlines())
        for key in ("Ip6InHdrErrors", "Ip6InTruncatedPkts", "Ip6ReasmFails", "Icmp6InCsumErrors", "Udp6InCsumErrors"):
            c.eq(key, counts[key], "0")
        c.eq("TCP errors", errors(g, "Tcp"), 0)
        c.eq("exit code", g.poweroff(), 0)
        for bad in (".bad_", "frag.bad", "frag.timeout"):
            c.lacks(g.log, bad)
    if not shutil.which("tcpdump"):
        t.skip("pcap", "tcpdump is not installed")
        return
    with t.case("tcpdump 读得懂协议栈发出的每一帧，校验和都对") as c:
        path = t.work / "n0.pcap"
        text = dump(path, f"ip6 and not ether src {MAC}")
        c.match(text, rf"{FAR6}\.7000 > {GUEST6}\.\d+: \[udp sum ok\]")
        for kind in ("router", "neighbor"):
            c.has(text, f"[icmp6 sum ok] ICMP6, {kind} advertisement")
        c.lacks(text, "bad icmp6 cksum")
        c.lacks(text, "truncated")
        # TCP 的校验和留给了网卡；ICMPv6 错误里引用的是 guest 的原包，它的校验和也一样。
        c.lacks(dump(path, f"ip6 and udp and not ether src {MAC}"), "bad udp cksum")


def arch_cases(t: Suite, g: Guest, net: Internet) -> None:
    with t.case("Arch Linux 的默认配置得到 IPv6 地址、网关和域名服务器") as c:
        nic = online(g, ipv6=True)
        status = g.out(f"networkctl --no-pager status {nic}")
        for pattern in (r"fd6d:766d:6d00:0:[0-9a-f:]+", LL, DNS6):
            c.match(status, rf"^ +{pattern}\s*$")
    with t.case("Arch Linux 的 pacman 从只有 IPv6 地址的仓库装包，校验签名") as c:
        install(g, "tree", "six.test")
        c.match(g.out("tree --version"), "^tree v")
    with t.case("curl 先试 IPv6；host 的 IPv6 断了之后退回 IPv4，内容仍然完整") as c:
        data = os.urandom(BIG)
        (net.work / "www/file").write_bytes(data)
        # both.test 给 curl 两个候选地址，IPv6 在前；six.test 只有 IPv6，用它确认第一条路确实断了。
        for address in (FAR6, FAR):
            if address == FAR:
                net.shell(DROP)
                c.eq("IPv6 only", g.run("curl -sS -6 http://six.test:8080/file -o /dev/null", check=False).rc, 7)
            curl = (f"curl -sS --resolve 'both.test:8080:[{FAR6}],{FAR}' -o /tmp/file "
                    "-w '%{remote_ip}' http://both.test:8080/file")
            c.eq("server", g.out(curl), address)
            c.eq("content", sha256(g, "cat /tmp/file"), hashlib.sha256(data).hexdigest())
        poweroff(c, g)


def auto_tests(t: Suite) -> None:
    if not t.setup() or not ready(t, "usernet-ipv6", "dnsmasq"):
        return
    net = Internet(t)
    # six.test 和 host 的域名服务器都只有 IPv6 地址，guest 用哪一种 IP 去问都要得到回答。
    net.shell("add_ipv6 && echo nameserver $FAR6 > $WORK/resolv.conf && "
              "ip netns exec vmm sysctl -qw net.ipv4.ping_group_range='0 0' && "
              "start_dns $FAR6 $FAR --local=/six.test/ --address=/six.test/$FAR6")
    net.peer("vmm", "udp_peer.py", "::1:7004")
    net.peer("vmm", "tcp_peer.py", "::1:7004=hash")
    net.peer("far", "udp_peer.py", f"{FAR6}:7000", f"{FAR6}:7001=who")
    net.peer("far", "tcp_peer.py", f"{FAR6}:7002=hash", f"{FAR6}:7003=bytes", f"{FAR}:7003=bytes")
    g = t.vmm("ipv6", "--netdev", f"user,id=n0,pcap={t.work}/n0.pcap", "--device",
              f"virtio-net-pci,netdev=n0,mac={MAC}", append="ip=dhcp", mem="512M", wrap=net.at("vmm"))
    other = Internet(t)
    other.shell("add_ipv6")
    arch = distro(t, other, f",pcap={other.work}/n0.pcap", ipv6=True)
    addresses(t, g)
    datagrams(t, g)
    streams(t, g, net)
    disconnect(t, g, net)
    wire(t, g)
    if arch:
        arch_cases(t, arch, other)


def manual_guide() -> None:
    vmtest.guide("从 guest 访问真正的互联网",
                 "./build/vmm --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 "
                 "--append ip=dhcp --initrd build/initramfs.cpio.gz guest-kernel/vmlinux",
                 f"host 要有 IPv6。guest 里 ip -6 addr 看到 fd6d:766d:6d00 开头的地址，echo nameserver {DNS6} > "
                 "/etc/resolv.conf 之后 ping6 和 traceroute6 -n 任何有 IPv6 地址的名字，和 host 相比多出第一跳")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
