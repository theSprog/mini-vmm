"""tests/vmnet.py — 网络 suite 共用的：小互联网、guest 自己的错误计数、上传下载"""

from __future__ import annotations

import shlex
import shutil
import tempfile
from pathlib import Path

from vmtest import TESTS, Guest, Netns, Proc, Suite

BAD_PACKETS = {"InHdrErrors", "InErrs", "InErrors", "InCsumErrors"}


def ready(t: Suite, name: str, *tools: str) -> bool:
    if not Netns.usable():
        t.skip(name, "unprivileged user namespaces are disabled")
        return False
    for tool in tools:
        if not shutil.which(tool):
            t.skip(name, f"{tool} is not installed")
            return False
    return True


def tap(t: Suite, address: str, *, multi_queue: bool = False) -> Netns:
    # 多队列属性在建接口时定下，打开时必须一致（tun_set_iff）。
    ns = Netns(t)
    mq = ["multi_queue"] if multi_queue else []
    ns.run("ip", "tuntap", "add", "dev", "tap0", "mode", "tap", *mq)
    ns.run("ip", "link", "set", "tap0", "up")
    ns.run("ip", "addr", "add", f"{address}/24", "dev", "tap0")
    return ns


def counters(text: str, protocol: str) -> dict[str, int]:
    """Two lines per protocol in /proc/net/snmp and /proc/net/netstat: names, values."""
    names, values = [line.split()[1:] for line in text.splitlines()
                     if line.startswith(protocol + ":")]
    return dict(zip(names, map(int, values), strict=True))


def bad_packets(g: Guest) -> int:
    """What the kernel of the guest dropped as damaged, plus the bad frames that its NICs saw."""
    # /proc/net/snmp 每种协议两行：先是各列的名字，再是各列的值
    lines = [line.split() for line in g.out("cat /proc/net/snmp").splitlines()]
    total = sum(int(value) for names, values in zip(lines[::2], lines[1::2])
                for name, value in zip(names, values) if name in BAD_PACKETS)
    total += sum(int(line.split()[1]) for line in g.out("cat /proc/net/snmp6").splitlines()
                 if line.split()[0].endswith("InHdrErrors"))
    return total + sum(map(int, g.out("cat /sys/class/net/eth*/statistics/rx_errors").split()))


def sha256(g: Guest, command: str) -> str:
    """Of what the command prints in the guest."""
    return g.out(f"set -o pipefail; {command} | sha256sum").split()[0]


def upload(g: Guest, size: int) -> str:
    g.run(f"head -c {size} /dev/urandom > /tmp/up")
    return f"{size} {sha256(g, 'cat /tmp/up')}"


class NetPeer:
    """tests/net_peer.py: serves a random blob over HTTP, takes uploads."""

    def __init__(self, ns: Netns, address: str, blob_mib: int) -> None:
        self.address = address
        self.proc = ns.start("peer", "python3", TESTS / "net_peer.py", "--addr", address,
                             "--blob-mib", blob_mib, "--timeout", 300, "--keep")
        self.uploads = 0
        self.blob_sha256 = self.proc.out.wait(r"^ready .*blob_sha256=(\w+)")[1]

    def download(self, g: Guest) -> str:
        """sha256 of the blob as it arrives in the guest."""
        return sha256(g, f"wget -q -T 10 -O - http://{self.address}:8080/blob")

    def upload(self, g: Guest, size: int) -> tuple[str, str]:
        """Send random bytes from the guest; sha256 here and there, with the size."""
        g.run(f"head -c {size} /dev/urandom > /tmp/up")
        sent = sha256(g, "cat /tmp/up")
        g.run(f"nc {self.address} 9000 < /tmp/up")
        self.uploads += 1
        got = self.proc.out.wait(rf"(?:^upload (.*)\n){{{self.uploads}}}")[1]
        return got, f"bytes={size} sha256={sent}"


class Internet(Netns):
    """The network of tests/internet.sh: a namespace vmm for the VMM, two routers, a host far."""

    FAR = "203.0.113.2"

    def __init__(self, t: Suite) -> None:
        super().__init__(t)
        # 每个网络单独挂载自己的 resolv.conf；改 DNS 时不能影响同一 suite 的其他网络。
        self.work = Path(tempfile.mkdtemp(dir=t.work))
        self.shell("build_internet")

    def shell(self, commands: str) -> str:
        """Run shell commands that may use the functions and addresses of tests/internet.sh."""
        lib, work = (shlex.quote(str(p)) for p in (TESTS, self.work))
        return self.run("bash", "-c", f"source {lib}/lib.sh; source {lib}/internet.sh; WORK={work}; "
                                      f"{commands}")

    def at(self, place: str) -> list[str]:
        """The command line that starts something in one of the namespaces, see Netns.wrap."""
        return [*self.wrap, "ip", "netns", "exec", place]

    def peer(self, place: str, program: str, *args: object) -> Proc:
        """Start one of the servers of tests/ that print ready when their ports are open."""
        p = self.t.start(Path(program).stem, *self.at(place), "python3", TESTS / program, *args)
        p.out.wait("^ready")
        return p


HASH_PORT, BYTES_PORT, ECHO_PORT = 7000, 7001, 7002


class PasstNetwork(Internet):
    """Network and peers for passt, independent of its connection to the VMM."""

    def __init__(self, t: Suite) -> None:
        super().__init__(t)
        # 没有默认路由时 passt 不提供 DHCP。
        self.shell("ip -n vmm route add default via $R1 && start_dns $FAR $FAR")
        self.peer("far", "tcp_peer.py", f"{self.FAR}:{HASH_PORT}=hash",
                  f"{self.FAR}:{BYTES_PORT}=bytes")
        self.peer("far", "udp_peer.py", f"{self.FAR}:{ECHO_PORT}")
        # passt 会切到无特权用户，放 socket 的目录要让它写得进去。
        self.sock = t.work / "passt" / "sock"
        self.sock.parent.mkdir()
        self.sock.parent.chmod(0o777)
