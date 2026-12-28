#!/usr/bin/env python3
# tests/e2e/usernet-hostfwd.py — 从外面连进 guest：地址、默认监听范围、拒绝连接、运行时增删和重启
#
# 判据来自协议栈之外：客户端是 VMM 所在的 namespace 和 far 里的普通程序，服务端是 guest 里的 BusyBox
# 和 OpenSSH，内容比较 sha256，客户端地址由 guest 的服务程序说出来。协议栈主动打开连接的每个状态
# 转移由单元测试 usernet_accept_test 验证。
#
# 需要非特权 user namespace 和 dnsmasq，缺了整个 suite SKIP；ssh 那一组需要 host 的 ssh 客户端和带
# openssh 的 Arch 镜像，缺了 SKIP，见 tools/build_arch_image.sh。

import hashlib
import os
import re
import shlex
import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from usernet import (BIG, FAR, GATEWAY, GUEST, IMAGE, VMM, distro, dump, install, online,
                     poweroff, sockets, tcp_frames, wait_for)
from vmnet import Internet, ready
from vmtest import TESTS, Guest, Suite


LOCAL = "127.0.0.1"
# 同一端口上的两条规则都写明地址。否则默认地址变成通配地址会导致绑定冲突，测不到实际的监听范围。
FORWARDS = (f",hostfwd=tcp::7000-:7000,hostfwd=tcp:{LOCAL}:7001-:7001,hostfwd=tcp::7002-:7002"
            f",hostfwd=tcp:{VMM}:7001-:7001,hostfwd=tcp::7009-:7009"
            ",hostfwd=udp::5300-:5300,hostfwd=udp:0.0.0.0:5301-:5300")
WHO = """tcpsvd 0 7001 sh -c 'echo "$TCPREMOTEADDR"'"""
SIZES = [100000 + i * 50021 for i in range(40)]


def sha(data: bytes) -> bytes:
    return f"{hashlib.sha256(data).hexdigest()}  -\n".encode()


def client(net: Internet, *args, data=b"", place="vmm") -> bytes:
    # 文件和 ssh 的标准输入输出是二进制，不能当日志解码。
    return subprocess.run([*net.at(place), *args], input=data, capture_output=True, check=True, timeout=60).stdout


def nc(net: Internet, port: int, data=b"", place="vmm") -> bytes:
    return client(net, "busybox", "nc", LOCAL if place == "vmm" else VMM, str(port), data=data, place=place)


def traffic(t: Suite, g: Guest, net: Internet, data: bytes) -> None:
    with t.case("从 host 连进 guest：上传和下载的内容一致，一端说完之后另一端还能回答（半关闭）") as c:
        g.run(f"head -c {BIG} /dev/urandom > /tmp/file")
        for server in ("tcpsvd -c 100 0 7000 sha256sum", WHO, "tcpsvd 0 7002 cat /tmp/file", "udpwho 5300"):
            g.start(server)
        g.run("until [ $(netstat -ltun | grep -cE ':(7000|7001|7002|5300) ') = 4 ]; do usleep 100000; done")
        base = sockets(g)
        c.eq("upload", nc(net, 7000, data), sha(data))
        c.eq("download", sha(nc(net, 7002)).decode(), g.run("sha256sum < /tmp/file").out)
    with t.case(f"{len(SIZES)} 条连接同时进来，每一条的内容都对") as c:
        with ThreadPoolExecutor(len(SIZES)) as pool:
            uploads = {n: pool.submit(nc, net, 7000, data[:n]) for n in SIZES}
            for n, result in uploads.items():
                c.eq(str(n), result.result(), sha(data[:n]))
    with t.case(f"guest 看到的客户端：host 自己是 {GATEWAY}，别的机器是它真正的地址") as c:
        for place, address in (("vmm", GATEWAY), ("far", FAR)):
            c.match(nc(net, 7001, place=place).decode(), rf"^{re.escape(address)}:\d+$")
    with t.case("没有写监听地址的转发只对本机开放，别的机器被拒绝") as c:
        c.eq("local service", nc(net, 7000, b"local"), sha(b"local"))
        p = t.start("far", *net.at("far"), "busybox", "nc", "-vv", VMM, 7000)
        c.eq("exit code", p.wait(), 1)
        c.match(p.err, rf"^nc: {re.escape(VMM)} .*: Connection refused")
    with t.case("guest 里没有人监听：host 的内核先替我们接受了连接，随后它被断开") as c:
        p = t.start("local", *net.at("vmm"), "busybox", "nc", "-vv", LOCAL, 7009)
        c.eq("exit code", p.wait(), 0)
        c.match(p.err, r"^127\.0\.0\.1 .* open$")
        c.match(p.err, "^nc: net read: Connection reset by peer$")
    with t.case("UDP：三个客户端同时发问，各自得到自己的回答；回答从客户端用的那个地址发出") as c:
        udp = ["python3", TESTS / "udp_client.py"]
        replies = client(net, *udp, LOCAL, "5300", "one", "two", "three").decode().splitlines()
        for line, word in zip(replies, ("one", "two", "three"), strict=True):
            c.match(line, rf"^CLIENT-{re.escape(GATEWAY)}:\d+ {word}$")
        c.eq("different ports", len({line.split()[0] for line in replies}), 3)
        c.match(client(net, *udp, "127.0.0.2", "5301", "four").decode(), rf"^CLIENT-{re.escape(GATEWAY)}:\d+ four$")
        c.match(client(net, *udp, VMM, "5301", "five", place="far").decode(), rf"^CLIENT-{re.escape(FAR)}:\d+ five$")
    monitor_cases(t, g, net)
    with t.case("客户端都走了之后，host 的 socket 一个不多，协议栈没有收到坏包") as c:
        wait_for(lambda: sockets(g) == base, 5, f"socket count to return to {base}")
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.log, ".bad_")
    if not shutil.which("tcpdump"):
        t.skip("pcap", "tcpdump is not installed")
        return
    with t.case("tcpdump 读得懂协议栈主动发出的 SYN 和之后的每一段") as c:
        path = t.work / "n0.pcap"
        text = dump(path, "tcp[tcpflags] & (tcp-syn|tcp-ack) == tcp-syn and dst port 7000")
        c.match(text, rf"{re.escape(GATEWAY)}\.\d+ > {re.escape(GUEST)}\.7000: Flags \[S\], .*options \[mss 1460,")
        for opt in (r"wscale [1-9]", "sackOK", "TS val"):
            c.match(text, rf"options \[.*{opt}")
        tcp_frames(c, path)


def monitor_cases(t: Suite, g: Guest, net: Internet) -> None:
    # 一条连接先发一半，撤掉它用的转发之后再发另一半。
    with t.case("info usernet 列出转发、连接的状态和窗口、UDP 流和计数") as c:
        held = subprocess.Popen([*net.at("vmm"), "busybox", "nc", LOCAL, "7000"],
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        t.on_exit(held.kill)
        assert held.stdin is not None
        held.stdin.write(b"first\n")
        held.stdin.flush()
        pattern = rf"^tcp {re.escape(GUEST)}:7000 <- {re.escape(GATEWAY)}:\d+ ESTABLISHED "
        def established():
            info = g.monitor("info usernet")
            if re.search(pattern + r".*unacked 0 to-guest 0 to-host 0$", info, re.M):
                return info

        info = wait_for(established, 10, "established connection")
        c.true("missing forward", f"hostfwd tcp:{LOCAL}:7000-{GUEST}:7000" in info.splitlines())
        c.match(info, pattern + r"snd-wnd \d+ rcv-wnd \d+ cwnd \d+ unacked 0 to-guest 0 to-host 0$")
        c.match(info, rf"^udp {re.escape(GUEST)}:5300 <- {re.escape(FAR)}:\d+ idle \d+ s$")
        c.match(info, r"^counters: .*tcp\.accepted \d+")
    with t.case("撤掉转发：新的连接被拒绝，已经建立的那一条继续把话说完") as c:
        g.monitor("hostfwd_remove tcp::7000")
        p = t.start("new", *net.at("vmm"), "busybox", "nc", "-vv", LOCAL, 7000)
        c.eq("exit code", p.wait(), 1)
        c.match(p.err, rf"^nc: {re.escape(LOCAL)} .*: Connection refused")
        c.eq("held", held.communicate(b"second\n", timeout=10)[0], sha(b"first\nsecond\n"))
        c.eq("held exit code", held.returncode, 0)
    with t.case("运行时加一条转发马上能用；端口已被占用、写错的规则报告原因") as c:
        g.monitor("hostfwd_add tcp::7010-:7001")
        c.match(g.monitor("hostfwd_add n0 tcp::7010-:7001", check=False), "^ERR .*Address already in use")
        c.match(g.monitor("hostfwd_add tcp:7010", check=False), "^ERR .*'tcp:7010' is not ")
        c.match(nc(net, 7010).decode(), rf"^{re.escape(GATEWAY)}:\d+$")


def ssh_cases(t: Suite, g: Guest, net: Internet, data: bytes) -> None:
    with t.case("从 host 用 ssh 登录 Arch Linux，标准输入和输出的内容一致") as c:
        online(g)
        install(g, "openssh")
        key = t.work / "key"
        gen = t.start("keygen", "ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "test", "-f", key)
        c.eq("keygen", gen.wait(), 0)
        pub = shlex.quote(key.with_suffix(".pub").read_text())
        g.run(f"mkdir -pm 700 /root/.ssh && printf %s {pub} > /root/.ssh/authorized_keys && "
              "systemctl enable --now sshd")
        # 第一次记下 guest 的主机密钥，之后必须还是它。
        ssh = ["ssh", "-F", "none", "-i", key, "-p", "2222", "-o", "BatchMode=yes", "-o",
               "StrictHostKeyChecking=accept-new", "-o", f"UserKnownHostsFile={t.work}/known", f"root@{LOCAL}"]
        boot = [*ssh, "cat /proc/sys/kernel/random/boot_id"]
        first = client(net, *boot)
        c.eq("ssh upload", client(net, *ssh, "sha256sum", data=data), sha(data))
        c.eq("ssh echo", sha(client(net, *ssh, "cat > /tmp/up && cat /tmp/up", data=data)), sha(data))
    with t.case("guest 重启之后同一条转发继续可用") as c:
        with g.reboot():
            g.start("exec systemctl reboot")
        g.run("systemctl start sshd")
        second = client(net, *boot)
        c.true("different boots", first and second and first != second)
        poweroff(c, g)


def auto_tests(t: Suite) -> None:
    if not t.setup() or not ready(t, "usernet-hostfwd", "dnsmasq"):
        return
    net = Internet(t)
    g = t.vmm("forward", "--netdev", f"user,id=n0,pcap={t.work}/n0.pcap{FORWARDS}", "--device",
              "virtio-net-pci,netdev=n0", append="ip=dhcp", wrap=net.at("vmm"))
    loops = []
    for name, props in (("on", ""), ("off", ",host-loopback=off")):
        loop = Internet(t)
        loop.peer("vmm", "tcp_peer.py", f"{LOCAL}:7100=hash", f"{VMM}:7101=hash")
        guest = t.vmm(name, "--netdev", f"user,id=n0,hostfwd=tcp::7001-:7001{props}", "--device",
                      "virtio-net-pci,netdev=n0", append="ip=dhcp", wrap=loop.at("vmm"))
        loops.append((loop, guest))
    arch = other = None
    if not (shutil.which("ssh") and shutil.which("ssh-keygen") and any(IMAGE.glob("repo/openssh-*.zst"))):
        t.skip("ssh 用例", "need host ssh and an Arch image with openssh")
    else:
        other = Internet(t)
        arch = distro(t, other, ",hostfwd=tcp:127.0.0.1:2222-:22")
    data = os.urandom(BIG)
    traffic(t, g, net, data)
    for loop, guest in loops:
        enabled = guest.name == "on"
        title = (f"默认：{GATEWAY} 就是 host 的 127.0.0.1" if enabled else
                 "host-loopback=off：guest 碰不到只在回环地址上的服务，host 网卡地址上的服务和端口转发照常")
        with t.case(title) as c:
            want = "6 " + hashlib.sha256(b"hello\n").hexdigest()
            r = guest.run(f"echo hello | nc -vv {GATEWAY} 7100", check=False)
            c.eq("loopback", (r.rc, r.out.strip()), (0, want) if enabled else (1, ""))
            if not enabled:
                c.match(r.err, rf"^nc: {re.escape(GATEWAY)} .*: Connection refused")
            c.eq("outer", guest.out(f"echo hello | nc {VMM} 7101"), want)
            guest.start(WHO)
            guest.run("until netstat -ltn | grep -q :7001; do usleep 100000; done")
            c.match(nc(loop, 7001).decode(), rf"^{re.escape(GATEWAY)}:\d+$")
            c.eq("exit code", guest.poweroff(), 0)
    if arch and other:
        ssh_cases(t, arch, other, data)


def manual_guide() -> None:
    vmtest.guide("从 host 用 ssh 登录 guest",
                 "./build/vmm --mode linux --smp 2 --mem 1G --monitor /tmp/mon --device ahci,drive=d0 "
                 "--drive id=d0,file=arch.img --netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22 "
                 "--device e1000,netdev=n0 ...",
                 "guest 里要有 sshd。host 上 ssh -p 2222 root@127.0.0.1，另开一个终端看\n"
                 "python3 tests/monitor_client.py /tmp/mon 'info usernet'")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
