#!/usr/bin/env python3
# tests/e2e/af-xdp.py — --netdev af-xdp：没有特权的 VMM 在一个网卡队列上直接收发，和 host 协议栈通信，接口停用、恢复、删除
#
#   没有 XDP 网卡也能跑：用一对 veth 代替，VMM 占着 vx0，网线另一头 vx1 归 host 的协议栈。
#
#     guest eth0 ── VMM ── AF_XDP socket ── vx0 ═══ vx1 ── host 的 TCP/IP
#
# 判据：两个方向传输的内容用 sha256 核对，guest 内核自己的错误计数为 0；VMM 的权限从 /proc/PID/status
# 读，不看它自己怎么说。帧的边界、块的归属、满和空由单元测试 xsk_test 和 netdev_af_xdp_test 验证。
#
# 装载 XDP 程序要在最初的 user namespace 里有 CAP_BPF 和 CAP_NET_ADMIN，所以先经
# tools/setup_privileges.sh 装的 minivmm-xdp-load 装好，再进入 namespace，在那里挂到 vx0 上。

import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmnet import NetPeer, bad_packets
from vmtest import ROOT, Case, Netns, Suite

XDP_LOAD = str(ROOT / "build" / "xdp-load")
XDP_PRIVILEGED = "/usr/local/libexec/minivmm-xdp-load"
HOST_IP, GUEST_IP = "10.0.2.1", "10.0.2.15"
UPLOAD = 16 << 20

# veth 两头之间不补全校验和，XDP 看到的就是没算完的。这是 ethtool -K vx1 tx off
TX_CSUM_OFF = """import array, fcntl, socket, struct, sys
value = array.array("I", [0x17, 0])         # ETHTOOL_STXCSUM
ifr = struct.pack("16sP", sys.argv[1].encode(), value.buffer_info()[0])
fcntl.ioctl(socket.socket(), 0x8946, ifr)   # SIOCETHTOOL"""


class Machine:
    """A guest on one end of a veth pair, the network stack of the host on the other."""

    def __init__(self, t: Suite, nic: str, mtu: int) -> None:
        self.mtu = mtu
        self.ns = Netns(t)
        self.ns.run("ip", "link", "add", "vx0", "mtu", mtu, "type", "veth", "peer", "name", "vx1", "mtu", mtu)
        self.ns.run("python3", "-I", "-c", TX_CSUM_OFF, "vx1")
        self.ns.run("sh", "-ec", f"ip addr add {HOST_IP}/24 dev vx1; ip link set vx1 up; ip link set vx0 up")
        self.peer = NetPeer(self.ns, HOST_IP, 16)
        self.guest = t.vmm(nic, "--netdev", "af-xdp,id=n0,ifname=vx0,fds={XSK_FDS}", "--device", f"{nic},netdev=n0",
                           smp=2, wrap=[XDP_PRIVILEGED, "prog", *self.ns.wrap, XDP_LOAD, "attach", "vx0", "setpriv",
                                        "--bounding-set=-all", "--inh-caps=-all", "--ambient-caps=-all"])

    def up(self) -> None:
        self.guest.run(f"ip link set eth0 mtu {self.mtu} up; ip addr add {GUEST_IP}/24 dev eth0")

    def check_download(self, c: Case) -> None:
        c.eq("sha256 of the download", self.peer.download(self.guest), self.peer.blob_sha256)

    def check_upload(self, c: Case) -> None:
        got, sent = self.peer.upload(self.guest, UPLOAD)
        c.eq("upload", got, sent)
        c.eq("damaged packets", bad_packets(self.guest), 0)


def virtio_cases(t: Suite, m: Machine) -> None:
    g = m.guest
    with t.case("VMM 没有任何权限，经 virtio-net 两个方向的内容都对，guest 不用卸载") as c:
        bits = g.out("cat /sys/class/net/eth0/device/features")
        c.eq("checksum and segmentation offloads", bits[0:2] + bits[7:15], "0" * 10)
        c.match(Path(f"/proc/{g.proc.popen.pid}/status").read_text(), "^CapPrm:\t0+$")
        c.has(g.log, "AF_XDP on queue 0 of vx0")
        m.up()
        m.check_download(c)
        m.check_upload(c)

    with t.case("接口停用时帧被丢掉，恢复后接着用") as c:
        m.ns.run("ip", "link", "set", "vx0", "down")
        c.has(g.run(f"ping -c 2 -W 1 {HOST_IP}", check=False).out, "2 packets transmitted, 0 packets received")
        c.has(g.log, "the interface vx0 is down, frames are dropped until it is up")
        m.ns.run("ip", "link", "set", "vx0", "up")
        m.check_download(c)
        c.has(g.log, "the interface vx0 is up")

    with t.case("解绑（设备复位）再绑定之后继续收发") as c:
        g.run("""D=$(basename $(readlink -f /sys/class/net/eth0/device/..)); cd /sys/bus/pci/drivers/virtio-pci
            echo $D > unbind && echo $D > bind""")
        m.up()
        m.check_download(c)

    with t.case("接口被删除：VMM 报告原因，guest 继续运行，发送不会卡住") as c:
        m.ns.run("ip", "link", "del", "vx0")
        # 每一帧都有去处，发送队列不会停住。停住的话，guest 最多数到队列长度那么多帧；队列里最后几帧
        # 驱动可能还没有来得及数
        taken = "cat /sys/class/net/eth0/statistics/tx_packets"
        before = int(g.out(taken))
        g.run(f"ping -c 600 -i 0.001 -W 1 {HOST_IP}", check=False)
        c.true("the device takes no more frames", int(g.out(taken)) - before >= 500)
        c.has(g.log, "the interface vx0 is gone, frames are dropped from now on")
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.console, "NETDEV WATCHDOG")
        c.lacks(g.log, "refused")


def e1000_cases(t: Suite, m: Machine) -> None:
    g = m.guest
    with t.case("同一个后端接 e1000，MTU 3000：一帧占一个 4096 字节的块，两个方向的内容都对") as c:
        m.up()
        c.has(g.log, "chunks of 4096 bytes")
        c.has(g.out(f"ping -c 5 -i 0.05 -s 2900 {HOST_IP}"), "5 packets transmitted, 5 packets received")
        m.check_download(c)
        m.check_upload(c)
        c.eq("exit code", g.poweroff(), 0)


def auto_tests(t: Suite) -> None:
    ready = t.setup()
    if not ready:
        return
    with t.case("fds= 不是 xdp-load 给的两个文件时说明从哪里来") as c:
        p = t.start("vmm", ready.vmm, "--netdev", "af-xdp,id=n0,ifname=lo,fds=7", "--device",
                    "virtio-net-pci,netdev=n0", "--initrd", ready.initrd, ready.vmlinux)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "fds= needs two file numbers, SOCKET:MAP, from build/xdp-load")
    if not Netns.usable():
        t.skip("guest 用例", "unprivileged user namespaces are disabled")
        return
    if subprocess.run([XDP_PRIVILEGED, "prog", "true"], capture_output=True).returncode:
        t.skip("guest 用例", "cannot load an XDP program: run tools/setup_privileges.sh as root once")
        return
    virtio, e1000 = Machine(t, "virtio-net-pci", 1500), Machine(t, "e1000", 3000)
    virtio_cases(t, virtio)
    e1000_cases(t, e1000)


def manual_guide() -> None:
    vmtest.guide("和 TAP 比较吞吐、系统调用和复制的次数",
                 f"python3 {vmtest.TESTS}/net_compare.py --backends tap,af-xdp --offload off --mtu 1500",
                 "机器上不能有别的负载，否则数字没有意义")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
