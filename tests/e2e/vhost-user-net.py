#!/usr/bin/env python3
# tests/e2e/vhost-user-net.py — --netdev vhost-user：收发队列交给 passt 和 DPDK testpmd，按对数启停，带着没分段的帧在虚拟机之间来往，对方被杀
#
#   第一组：对方是 passt（只有一对队列），它以普通进程的身份待在 tests/internet.sh 的 namespace vmm 里。
#   第二组：对方是 testpmd（net_vhost，两对队列），一个端口，收到的帧原样从同一对队列送回。
#   第三组：同样的 testpmd，两个端口各接一台虚拟机，从一个端口收到的从另一个端口发出。
#
# 判据：传输的内容用 sha256 核对；第二组的 ethloop 逐字节比对，每对队列各自的中断数说明帧走了哪一对。
# passt 和 testpmd 是没有改过的程序，说明协议的格式对。消息的内容、次序和出错的分支由单元测试
# vhost_user_net_test 验证。
#
# 第一组需要非特权 user namespace、passt 和 dnsmasq，后两组需要 dpdk-testpmd，缺了相关用例 SKIP。

import hashlib
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from tcp_peer import digest
from vmnet import BYTES_PORT, ECHO_PORT, HASH_PORT, PasstNetwork, sha256, upload
from vmm_counters import io_wakeups
from vmtap import DRIVER, rx_irqs
from vmtest import Case, Guest, Netns, Proc, Suite

BIG, LOOPS = 20 << 20, 200
MAC_A, MAC_B = "52:54:00:00:00:01", "52:54:00:00:00:02"
RX = "cat /sys/class/net/eth0/statistics/rx_packets"
CARRIER = "cat /sys/class/net/eth0/carrier"
SHARED = ("--mem-backend", "memfd")


def rebind(g: Guest) -> None:
    dev = g.out("basename $(readlink -f /sys/class/net/eth0/device/..)")
    g.run(f"cd {DRIVER} && echo {dev} > unbind && echo {dev} > bind && ip link set eth0 up")


class Passt:
    def __init__(self, t: Suite) -> None:
        self.net = PasstNetwork(t)
        self.disk = t.work / "disk"
        data = os.urandom(BIG)
        self.disk.write_bytes(data)
        # 在 VMM 打开镜像前取判据；如果镜像被误写，拿同一时刻的两份读数比较仍会相等。
        self.disk_digest = hashlib.sha256(data).hexdigest()
        self.sock = self.net.sock
        self.start()
        self.g = t.vmm("nat", *self.args(1), smp=2, mem="512M", append="ip=dhcp", wrap=self.net.wrap)

    def args(self, pairs: int) -> list[str]:
        return [*SHARED, "--netdev", f"vhost-user,id=n0,path={self.sock},queues={pairs}",
                "--device", "virtio-net-pci,netdev=n0", "--drive", f"id=d0,file={self.disk}",
                "--device", "virtio-blk-pci,drive=d0"]

    def start(self) -> None:
        # passt 准备好监听 socket 后才写 pid。保留前台进程句柄来精确杀掉这一份，时限只兜底启动卡死。
        pid = self.sock.with_name("pid")
        pid.unlink(missing_ok=True)
        self.proc = self.net.t.start("passt", *self.net.at("vmm"), "passt", "-f", "-q", "--vhost-user",
                                     "-s", self.sock, "-P", pid)
        deadline = time.monotonic() + 20
        while not (pid.exists() and pid.read_text().strip()):
            if self.proc.popen.poll() is not None or time.monotonic() >= deadline:
                raise vmtest.Failed(f"passt not ready: {self.proc.err.text}")
            time.sleep(0.01)


def passt_cases(t: Suite, p: Passt) -> None:
    g, far = p.g, p.net.FAR
    download = f"echo {BIG} | nc {far} {BYTES_PORT}"
    want = digest(BIG)
    with t.case("guest 从 passt 得到地址和 65520 的 MTU，经它解析域名") as c:
        c.eq("MTU", g.out("cat /sys/class/net/eth0/mtu"), "65520")
        c.has(g.log, f"1 queue pair handled by the vhost-user back end {p.sock}")
        g.run("cp /proc/net/pnp /etc/resolv.conf")
        c.eq("DNS records", len(re.findall(rf"^Address.*{re.escape(far)}$", g.out("nslookup far.test"), re.M)), 1)
    with t.case("经 passt 的 TCP 和 UDP：两个方向的内容都对") as c:
        sent = upload(g, BIG)
        c.eq("upload", g.out(f"nc {far} {HASH_PORT} < /tmp/up"), sent)
        # ttyS1 的输出也经 eventfd 唤醒 I/O 线程（isa_serial.c 的 tx_pending）。哈希分几批送回
        # 取决于调度，所以采样时只执行短命令、收退出码，散列和帧计数都在采样窗口外取回。
        g.run(f"cat > /tmp/get <<'EOF'\nset -o pipefail\n{download} | sha256sum > /tmp/sum\nEOF")
        before = int(g.out(RX))
        start = io_wakeups(g)
        g.run("sh /tmp/get")
        wake = io_wakeups(g) - start
        frames = int(g.out(RX)) - before
        c.eq("download", g.out("cat /tmp/sum"), f"{want}  -")
        c.eq("UDP reply", g.out(f"echo question | nc -u -w 2 {far} {ECHO_PORT}"), "question")
    # 帧和中断都不经过 I/O 线程，不应随每批数据唤醒它。
    with t.case("收发不经过 VMM：下载收到的帧数与 I/O 线程醒来次数") as c:
        t.say(f"   {frames} frames, {wake} I/O thread wakeups")
        c.true(f"too few frames: {frames}", frames >= 100)
        c.true(f"wakeups {wake} for {frames} frames", wake * 10 < frames)
    with t.case("guest 重启后从同一个 passt 再次得到地址，照常收发") as c:
        with g.reboot():
            g.start("reboot -f")
        c.eq("download", sha256(g, download), want)
    with t.case("passt 被杀：VMM 说清丢了谁，guest 看到网线断开，磁盘照常，驱动能重新绑定") as c:
        p.proc.kill()
        g.run(f'until [ "$({CARRIER})" = 0 ]; do sleep 0.1; done', timeout=10)
        c.eq("disk", sha256(g, "cat /dev/vda"), p.disk_digest)
        rebind(g)
        c.eq("carrier after rebind", g.out(CARRIER), "0")
        c.eq("exit code", g.poweroff(), 0)
        c.match(g.log, rf"lost the vhost-user back end {re.escape(str(p.sock))} \(pid \d+\): it closed the connection")
    with t.case("queues= 多于 passt 提供的一对时拒绝启动") as c:
        p.start()
        cmd = t.vmm_argv(p.args(2), smp=2, mem="512M", append="ip=dhcp")
        bad = p.net.start("pairs", *cmd)
        c.eq("exit code", bad.wait(), 1)
        c.has(bad.err, f"2 queue pairs requested, the vhost-user back end {p.sock} has 1")


class Switch:
    def __init__(self, t: Suite, name: str, *ports: str) -> None:
        self.t = t
        # 不用大页和 PCI 设备，独立网络 namespace 防止它访问 host 网卡。legacy-ol-flags 使转发时
        # 仍带着收到的“校验和没算、没分段”标记。
        args = ["unshare", "-Unc", "dpdk-testpmd", "--no-huge", "-m", "256", "--no-pci", "-l", "0-1",
                f"--file-prefix={t.work.name}-{name}"]
        for i, port in enumerate(ports):
            args += ["--vdev", f"net_vhost{i},iface={t.work}/{port}.sock,queues=2,tso=1,legacy-ol-flags=1"]
        args += ["--", "-i", "--nb-cores=1", "--rxq=2", "--txq=2", "--total-num-mbufs=4096", "--auto-start"]
        self.proc = Proc(t, name, args, stdin=subprocess.PIPE)
        # 打出提示符时各端口已在监听。
        self.proc.out.wait("^testpmd> ", timeout=20)

    def boot(self, port: str, mac: str, bus: str = "pci") -> Guest:
        return self.t.vmm(f"{port}-{bus}", *SHARED, "--netdev",
                          f"vhost-user,id=n0,path={self.t.work}/{port}.sock,queues=2", "--device",
                          f"virtio-net-{bus},netdev=n0,mac={mac}", smp=2)

    def stop(self, c: Case) -> None:
        assert self.proc.popen.stdin is not None
        self.proc.popen.stdin.close()
        c.eq("testpmd exit code", self.proc.wait(), 0)


def loop(c: Case, g: Guest, cpu: int, queue: int) -> None:
    # 每对队列归一个 CPU。内核自己偶尔发的帧（邻居发现）也会被送回来，走哪一对都有可能。
    before = rx_irqs(g)
    c.match(g.out(f"taskset -c {cpu} ethloop eth0 {LOOPS}"), f"^ETHLOOP-ok-{LOOPS}-bad-0-lost-0$")
    after = rx_irqs(g)
    delta = [after[i] - before[i] for i in range(2)]
    c.true(f"interrupts on queue {queue}: {delta}", delta[queue] > delta[1 - queue] * 5)


def loop_cases(t: Suite, sw: Switch, g: Guest) -> None:
    with t.case("两对队列：CPU 0 发的帧经第 0 对来回") as c:
        g.run("ip link set eth0 up")
        c.eq("channels", g.out("ethchan eth0"), "CHANNELS max=2 combined=2")
        loop(c, g, 0, 0)
    with t.case("两对队列：CPU 1 发的帧经第 1 对来回") as c:
        loop(c, g, 1, 1)
    with t.case("只用一对时都走第 0 对") as c:
        c.eq("channels", g.out("ethchan eth0 1"), "CHANNELS max=2 combined=1")
        loop(c, g, 1, 0)
    with t.case("再用两对时第 1 对重新工作") as c:
        c.eq("channels", g.out("ethchan eth0 2"), "CHANNELS max=2 combined=2")
        loop(c, g, 1, 1)
    with t.case("驱动重新绑定后，两对照常") as c:
        rebind(g)
        c.eq("channels", g.out("ethchan eth0"), "CHANNELS max=2 combined=2")
        loop(c, g, 1, 1)
        c.eq("exit code", g.poweroff(), 0)
    # MMIO 只有一条中断线，看不出走哪一对。
    with t.case("virtio-net-mmio，接在前一个 VMM 用过的端口上") as c:
        other = sw.boot("loop", MAC_A, "mmio")
        other.run("ip link set eth0 up")
        c.match(other.out(f"ethloop eth0 {LOOPS}"), f"^ETHLOOP-ok-{LOOPS}-bad-0-lost-0$")
        c.eq("exit code", other.poweroff(), 0)
        sw.stop(c)


def pair(t: Suite, sw: Switch, a: Guest, b: Guest) -> None:
    with t.case("两台虚拟机经 testpmd 相连：内容对，一帧平均带着几个 MTU 的数据") as c:
        for g, ip in ((b, 2), (a, 1)):
            g.run(f"ip link set eth0 up && ip addr add 10.1.0.{ip}/24 dev eth0")
        server = b.start(f"nc -l -p {HASH_PORT} -e /usr/bin/sha256sum")
        a.run(f"head -c {BIG} /dev/urandom > /tmp/up")
        sent = sha256(a, "cat /tmp/up")
        # 单次监听不能用试连探测，否则会把唯一一次传输用掉。
        # nc 也可能用一个双栈 socket 同时接收 IPv4 和 IPv6 连接。
        b.run(f"until grep -q ':{HASH_PORT:04X} .* 0A ' /proc/net/tcp*; do sleep 0.1; done",
              timeout=30)
        c.eq("upload", a.out(f"nc 10.1.0.2 {HASH_PORT} < /tmp/up"), f"{sent}  -")
        server.wait()
        frames = int(b.out(RX))
        c.true(f"frames: {frames}", 0 < frames < BIG // 1500 // 4)
        c.eq("exit code of A", a.poweroff(), 0)
        c.eq("exit code of B", b.poweroff(), 0)
        sw.stop(c)


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    bad = ["--netdev", f"vhost-user,id=n0,path={t.work}/missing", "--device"]
    with t.case("内存不能共享时拒绝启动，说出要加的选项") as c:
        c.refuses("--mem-backend memfd", *bad, "virtio-net-pci,netdev=n0")
    with t.case("对方没有在监听") as c:
        c.refuses(f"{t.work}/missing", *SHARED, *bad, "virtio-net-pci,netdev=n0")
    with t.case("e1000 没有可以交出去的队列") as c:
        c.refuses("needs a virtio NIC", *SHARED, *bad, "e1000,netdev=n0")

    missing = [s for s in ("passt", "dnsmasq") if not shutil.which(s)]
    p = None
    if missing:
        t.skip("passt", f"not installed: {', '.join(missing)}")
    elif not Netns.usable():
        t.skip("passt", "unprivileged user namespaces are disabled")
    else:
        p = Passt(t)
    if not shutil.which("dpdk-testpmd"):
        t.skip("testpmd", "dpdk-testpmd is not installed")
    elif subprocess.run(["unshare", "-Unc", "true"], capture_output=True).returncode:
        t.skip("testpmd", "unprivileged user namespaces are disabled")
    else:
        loop_sw = Switch(t, "single", "loop")
        g = loop_sw.boot("loop", MAC_A)
        bridge = Switch(t, "bridge", "a", "b")
        b, a = bridge.boot("b", MAC_B), bridge.boot("a", MAC_A)
        loop_cases(t, loop_sw, g)
        pair(t, bridge, a, b)
    if p:
        passt_cases(t, p)


def manual_guide() -> None:
    vmtest.guide("和 stream、vhost-net、QEMU 比较吞吐和 CPU",
                 "python3 tests/net_compare.py --backends passt-vu,passt,tap-vhost,qemu-passt-vu --offload on",
                 "同一个 passt，vhost-user 比 stream 少一次复制和 VMM 的系统调用。机器上不能有别的负载，否则数字没有意义")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
