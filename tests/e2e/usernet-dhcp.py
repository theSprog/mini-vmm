#!/usr/bin/env python3
# tests/e2e/usernet-dhcp.py — --netdev user 的 DHCP：BusyBox udhcpc、内核的 ip=dhcp、systemd-networkd 都能零配置得到地址；没有服务的端口立刻报告不可达
#
#   三次启动，每次用一个互相独立的 DHCP 客户端：
#     udhcpc            得到地址、自动续租、释放、别人拿走地址之后续租被拒绝
#     内核 ip=dhcp      挂根文件系统之前自己配好网卡，它的请求不带 UDP 校验和
#     systemd-networkd  发行版的默认配置（无镜像时 SKIP）
#
# 判据来自协议栈之外：各个客户端自己报告的租约，guest 内核配上的地址和路由、它的错误计数，以及
# tcpdump 对 pcap 里每条消息的解析和校验和检查。畸形的消息、租约到期的各种边界由单元测试
# usernet_dhcp_test、usernet_udp_test 和 fuzz target usernet_fuzz 验证。
#
# 都直接以当前用户运行，不建任何网卡。tcpdump 没有安装时，读 pcap 的用例 SKIP。

import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from usernet import DNS, GATEWAY, GUEST, MAC, dump, errors, online, poweroff, udp_error, wait_for
from vmtest import Guest, Suite


NEXT = "10.0.2.16"
LEASE = 16
# udhcpc 把租约放在环境变量里。先应用配置，再通知测试，这样读到 bound 就一定能查地址和路由。
HOOK = """#!/bin/sh
set -e
if [ "$TAG" = MAIN ]; then
    case "$1" in
        deconfig) ip addr flush dev "$interface"; ip link set "$interface" up;;
        bound) ip addr add "$ip/$mask" dev "$interface"; ip route add default via "$router";;
    esac
fi
echo "$1 ip=$ip/$mask router=$router dns=$dns lease=$lease server=$serverid"
"""
CLIENT = "udhcpc -f -i eth0 -s /tmp/apply"


def messages(path: Path) -> list[str]:
    return re.findall(r"DHCP-Message \(53\), length 1: (\w+)", dump(path, "port 67"))


def capture(t: Suite, title: str, path: Path) -> None:
    if not shutil.which("tcpdump"):
        t.skip(f"{title}：pcap", "tcpdump is not installed")
        return
    with t.case(f"{title}：tcpdump 读得懂每条消息，网关发出的校验和都对") as c:
        text = dump(path)
        c.match(text, rf"{re.escape(GATEWAY)}\.67 > .*\[udp sum ok\] BOOTP/DHCP, Reply")
        for bad in ("wrong icmp cksum", "truncated", "invalid"):
            c.lacks(text, bad)
        # guest 的校验和可能留给了网卡，只看网关发出的包。
        c.lacks(dump(path, f"udp and src {GATEWAY}"), "bad udp cksum")


def configured(c: vmtest.Case, g: Guest) -> None:
    c.has(g.out("ip -4 addr show dev eth0"), f"inet {GUEST}/24 ")
    c.has(g.out("ip route"), f"default via {GATEWAY} dev eth0")
    g.run(f"ping -c 1 -W 5 {GATEWAY}")


def busybox(t: Suite, g: Guest) -> None:
    lease = re.escape(f"ip={GUEST}/24 router={GATEWAY} dns={DNS} lease={LEASE} server={GATEWAY}")
    with t.case("udhcpc：得到地址、子网掩码、网关、DNS 和要求的租期，配上之后能用") as c:
        g.run(f"cat > /tmp/apply <<'EOF'\n{HOOK}EOF\nchmod +x /tmp/apply")
        main = g.start(f"TAG=MAIN {CLIENT} -x lease:{LEASE} -p /tmp/main")
        main.out.wait(rf"^bound {lease}\n", timeout=30)
        configured(c, g)
    with t.case("traceroute 一跳就到：端口不可达的报告从探测的那个地址发回来") as c:
        text = g.run(f"traceroute -n -w 2 {DNS}").out
        c.match(text, rf"^ 1  {re.escape(DNS)}(  [0-9.]+ ms){{3}}")
        c.lacks(text, "\n 2  ")
    with t.case("没有服务的 UDP 端口立刻报错，不必等超时") as c:
        c.match(udp_error(c, g, f"{DNS} 9 10"), rf"^UDP 10 error ECONNREFUSED icmp 3/3 from {re.escape(DNS)} ")
    with t.case("udhcpc：租期过半时自动续租"):
        main.out.wait(rf"^renew {lease}\n", timeout=30)
        before = errors(g, "Ip", "Icmp", "Udp")

    # AGAIN 与 MAIN 用同一标识，释放之后 OTHER 换个标识指名要这个地址，MAIN 续租时它已经属于别人。
    with t.case("释放之后，指名要这个地址的另一个客户端得到它，原来的客户端换一个") as c:
        again = g.start(f"{CLIENT} -p /tmp/again")
        again.out.wait(rf"^bound ip={re.escape(GUEST)}/", timeout=30)
        g.run("kill -USR2 $(cat /tmp/again)")
        again.out.wait(r"^deconfig .*\n(?s:.*?)^deconfig ", timeout=30)
        g.run("kill $(cat /tmp/again)")
        again.wait()
        other = g.out(f"{CLIENT} -n -q -B -x 0x3d:00aabb -r {GUEST}")
        c.match(other, rf"^bound ip={re.escape(GUEST)}/")
        c.match(g.out(f"{CLIENT} -n -q"), rf"^bound ip={re.escape(NEXT)}/")
    with t.case("地址已经是别人的，续租被拒绝，udhcpc 重新申请") as c:
        g.run("kill -USR1 $(cat /tmp/main)")
        main.out.wait(rf"^nak .*\n(?s:.*?)^bound ip={re.escape(NEXT)}/", timeout=30)
        c.eq("new address", g.out("ip -4 addr show dev eth0 | awk '/inet/ { print $2 }'"), f"{NEXT}/24")
    with t.case("guest 没有丢掉任何坏包") as c:
        c.eq("errors before and after release", (before, errors(g, "Ip", "Icmp", "Udp")), (0, 0))
        c.eq("exit code", g.poweroff(), 0)
    capture(t, "udhcpc", t.work / "udhcpc.pcap")


def kernel(t: Suite, g: Guest) -> None:
    with t.case("内核 ip=dhcp：进入用户态之前网卡已经配好") as c:
        configured(c, g)
        c.match(g.out("cat /proc/net/pnp"), rf"^nameserver {re.escape(DNS)}$")
        c.eq("errors", errors(g, "Ip", "Icmp", "Udp"), 0)
        c.eq("exit code", g.poweroff(), 0)
    path = t.work / "kernel.pcap"
    capture(t, "内核 ip=dhcp", path)
    if shutil.which("tcpdump"):
        with t.case("内核 ip=dhcp：四条消息就完成，请求不带校验和也收下") as c:
            c.eq("messages", messages(path), ["Discover", "Offer", "Request", "ACK"])
            c.has(dump(path), "0.0.0.0.68 > 255.255.255.255.67: [no cksum] BOOTP/DHCP, Request")


def networkd(t: Suite, g: Guest) -> None:
    path = t.work / "networkd.pcap"
    with t.case("systemd-networkd：发行版的默认配置得到地址、网关、DNS") as c:
        nic = online(g)
        status = g.out(f"networkctl --no-pager status {nic}")
        c.match(status, rf"^ *Address: {re.escape(GUEST)} \(DHCPv4 via {re.escape(GATEWAY)}\)")
        c.match(status, rf"^ *Gateway: {re.escape(GATEWAY)}\s*$")
        c.match(status, rf"^ *DNS: {re.escape(DNS)}\s*$")
        c.match(g.out("ip -c=never -4 route"), rf"^default via {re.escape(GATEWAY)} dev en\S* proto dhcp")
        g.run(f"ping -c 1 -W 5 {GATEWAY}")
        g.run(f"networkctl renew {nic}")
        # networkd 不报告续租结果，第二个 ACK 出现才可以关机。
        if shutil.which("tcpdump"):
            wait_for(lambda: messages(path).count("ACK") >= 2, 10, "renewal ACK")
        c.eq("errors", errors(g, "Ip", "Icmp", "Udp"), 0)
        poweroff(c, g)
    capture(t, "systemd-networkd", path)
    if shutil.which("tcpdump"):
        with t.case("systemd-networkd：续租成功，关机时释放") as c:
            c.eq("messages", messages(path), ["Discover", "Offer", "Request", "ACK", "Request", "ACK", "Release"])


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    nic = f"virtio-net-pci,netdev=n0,mac={MAC}"
    client = t.vmm("udhcpc", "--netdev", f"user,id=n0,pcap={t.work}/udhcpc.pcap", "--device", nic, mem="512M")
    ip = t.vmm("kernel", "--netdev", f"user,id=n0,pcap={t.work}/kernel.pcap", "--device",
               f"e1000,netdev=n0,mac={MAC}", append="ip=dhcp", mem="512M")
    arch = t.arch("networkd", "--netdev", f"user,id=n0,pcap={t.work}/networkd.pcap", "--device", nic)
    busybox(t, client)
    kernel(t, ip)
    if arch:
        networkd(t, arch)


def manual_guide() -> None:
    vmtest.guide("看一次 DHCP 对话",
                 "./build/vmm --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 "
                 "--append ip=dhcp --initrd build/initramfs.cpio.gz guest-kernel/vmlinux",
                 f"guest 里 ip addr 已经有 {GUEST}。另开一个终端运行 tcpdump -nn -vv -r /tmp/n0.pcap port 67，\n"
                 f"依次是 Discover、Offer、Request、ACK 四条消息，后两条里的地址是 {GUEST}")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
