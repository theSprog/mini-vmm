"""tests/usernet.py — 虚拟网关的整机测试：线上抓包、两端的内核计数和测试用的互联网。"""

from __future__ import annotations

import os
import re
import shlex
import subprocess
import time
from pathlib import Path

from tcp_peer import digest
from vmnet import Internet, counters
from vmtest import ROOT, Case, Failed, Guest, Suite

GUEST = "10.0.2.15"
MAC = "52:54:00:ab:cd:ef"
GATEWAY = "10.0.2.2"
DNS = "10.0.2.3"
VMM = "192.0.2.2"
FAR = Internet.FAR
FAR2 = "203.0.113.3"
FAR6 = "2001:db8:3::2"
GATEWAY6 = "fd6d:766d:6d00::2"
DNS6 = "fd6d:766d:6d00::3"
MTU = 1300
BIG = 20 << 20
IMAGE = Path(os.environ.get("ARCH_IMAGE") or ROOT / "arch-image")
ONLINE = "/usr/lib/systemd/systemd-networkd-wait-online --any"


def static_address(g: Guest) -> None:
    g.run(f"ip link set eth0 up && ip addr add {GUEST}/24 dev eth0")
    # e1000 驱动由 watchdog 异步上报链路，ip link set 返回时还没通。
    g.run('until [ "$(cat /sys/class/net/eth0/carrier)" = 1 ]; do usleep 100000; done', timeout=10)


def dump(path: Path, expr: str = "", verbose: bool = True) -> str:
    cmd = ["tcpdump", "-nn", "-e", *(["-vv"] if verbose else []), "-r", path, expr]
    p = subprocess.run(cmd, capture_output=True, timeout=60, encoding="utf-8", errors="replace")
    if p.returncode:
        raise Failed(f"{path.name}: tcpdump {expr}: {p.stderr}")
    return p.stdout + (p.stderr if verbose else "")


def tcp_frames(c: Case, path: Path) -> None:
    # 校验和留给了网卡，这里还没有填上，所以只看段的结构。
    text = dump(path, f"tcp and not src {GUEST}")
    c.eq("tcpdump diagnostics", set(re.findall(r"Flags|bad [a-z]+|truncated|\[!?tcp|unknown-[0-9]+", text)), {"Flags"})


def errors(g: Guest, *protocols: str) -> int:
    # traceroute 的探测没有 UDP socket 认领 ICMP 差错，Icmp.InErrors 也会加一。只算首部和校验和。
    text = g.out("cat /proc/net/snmp")
    fields = {"Ip": ("InHdrErrors",), "Icmp": ("InCsumErrors",),
              "Udp": ("InCsumErrors",), "Tcp": ("InErrs", "InCsumErrors")}
    total = sum(counters(text, p)[key] for p in protocols for key in fields[p])
    if "Ip" in protocols:
        ext = counters(g.out("cat /proc/net/netstat"), "IpExt")
        total += ext["InTruncatedPkts"] + ext["InCsumErrors"]
    return total


def fds(g: Guest) -> list[str]:
    paths = []
    for fd in Path(f"/proc/{g.proc.popen.pid}/fd").iterdir():
        try:
            paths.append(os.readlink(fd))
        except FileNotFoundError:
            continue  # 读目录的同时它关掉了这个 fd
    return paths


def sockets(g: Guest) -> int:
    return sum(path.startswith("socket:") for path in fds(g))


def wait_for(probe, timeout: float, what: str):
    """For states without a notification, such as a counter exposed only by the monitor."""
    end = time.monotonic() + timeout
    while not (result := probe()):
        if time.monotonic() >= end:
            raise Failed(f"timed out waiting for {what}")
        time.sleep(0.05)
    return result


def ipv6_ready(g: Guest) -> None:
    # 有默认路由时，全局地址可能还在做重复地址检测。
    g.run("until ip -6 route | grep -q ^default && ! ip -6 addr show dev eth0 | grep -q ' tentative'; "
          "do usleep 100000; done", timeout=20)


def udp_error(c: Case, g: Guest, args: str) -> str:
    r = g.run(f"udpping {args}", check=False)
    c.eq(f"udpping {args} exit code", r.rc, 1)
    return r.out.strip()


def hops(g: Guest, command: str) -> list[str]:
    return re.findall(r"^ *\d+\s+(\S+)", g.out(command), re.M)


def parallel_downloads(c: Case, g: Guest, address: str, port: int, sizes: list[int]) -> None:
    # testagent 的并行命令数有上限。由一个 shell 同时启动全部连接，每个结果单独收，不让短读互相抵消。
    out = g.out(f'''set -o pipefail
        for n in {' '.join(map(str, sizes))}; do
            (echo "$n" | nc {address} {port} | sha256sum > /tmp/down.$n) &
            jobs="$jobs $!"
        done
        for p in $jobs; do wait "$p" || exit 1; done
        for n in {' '.join(map(str, sizes))}; do cat /tmp/down.$n || exit 1; done''')
    c.eq("digests", out.splitlines(), [f"{digest(n)}  -" for n in sizes])


def connect_errors(c: Case, g: Guest, net: Internet, targets: list[str]) -> None:
    # 最后一个目标吞掉所有包，只能靠 nc 的时限；其余的应当自己报错。
    for host in targets:
        args = ["nc", "-vv", "-w", "2" if host == targets[-1] else "30", host, "9"]
        direct = g.t.start("direct", *net.at("vmm"), "busybox", *args)
        r = g.run(shlex.join(args), check=False)
        c.eq(host, (r.rc, direct.wait()), (1, 1))
        c.eq(host, r.err, direct.err.text)
        error = rf"^nc: {re.escape(host)} "
        if host == targets[0]:
            error += ".*: Connection refused"
        if host == targets[-1]:
            error += ".*timed out"
        c.match(r.err, error)


def distro(t: Suite, net: Internet, props: str = "", nic: str = "e1000", ipv6: bool = False) -> Guest | None:
    if not (IMAGE / "repo/mvmm.db").is_file():
        t.skip("Arch guest 用例", "missing local repository: run tools/build_arch_image.sh or set ARCH_IMAGE")
        return None
    www = net.work / "www"
    www.mkdir()
    (www / "repo").symlink_to((IMAGE / "repo").resolve())
    net.shell('start_dns $FAR $FAR --local=/six.test/ --address=/six.test/$FAR6 && start_http "$WORK/www" >/dev/null')
    if ipv6:
        net.shell('start_http "$WORK/www" $FAR6 >/dev/null')
    return t.arch("arch", "--netdev", f"user,id=n0{props}", "--device", f"{nic},netdev=n0", wrap=net.at("vmm"))


def online(g: Guest, ipv6: bool = False) -> str:
    g.run(f"{ONLINE} -4 --timeout=60")
    if ipv6:
        # 默认只等链路本地地址；routable 才会等全局地址的重复地址检测结束。
        g.run(f"{ONLINE} -6 -o routable --timeout=60")
    return g.out("ls /sys/class/net | grep ^en")


def install(g: Guest, package: str, host: str = "far.test") -> None:
    g.run(f"""cat >/tmp/local.conf <<'EOF'
[options]
Architecture = auto
SigLevel = Required DatabaseOptional
[mvmm]
Server = http://{host}:8080/repo
EOF
pacman --config /tmp/local.conf -Syu --noconfirm {package}""")


def poweroff(c: Case, g: Guest) -> None:
    g.start("systemctl poweroff")
    c.eq("exit code", g.wait_exit(), 0)
