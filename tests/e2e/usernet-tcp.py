#!/usr/bin/env python3
# tests/e2e/usernet-tcp.py — guest 经 host 建立 TCP 连接：内容、半关闭、断开、连接错误、流控、并发、curl 和 pacman
#
# 判据来自协议栈之外：内容由另一个 namespace 里的 tests/tcp_peer.py 计算 sha256；连不上时 guest 看到
# 的错误，和在 VMM 所在的 namespace 里直接运行同一个 BusyBox 得到的比较；两端的计数来自各自的内核。
# 每个状态转移、序号回绕和窗口的边界由单元测试 usernet_tcp_test 验证。
#
# 需要非特权 user namespace 和 dnsmasq，缺了整个 suite SKIP；没有 Arch 镜像时那一组 SKIP，见
# tools/build_arch_image.sh。设置 USERNET_TCP_ONLINE=1 时发行版那一组再从真正的互联网装 git 并克隆
# 一个仓库；结果取决于外网，所以平时不跑也不计 SKIP。host 的环境变量里有代理时 guest 也用它。

import hashlib
import os
import re
import shlex
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from usernet import (BIG, DNS, FAR, GATEWAY, GUEST, connect_errors, distro, dump, errors,
                     install, online, parallel_downloads, poweroff, sockets, tcp_frames, wait_for)
from tcp_peer import digest
from vmnet import Internet, ready, sha256, upload
from vmtest import Guest, Suite


BLACKHOLE = "198.18.0.2"
# 两端各有几 MiB 的缓冲，这么多肯定装不下。
STALLED = 64 << 20
STALL_MAX = 24 << 20
SIZES = [100000 + 50021 * i for i in range(40)]


def content(t: Suite, g: Guest, net: Internet) -> None:
    with t.case(f"上传：外面收到的内容和 guest 发出的一致，读完之后的回答也到了（半关闭）；经 {GATEWAY} 是 host 自己") as c:
        g.run(f"ping -c 1 -W 5 {GATEWAY}")
        base = sockets(g)
        want = upload(g, BIG)
        for peer in (f"{FAR} 7000", f"{GATEWAY} 7004"):
            c.eq(peer, g.out(f"nc {peer} < /tmp/up"), want)
    with t.case("下载：guest 收到的内容和外面发出的一致") as c:
        c.eq("download", sha256(g, f"echo {BIG} | nc {FAR} 7002"), digest(BIG))
    with t.case("一个字节也不发就关闭，外面读到头") as c:
        c.eq("empty", g.out(f"nc {FAR} 7000 < /dev/null"), f"0 {hashlib.sha256().hexdigest()}")
    with t.case("外面用 RST 断开，guest 得知；guest 中途不要了，外面也得知") as c:
        # BusyBox nc 在连接已经建立后遇到读错误仍返回成功，以它报告的 socket 错误为准。
        r = g.run(f"echo now | nc -vv {FAR} 7003")
        c.match(r.err, "^nc: net read: Connection reset by peer$")
        c.eq("short read", g.out(f"echo {BIG} | nc {FAR} 7002 | head -c 1000 | wc -c"), "1000")
        # VMM 退出时也会断开剩下的连接，必须在 guest 还在运行时看。
        wait_for(lambda: "bytes reset" in (t.work / "peer.log").read_text().splitlines(), 10, "peer reset")
    flow_control(t, g, net)
    with t.case(f"{len(SIZES)} 条连接同时下载，每一条的内容都对") as c:
        parallel_downloads(c, g, FAR, 7002, SIZES)
    with t.case("都关闭之后 host 的 socket 一个不剩，guest 没有收到坏段，协议栈也没有") as c:
        g.run(f"ping -c 1 -W 5 {GATEWAY}")
        c.eq("sockets", sockets(g), base)
        c.eq("errors", errors(g, "Ip", "Tcp"), 0)
        stats = g.monitor("info usernet")
        c.lacks(stats, ".bad_")
        c.lacks(stats, "tcp.table_full")


def flow_control(t: Suite, g: Guest, net: Internet) -> None:
    # monitor 里看窗口确实关上，同时从网卡两端读字节数：窗口关了不等于压力传到了另一端。
    with t.case("guest 的程序不读：外面的服务器发不下去，没有 64 MiB 堆在中间；接着读，内容完整") as c:
        g.run("mkfifo /tmp/go")
        down = g.start(f"set -o pipefail; echo {STALLED} | nc {FAR} 7002 | {{ read x < /tmp/go; sha256sum; }}")
        # nc 发完长度就半关闭，所以这里已经是 CLOSE-WAIT。远端进入 persist 才表明压力传到了服务器。
        wait_for(lambda: re.search(r":7002 CLOSE-WAIT snd-wnd 0 .*to-guest [1-9]", g.monitor("info usernet")),
                 10, "guest receive window to close")
        wait_for(lambda: "persist" in net.shell("ip netns exec far ss -nto 'sport = :7002'"),
                 10, "server receive window to close")
        rx = int(g.out("cat /sys/class/net/eth0/statistics/rx_bytes"))
        tx = int(net.shell("ip netns exec far cat /sys/class/net/v2/statistics/tx_bytes"))
        # 此前下载了一次 BIG，中途截断的下载最多再送来 BIG。
        for name, count in (("guest received", rx), ("far sent", tx)):
            c.true(f"{name} {count}", 0 < count < 2 * BIG + STALL_MAX)
        g.run("echo > /tmp/go")
        c.eq("resumed download", down.wait().out.strip(), f"{digest(STALLED)}  -")

    with t.case("外面的程序不读：guest 发不下去；接着读，内容完整") as c:
        up = g.start(f"set -o pipefail; head -c {STALLED} /dev/zero | nc {FAR} 7001")
        # monitor 显示字节数，发送时右移 TCP_WND_SHIFT 位；不足 8 字节也会在包里宣告零窗口。
        wait_for(lambda: re.search(r":7001 ESTABLISHED .*rcv-wnd [0-7] ", g.monitor("info usernet")),
                 10, "stack receive window to close")
        sent = int(g.out("cat /sys/class/net/eth0/statistics/tx_bytes"))
        c.true(f"guest sent {sent}", 0 < sent < 3 * BIG + STALL_MAX)
        gate = t.start("release", "sh", "-c", 'echo > "$1"', "-", t.work / "gate")
        c.eq("release peer", gate.wait(10), 0)
        c.eq("resumed upload", up.wait().out.strip(), f"{STALLED} {hashlib.sha256(bytes(STALLED)).hexdigest()}")


def failures(t: Suite, g: Guest, net: Internet) -> None:
    with t.case("连不上时 guest 看到的错误和 VMM 所在的主机直接连接时一样：拒绝、不可达、禁止、没有路由、没有回应") as c:
        connect_errors(c, g, net, [FAR, "203.0.113.99", "198.18.0.1", "100.64.0.1", BLACKHOLE])
    with t.case(f"{DNS} 只有 DNS 一个服务，别的端口都拒绝") as c:
        r = g.run(f"nc -vv {DNS} 80", check=False)
        c.eq("exit code", r.rc, 1)
        c.match(r.err, rf"^nc: {re.escape(DNS)} .*: Connection refused")
        c.eq("VMM exit code", g.poweroff(), 0)
        c.lacks(g.log, ".bad_")
        c.lacks(g.log, "tcp.table_full")
    if not shutil.which("tcpdump"):
        t.skip("pcap", "tcpdump is not installed")
        return
    path = t.work / "n0.pcap"
    with t.case("外面没有回应时，协议栈没有替它答应") as c:
        wire = dump(path, f"host {BLACKHOLE}", False)
        c.match(wire, rf"{re.escape(GUEST)}\.\d+ > {re.escape(BLACKHOLE)}\.9: Flags \[S\]")
        c.lacks(wire, f"{BLACKHOLE}.9 >")
    with t.case("tcpdump 读得懂协议栈发出的每一段") as c:
        tcp_frames(c, path)


def arch_cases(t: Suite, g: Guest, net: Internet) -> None:
    with t.case("Arch Linux 的 curl 用 8 条连接同时下载") as c:
        online(g)
        data = os.urandom(BIG)
        (net.work / "www/file").write_bytes(data)
        args = " ".join(f"http://far.test:8080/file -o /tmp/f{i}" for i in range(8))
        g.run(f"curl -sS --parallel --parallel-max 8 {args}")
        want = hashlib.sha256(data).hexdigest()
        c.eq("downloads", g.out("sha256sum /tmp/f?").splitlines(), [f"{want}  /tmp/f{i}" for i in range(8)])
        c.eq("refused", g.run("curl -sS http://far.test:9/", check=False).rc, 7)
    with t.case("Arch Linux 的 pacman 从外面的仓库装包，校验签名") as c:
        install(g, "tree")
        c.match(g.out("tree --version"), "^tree v")
        poweroff(c, g)


def auto_tests(t: Suite) -> None:
    if not t.setup() or not ready(t, "usernet-tcp", "dnsmasq"):
        return
    net = Internet(t)
    os.mkfifo(t.work / "gate")
    net.peer("vmm", "tcp_peer.py", "127.0.0.1:7004=hash")
    net.peer("far", "tcp_peer.py", "7000=hash", "7001=late", "7002=bytes", "7003=reset",
             "--gate", t.work / "gate", "--log", t.work / "peer.log")
    g = t.vmm("tcp", "--netdev", f"user,id=n0,pcap={t.work}/n0.pcap", "--device", "virtio-net-pci,netdev=n0",
              append="ip=dhcp", mem="512M", wrap=net.at("vmm"))
    other = Internet(t)
    arch = distro(t, other)
    content(t, g, net)
    failures(t, g, net)
    if not arch:
        return
    arch_cases(t, arch, other)
    if os.getenv("USERNET_TCP_ONLINE") == "1":
        with t.case("Arch Linux 从镜像自带的软件源装 git，克隆一个仓库") as c:
            real = t.arch("online", "--netdev", "user,id=n0", "--device", "e1000,netdev=n0")
            if real:
                online(real)
                # 让 guest 走和 host 一样的路，host 的回环地址在 guest 里是网关。
                proxy = os.getenv("https_proxy") or os.getenv("HTTPS_PROXY", "")
                proxy = shlex.quote(re.sub(r"//(127\.0\.0\.1|localhost):", f"//{GATEWAY}:", proxy))
                env = f"export http_proxy={proxy} https_proxy={proxy}; "
                real.run(env + "pacman -Syu --noconfirm --noprogressbar git && "
                         "GIT_TERMINAL_PROMPT=0 git clone https://github.com/gitster/git-manpages.git /tmp/clone && "
                         "git -C /tmp/clone fsck", timeout=200)
                poweroff(c, real)


def manual_guide() -> None:
    vmtest.guide("从 guest 访问真正的互联网",
                 "./build/vmm --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 "
                 "--append ip=dhcp --initrd build/initramfs.cpio.gz guest-kernel/vmlinux",
                 f"guest 里 echo nameserver {DNS} > /etc/resolv.conf，然后 wget -O - http://example.com。\n"
                 "VMM 加上 -v 时，每条连接的状态变化都打印在日志里。\n"
                 "USERNET_TCP_ONLINE=1 python3 tests/run.py usernet-tcp 让发行版装 git 并克隆一个仓库")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
