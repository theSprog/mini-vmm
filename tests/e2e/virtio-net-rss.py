#!/usr/bin/env python3
# tests/e2e/virtio-net-rss.py — virtio-net 的 RSS 和哈希报告：Linux 驱动配置 key、间接表和字段，每条流进它该进的接收队列，guest 看到的哈希值正确
#
# 判据：guest 里的 ethrss 打印驱动正在用的 key、间接表和字段，rxhash 打印每一帧实际的接收队列和
# 哈希值，tests/rss_expect.py 按 Toeplitz 的定义算出该有的结果，两者逐帧对照。
#
# 分流由挂在 TAP 上的 eBPF 程序做，装载它要 CAP_BPF，而且要在最初的 user namespace 里。所以先用
# tools/setup_privileges.sh 装的 minivmm-bpf 运行 build/rss-load，装好程序之后再由它进入 namespace，
# VMM 经 rss-fds= 接过打开的程序和 map，自己没有任何权限。

import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from rss_expect import Frames, compare
from vmnet import NetPeer, ready
from vmtest import ROOT, Case, Netns, Suite

RSS_LOAD = ["/usr/local/libexec/minivmm-bpf", "--inh-caps", "+bpf", "--ambient-caps", "+bpf",
            str(ROOT / "build" / "rss-load")]
HOST_IP, GUEST_IP = "10.0.2.1", "10.0.2.15"
HOST_IP6, GUEST_IP6 = "fd00::1", "fd00::2"
PAIRS = 4
# 每种协议的流数。默认的间接表把四个队列均匀分给哈希值，全部流避开某个队列的概率是
# 4 x (3/4)^FRAMES，可以忽略
FLOWS = 32
FRAMES = 4 * FLOWS

# TCP 和 UDP、IPv4 和 IPv6 各 FLOWS 条流，每条流一帧。guest 上没人监听这些端口，TCP 的 SYN 会立刻
# 得到 RST，不会重发
SEND_FLOWS = """import socket, sys
for addr, fam in (sys.argv[1], socket.AF_INET), (sys.argv[2], socket.AF_INET6):
    for i in range(int(sys.argv[3])):
        s = socket.socket(fam, socket.SOCK_DGRAM)
        s.sendto(b"x" * 100, (addr, 7000 + i))
        s = socket.socket(fam, socket.SOCK_STREAM)
        try:
            s.connect((addr, 7100 + i))
        except ConnectionRefusedError:
            pass"""


class Machine:
    """A guest with one virtio-net NIC on a TAP device in a namespace of its own."""

    def __init__(self, t: Suite, name: str, nic: str, netdev: str = "", rss: bool = True) -> None:
        self.ns = Netns(t)
        # IPv6 地址不等重复地址检测，这个网段上只有 host 和 guest
        self.ns.run("sh", "-ec", f"""ip tuntap add dev tap0 mode tap {'multi_queue' if rss else ''}
            ip addr add {HOST_IP}/24 dev tap0; ip addr add {HOST_IP6}/64 dev tap0 nodad; ip link set tap0 up""")
        self.peer = NetPeer(self.ns, HOST_IP, 16)
        if rss:
            netdev += f",queues={PAIRS},rss-fds={{RSS_FDS}}"
        self.guest = t.vmm(name, "--netdev", f"tap,id=n0,ifname=tap0{netdev}", "--device",
                           f"virtio-net-pci,netdev=n0,{nic}", smp=PAIRS,
                           wrap=[*(RSS_LOAD if rss else []), *self.ns.wrap])

    def up(self) -> None:
        self.guest.run(f"""set -e; ethfeat eth0 rx-hashing on
            echo 0 > /proc/sys/net/ipv6/conf/eth0/accept_dad; ip link set eth0 up
            ip addr add {GUEST_IP}/24 dev eth0; ip addr add {GUEST_IP6}/64 dev eth0
            until [ "$(cat /sys/class/net/eth0/carrier)" = 1 ]; do sleep 0.1; done""")

    def features(self) -> str:
        """The bits MQ, HASH_REPORT and RSS that the driver accepted."""
        bits = self.guest.out("cat /sys/class/net/eth0/device/features")
        return bits[22] + bits[57] + bits[60]

    def frames(self) -> Frames:
        """Send every flow once and compare each frame with the configuration that the driver uses."""
        config = self.guest.out("ethrss eth0")
        capture = self.guest.start(f"rxhash eth0 {FRAMES}")
        capture.out.wait("^RXHASH-READY")
        self.ns.run("python3", "-I", "-c", SEND_FLOWS, GUEST_IP, GUEST_IP6, FLOWS)
        return compare(config, capture.wait().out)

    def tap_queues(self) -> tuple[int, int]:
        """Queues of the TAP device: attached, detached."""
        m = re.search(r"numqueues (\d+) numdisabled (\d+)", self.ns.run("ip", "-d", "link", "show", "tap0"))
        return int(m[1]), int(m[2])


def check_frames(c: Case, f: Frames, queues: set[int], hashes: int | None = None) -> None:
    c.eq("frames", f.total, FRAMES)
    c.eq("frames on the right queue", f.queue_ok, FRAMES)
    c.eq("queues", f.queues, queues)
    if hashes is not None:
        c.eq("frames with the right hash", f.hash_ok, hashes)


# ------------------------------------------------------------------
def command_line(t: Suite) -> None:
    def run(*argv: object) -> tuple[int, str]:
        done = subprocess.run([str(a) for a in argv], capture_output=True, text=True, timeout=60)
        return done.returncode, done.stdout + done.stderr

    with t.case("--device help 列出 rss 和 hash") as c:
        rc, out = run(t.paths.vmm, "--device", "help")
        c.eq("exit code", rc, 0)
        c.match(out, "virtio-net-pci .*rss=on.*hash=on")
    with t.case("rss=on 需要多个队列") as c:
        c.eq("exit code", run(t.paths.vmm, "--netdev", "tap,id=n0,ifname=t0", "--device",
                              "virtio-net-pci,netdev=n0,rss=on", "--initrd", t.paths.initrd, t.paths.vmlinux)[0], 1)
    with t.case("入库的 eBPF 指令是由现在的源码编出来的") as c:
        rc, out = run(ROOT / "tools" / "bpf" / "build.sh", "--check")
        c.true(f"exit code {rc}: {out}", rc == 0)


def hash_cases(t: Suite, m: Machine) -> None:
    g = m.guest
    with t.case("驱动协商 HASH_REPORT，四种协议的每一帧都带着按驱动的 key 算出的哈希") as c:
        c.eq("MQ, HASH_REPORT, RSS bits", m.features(), "010")
        m.up()
        f = m.frames()
        c.eq("frames", f.total, FRAMES)
        c.eq("frames with the right hash", f.hash_ok, FRAMES)
    with t.case("网络头是 20 字节，下载的数据完整") as c:
        c.eq("sha256", m.peer.download(g), m.peer.blob_sha256)
        c.eq("exit code", g.poweroff(), 0)


def rss_cases(t: Suite, m: Machine) -> None:
    g = m.guest
    with t.case("驱动协商 RSS，默认的间接表把流分到所有队列，每一帧的队列和哈希都对") as c:
        c.eq("MQ, HASH_REPORT, RSS bits", m.features(), "111")
        m.up()
        check_frames(c, m.frames(), {0, 1, 2, 3}, FRAMES)
        c.eq("TAP queues", m.tap_queues(), (PAIRS, 0))
        c.eq("sha256", m.peer.download(g), m.peer.blob_sha256)

    with t.case("ethtool -X 换间接表：流只进表里的队列 1 和 3") as c:
        g.run("ethrss eth0 table 3,1,1")
        check_frames(c, m.frames(), {1, 3})

    # 只按地址算的哈希 guest 看不到：内核只留用带端口的（l4_hash），其余的自己重算。这两种协议的一半帧
    # 由队列来证明设备算对了
    with t.case("换 key，UDP/IPv4 和 TCP/IPv6 只按地址算：队列和哈希跟着变") as c:
        g.run(f"ethrss eth0 key {bytes(range(1, 41)).hex()}")
        g.run("ethrss eth0 fields udp4 sd; ethrss eth0 fields tcp6 sd")
        c.has(g.out("ethrss eth0"), "RSS-FIELDS tcp4=sdfn udp4=sd tcp6=sd udp6=sdfn")
        check_frames(c, m.frames(), {1, 3}, FRAMES // 2)

    with t.case("间接表只有队列 1：所有帧都进队列 1，TAP 只挂前两个队列") as c:
        g.run("ethrss eth0 table 1")
        check_frames(c, m.frames(), {1})
        c.eq("TAP queues", m.tap_queues(), (2, PAIRS - 2))

    with t.case("解绑（设备复位）后只剩一个队列，重新绑定后驱动从默认的间接表开始") as c:
        driver = "/sys/bus/pci/drivers/virtio-pci"
        device = g.out("basename $(readlink -f /sys/class/net/eth0/device/..)")
        g.run(f"echo {device} > {driver}/unbind")
        c.eq("TAP queues after unbind", m.tap_queues(), (1, PAIRS - 1))
        g.run(f"echo {device} > {driver}/bind")
        m.up()
        check_frames(c, m.frames(), {0, 1, 2, 3}, FRAMES)
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.log, "needs reset")


def vhost_cases(t: Suite, m: Machine) -> None:
    with t.case("收发不经过 VMM，分流照样按驱动的间接表") as c:
        c.eq("MQ, HASH_REPORT, RSS bits", m.features(), "101")
        m.up()
        check_frames(c, m.frames(), {0, 1, 2, 3})
        c.eq("sha256", m.peer.download(m.guest), m.peer.blob_sha256)
        c.eq("exit code", m.guest.poweroff(), 0)


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    t.head("命令行约束")
    command_line(t)
    if not ready(t, "guest 网络用例"):
        return
    bpf = subprocess.run([*RSS_LOAD, "true"], capture_output=True).returncode == 0
    vhost = os.access("/dev/vhost-net", os.R_OK | os.W_OK)

    plain = Machine(t, "hash", "hash=on,packed=on", rss=False)
    steered = Machine(t, "rss", "rss=on,hash=on") if bpf else None
    in_kernel = Machine(t, "vhost", "rss=on", ",vhost=on") if bpf and vhost else None

    t.head("只有哈希报告：hash=on,packed=on，一个队列")
    hash_cases(t, plain)
    if not steered:
        t.skip("RSS 用例", "cannot load an eBPF program: run tools/setup_privileges.sh as root once")
        return
    t.head(f"RSS：rss=on,hash=on，queues={PAIRS}，--smp {PAIRS}")
    rss_cases(t, steered)
    t.head("RSS 加 vhost-net：rss=on，vhost=on")
    if in_kernel:
        vhost_cases(t, in_kernel)
    else:
        t.skip("vhost-net 用例", "cannot open /dev/vhost-net: load the vhost_net module and give this user "
                                "read-write access")


def manual_guide() -> None:
    vmtest.guide("看内核里的程序和规则",
                 "bpftool prog show; bpftool map dump id ID（以 root 运行）",
                 "一个 socket_filter 程序 rss_steer；map 的第 0 项指出哪一半规则在用，guest 里执行\n"
                 "ethrss eth0 table 0,1 之后它切换到另一半")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
