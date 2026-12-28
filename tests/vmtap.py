"""tests/vmtap.py — 每台 guest 独占一个 TAP 和 TCP 对端。

在新 user namespace 里就能建 TAP，不需要 host 的 root 权限。每台 guest 另有自己的网络 namespace，
并发时相同的地址、端口和接口名不会冲突，退出时也不会留下 host 网络配置。
"""

import re

from vmnet import NetPeer, sha256, tap
from vmtest import Case, Guest, Suite

HOST, GUEST = "10.0.2.1", "10.0.2.15"
MAC, NEW_MAC = "52:54:00:ab:cd:ef", "52:54:00:ab:cd:01"
FOREIGN_MAC = "52:54:00:99:99:99"
DRIVER = "/sys/bus/pci/drivers/virtio-pci"
# Linux 驱动接受网卡提供的所有位，另有核心的 INDIRECT_DESC、EVENT_IDX、VERSION_1。多队列再加 MQ。
FEATURES = {0, 1, 2, 5, 7, 8, 11, 12, 15, 16, 17, 18, 23, 28, 29, 32}


def rx_irqs(g: Guest) -> dict[int, int]:
    # 每个接收队列的各 CPU 列相加；驱动重新绑定后 virtio 设备的编号可能变。
    return {int(q): sum(map(int, counts.split())) for counts, q in re.findall(
        r"^ *\d+:((?: +\d+)+) .*virtio\d+-input\.(\d+)$", g.out("cat /proc/interrupts"), re.M)}


class Tap:
    def __init__(self, t: Suite, name: str, device: str = f"virtio-net-pci,mac={MAC}", *,
                 queues: int | None = None, netdev: str = "", blob: int = 16,
                 extra: tuple = (), smp: int = 1) -> None:
        self.queues = queues or 1
        self.ns = tap(t, HOST, multi_queue=self.queues > 1)
        if queues:
            netdev += f",queues={queues}"
        self.g = t.vmm(name, "--netdev", f"tap,id=n0,ifname=tap0{netdev}", "--device", f"{device},netdev=n0",
                       *extra, wrap=self.ns.wrap, mem="512M", smp=smp)
        self.peer = NetPeer(self.ns, HOST, blob)

    def up(self, address: bool = True) -> None:
        self.g.run("ip link set eth0 up")
        if address:
            self.g.run(f"ip addr add {GUEST}/24 dev eth0")
        # STATUS 表示链路一直是 up；等驱动把它反映到 carrier，10 秒只兜底链路没起来。
        self.g.run('until [ "$(cat /sys/class/net/eth0/carrier)" = 1 ]; do sleep 0.1; done', timeout=10)

    def features(self, c: Case) -> None:
        # sysfs 从 bit 0 开始打印。64 位以外只允许补零。
        bits = self.g.out("cat /sys/class/net/eth0/device/features")
        want = FEATURES | ({22} if self.queues > 1 else set())
        c.eq("negotiated features", bits, "".join("1" if i in want else "0" for i in range(max(64, len(bits)))))

    def ping(self, c: Case) -> None:
        c.has(self.g.out(f"ping -c 3 -W 2 {HOST}"), "3 packets transmitted, 3 packets received, 0% packet loss")
        c.match(self.ns.run("ping", "-c", 3, "-W", 2, GUEST), "^3 packets transmitted, 3 received, 0% packet loss")

    def download(self, c: Case, cpu: int | None = None) -> None:
        pin = "" if cpu is None else f"taskset -c {cpu} "
        c.eq("download", sha256(self.g, f"{pin}wget -q -O - http://{HOST}:8080/blob"), self.peer.blob_sha256)

    def upload(self, c: Case, mib: int = 8) -> None:
        got, sent = self.peer.upload(self.g, mib << 20)
        c.eq("upload", got, sent)

    def tap_queues(self, c: Case, active: int) -> None:
        # iproute2 从 tun 读到的 IFLA_TUN_NUM_QUEUES / IFLA_TUN_NUM_DISABLED_QUEUES。
        info = self.ns.run("ip", "-d", "link", "show", "tap0")
        counts, = re.findall(r"numqueues (\d+) numdisabled (\d+)", info)
        c.eq("TAP queues", tuple(map(int, counts)), (active, self.queues - active))

    def rebind(self, c: Case) -> None:
        # 解绑写 status 0，复位后只用第一对；重新绑定后驱动再协商、再发 VQ_PAIRS_SET。
        dev = self.g.out("basename $(readlink -f /sys/class/net/eth0/device/..)")
        self.g.run(f"echo {dev} > {DRIVER}/unbind")
        self.tap_queues(c, 1)
        self.g.run(f"echo {dev} > {DRIVER}/bind")
        c.eq("channels", self.g.out("ethchan eth0"), f"CHANNELS max={self.queues} combined={self.queues}")
        self.up()
        self.tap_queues(c, self.queues)

    def irqs(self) -> list[int]:
        counts = rx_irqs(self.g)
        return [counts[q] for q in range(self.queues)]

    def delta(self, before: list[int]) -> list[int]:
        return [end - start for end, start in zip(self.irqs(), before)]

    def pinned(self, t: Suite) -> None:
        # 驱动按 CPU 设置 XPS，TAP 记住请求来自队列 k，回包也进队列 k。其余队列仍会收到
        # 零星的无关帧，所以要求队列 k 的中断增量超过其余队列之和，而不是要求别的队列为零。
        for k in range(self.queues):
            with t.case(f"绑在 CPU {k} 的下载，回包进接收队列 {k}") as c:
                before = self.irqs()
                self.download(c, k)
                delta = self.delta(before)
                c.true(f"input.{k} must dominate: {delta}", 2 * delta[k] > sum(delta))

    def udp(self, count: int, flows: bool = True) -> None:
        # 每条流一个 socket（源端口不同），发到 guest 上没人监听的端口。单流洪泛调大缓冲以免 sendto 失败。
        self.ns.run("python3", "-I", "-c", f"""import socket
for _ in range({count if flows else 1}):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
        for _ in range({1 if flows else count}):
            s.sendto(b'x' * 18, ('{GUEST}', 9))""")

    def received(self) -> int:
        return int(self.g.out("cat /sys/class/net/eth0/statistics/rx_packets"))

    def filter_round(self, c: Case, mac: str, packets: int) -> int:
        before = self.received()
        if packets:
            self.ns.run("ip", "neigh", "replace", GUEST, "lladdr", FOREIGN_MAC, "dev", "tap0")
            self.udp(packets, flows=self.queues > 1)
        # 同一 TAP 队列内按序交付，ping 的应答说明前面的帧已处理。多队列用连续三次 ping 检查收发。
        self.ns.run("ip", "neigh", "replace", GUEST, "lladdr", mac, "dev", "tap0")
        count = 3 if self.queues > 1 or mac == NEW_MAC else 1
        c.match(self.ns.run("ping", "-c", count, "-W", 2, GUEST),
                f"^{count} packets transmitted, {count} received, 0% packet loss")
        return self.received() - before
