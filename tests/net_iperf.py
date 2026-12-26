#!/usr/bin/env python3
"""Compare NICs under the same iperf3 loads: exits per unit of traffic and throughput.

For every NIC a guest boots from a fresh copy of the Arch image (root behind
ahci) with the NIC under test on a TAP. The whole run happens inside a new user
+ net namespace (`unshare -rn`), where the TAP is 10.0.2.1 and an iperf3 server
listens on it; the guest takes 10.0.2.15. `info exit-stats` is read through the
monitor right before and right after every load, and the differences are
divided by the load's units: MiB of payload for TCP, datagrams received for UDP.
"""

# 为什么 TCP 按 MiB 而不按帧归一：guest 和 TAP 的包计数都按 skb 数，virtio-net
# 走 TSO/GSO 时一个 64 KiB 的大帧只算一个包，e1000 的 TSO 在设备模型里切成
# MTU 大小的帧，两边的“帧”不是同一个东西；payload 字节数两边相同。UDP 小包
# 不分段，一个报文就是一帧，按 iperf3 接收端数到的报文数归一。
# 为什么 guest 不用 DHCP：只为了少依赖 host 上的 dnsmasq；guest 停掉
# systemd-networkd 之后手工配静态地址，它不会再改这块网卡。
# 为什么快照不用 --exit-stats：它从启动累积到退出，启动和关机的差异会混进来；
# 同一次启动里前后各取一次快照没有这个问题。

import argparse
import itertools
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from enum import IntEnum
from pathlib import Path
from typing import NoReturn

import vmm_counters


class Exit(IntEnum):
    OK = 0
    FAIL = 1
    USAGE = 2


ROOT = Path(__file__).resolve().parent.parent
HOST_IP = "10.0.2.1"
GUEST_IP = "10.0.2.15"
IN_NETNS = "NET_IPERF_IN_NETNS"
# 设备自己在 exit 统计里的名字前缀：数它的 MMIO 访问里有多少落到用户态
DEVICE_PREFIX = {"e1000": "e1000.", "virtio-net-pci": "virtio-net-pci."}
# 负载名 -> (iperf3 参数, 单位)。tx 是 guest 发、host 收，rx 反过来（-R）
# 用 -t 定时长而不用 -n 定字节数：-n 模式下接收端报告的时长按统计间隔取整，
# 算出的速率不准，反向的 UDP 还会等不到结束信号
LOADS = {
    "tcp-tx": ("", "MiB"),
    "tcp-rx": ("-R", "MiB"),
    "udp64-tx": ("-u -b 0 -l 64", "datagram"),
    "udp64-rx": ("-u -b 0 -l 64 -R", "datagram"),
}


def die(msg: str, code: Exit = Exit.FAIL) -> NoReturn:
    print(f"net_iperf.py: {msg}", file=sys.stderr)
    sys.exit(code)


def parse_args(argv: list[str]) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        prog="tests/net_iperf.py", description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""EXAMPLE
  # e1000 against virtio-net, all four loads
  $ tests/net_iperf.py
  # one NIC, TCP only, longer runs
  $ tests/net_iperf.py --devices virtio-net-pci --loads tcp-tx,tcp-rx --seconds 30
  # the same binary with an extra VMM option, e.g. to switch a feature off
  $ tests/net_iperf.py --vmm-arg=--some-switch --vmm-arg=off
  # virtio-net with and without the in-kernel fast paths, in one run
  $ tests/net_iperf.py --devices virtio-net-pci \\
        --dev-props ioeventfd=on,irqfd=on --dev-props ioeventfd=off,irqfd=off
  # automatic steering against RSS (build/rss-load needs CAP_BPF)
  $ build/rss-load sh -c 'tests/net_iperf.py --devices virtio-net-pci --smp 4 --parallel 4 \\
        --loads tcp-rx --netdev-props queues=4,vhost=on,rss-fds=$RSS_FDS \\
        --dev-props "" --dev-props rss=on'
  # the user-space backend against vhost-net, one and four queue pairs
  $ tests/net_iperf.py --devices virtio-net-pci --smp 4 --parallel 4 \\
        --netdev-props vhost=off --netdev-props vhost=on \\
        --netdev-props queues=4,vhost=off --netdev-props queues=4,vhost=on
  # four queue pairs on the main loop, on one and on two threads of their own
  $ tests/net_iperf.py --devices virtio-net-pci --smp 4 --parallel 4 --netdev-props queues=4 \\
        --iothreads 2 --dev-props '' --dev-props iothreads=io0 --dev-props iothreads=io0:io1
  # align the columns
  $ tests/net_iperf.py | column -t -s $'\\t'

NOTE
  * Needs /dev/kvm, unprivileged user namespaces, iperf3 and ip on the host,
    build/vmm (or --vmm) and the image of tools/build_arch_image.sh in
    arch-image/ (or $ARCH_IMAGE); the image is copied, never written.
  * Output is one tab-separated header line and one line per measurement.
    units is MiB of payload for tcp-*, datagrams received for udp64-*.
""" + vmm_counters.HELP + """
    The first four are per unit. Mbit/s is iperf3's receiver rate, lost% the UDP
    datagrams the receiver missed.
  * Numbers depend on the host and its load; compare rows of one run only.
  * The device column is the NIC followed by its --dev-props and
    --netdev-props, if any. With --parallel the rates are the sum of all streams.
  * One boot per combination of NIC, --dev-props and --netdev-props; the root
    disk is copied into build/, which needs room for one copy of the image at
    a time.""")
    p.add_argument("--devices", default="e1000,virtio-net-pci", metavar="LIST",
                   help="NICs to compare (default: %(default)s)")
    p.add_argument("--loads", default=",".join(LOADS), metavar="LIST",
                   help="loads to run (default: %(default)s)")
    p.add_argument("--seconds", type=int, default=10,
                   help="duration of each load (default: %(default)s)")
    p.add_argument("--smp", type=int, default=2, help="guest vCPUs (default: %(default)s)")
    p.add_argument("--vmm", type=Path, default=ROOT / "build" / "vmm",
                   help="VMM binary (default: build/vmm)")
    p.add_argument("--vmm-arg", action="append", default=[], metavar="ARG",
                   help="extra VMM argument, repeatable, added before the kernel image")
    p.add_argument("--dev-props", action="append", default=[], metavar="PROPS",
                   help="properties appended to the NIC's --device option (e.g. "
                        "ioeventfd=off,irqfd=off); repeat to compare several sets in one run")
    p.add_argument("--netdev-props", action="append", default=[], metavar="PROPS",
                   help="properties appended to the --netdev option (e.g. vhost=on or "
                        "queues=4,vhost=on); repeat to compare several backends in one run")
    p.add_argument("--parallel", type=int, default=1, metavar="N",
                   help="iperf3 streams per load (default: 1)")
    p.add_argument("--iothreads", type=int, default=0, metavar="N",
                   help="create N I/O threads io0, io1, ... that --dev-props can name with "
                        "iothreads=io0:io1 (default: none)")
    p.add_argument("--keep", metavar="DIR", type=Path, help="save the guest output to DIR")
    a = p.parse_args(argv)
    for d in a.devices.split(","):
        if d not in DEVICE_PREFIX:
            p.error(f"unknown device '{d}' (known: {', '.join(DEVICE_PREFIX)})")
    for ld in a.loads.split(","):
        if ld not in LOADS:
            p.error(f"unknown load '{ld}' (known: {', '.join(LOADS)})")
    if a.seconds < 1 or a.smp < 1 or a.parallel < 1 or a.iothreads < 0:
        p.error("--seconds, --smp and --parallel must be positive, --iothreads not negative")
    return a


def guest_steps(a: argparse.Namespace, sock: Path) -> list[str]:
    snap = vmm_counters.command(sock)
    # 只有一块网卡；udev 加载驱动（virtio_net 是模块）之后它才出现。链路 up 由
    # e1000 驱动的 watchdog 异步上报，按 carrier 本身等，上限 10 秒
    steps = ["--cmd", "systemctl stop systemd-networkd.socket systemd-networkd; udevadm settle",
             "--cmd", f"I=$(ls /sys/class/net | grep -vx lo | head -1); ip link set $I up; "
                      f"ip addr add {GUEST_IP}/24 dev $I",
             "--cmd", "for i in $(seq 100); do [ \"$(cat /sys/class/net/$I/carrier)\" = 1 ] && break; "
                      "sleep 0.1; done",
             "--cmd", "echo IFACE-$I-$(basename $(readlink /sys/class/net/$I/device/driver))"
                      "-$(cat /sys/class/net/$I/carrier)",
             "--cmd", f"ping -c 1 -W 2 {HOST_IP} >/dev/null; echo PING-RC-$?"]
    for name in a.loads.split(","):
        steps += ["--host", snap, "--cmd",
                  f"iperf3 -c {HOST_IP} -f m -t {a.seconds} -P {a.parallel} {LOADS[name][0]} | "
                  f"grep receiver | tail -n 1 | sed 's/^/IPERF;{name};/'",
                  "--host", snap]
    return steps


def boot(a: argparse.Namespace, image: Path, dev: str, props: str, net_props: str,
         work: Path) -> str:
    root, sock = work / "root.img", work / "mon.sock"
    subprocess.run(["cp", "--sparse=always", image / "disk.img", root], check=True)
    uuid = subprocess.run(["blkid", "-p", "-o", "value", "-s", "UUID", root],
                          check=True, text=True, stdout=subprocess.PIPE).stdout.strip()
    cmd = [sys.executable, str(ROOT / "tests" / "guest_shell.py"), "--timeout", "900",
           "--inherit-fds", "--login", "root", *guest_steps(a, sock), "--stop", "exec systemctl poweroff", "--",
           str(a.vmm), "--mode", "linux", "--smp", str(a.smp), "--mem", "2G",
           *(x for i in range(a.iothreads) for x in ("--iothread", f"id=io{i}")),
           "--drive", f"id=d0,file={root}", "--device", "ahci,drive=d0",
           "--netdev", device_opt("tap,id=n0,ifname=tap0", net_props),
           "--device", device_opt(dev, "netdev=n0", props),
           "--monitor", str(sock), "--initrd", str(image / "initramfs-linux.img"),
           "--append", f"root=UUID={uuid} rw", *a.vmm_arg, str(image / "vmlinuz-linux")]
    # 留着继承来的描述符：rss-fds= 说的就是它们
    r = subprocess.run(cmd, text=True, errors="replace", close_fds=False, stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if a.keep:
        a.keep.mkdir(parents=True, exist_ok=True)
        (a.keep / f"{label(dev, props, net_props)}.out").write_text(r.stdout)
    dev = label(dev, props, net_props)
    if r.returncode != 0:
        print("\n".join(r.stdout.splitlines()[-30:]), file=sys.stderr)
        die(f"{dev}: the guest run failed with exit code {r.returncode}")
    out = r.stdout.replace("\r", "")
    if not re.search(rf"^IFACE-\w+-\S+-1$", out, re.M) or "PING-RC-0" not in out:
        die(f"{dev}: the guest NIC did not come up (see --keep)")
    return out


def device_opt(*parts: str) -> str:
    return ",".join(x for x in parts if x)


def label(dev: str, props: str, net_props: str) -> str:
    """The device column: the device type and the properties under test."""
    return device_opt(dev, props, net_props)


def iperf_result(dev: str, name: str, line: str) -> tuple[float, float, str]:
    """(units, Mbit/s, lost%) from iperf3's receiver summary line."""
    # -f m 只固定速率的单位（Mbits/sec）；传输量仍按大小自动选 KBytes/MBytes/GBytes，
    # 且按 1024 进位，所以按前缀换算成 MiB
    m = re.search(r"([\d.]+) ([KMG])Bytes +([\d.]+) Mbits/sec", line)
    if not m:
        die(f"{dev}: no transfer and rate in the iperf3 result of {name}: {line!r}")
    rate = float(m.group(3))
    if LOADS[name][1] == "MiB":
        mib = float(m.group(1)) * {"K": 1 / 1024, "M": 1, "G": 1024}[m.group(2)]
        return mib, rate, "-"
    lost = re.search(r"(\d+)/(\d+) \(([\d.e+-]+)%\)", line)
    if not lost:
        die(f"{dev}: no datagram counts in the iperf3 result of {name}: {line!r}")
    received = int(lost.group(2)) - int(lost.group(1))
    if received < 1:
        die(f"{dev}: {name} received no datagram")
    return float(received), rate, lost.group(3)


def report(a: argparse.Namespace, dev: str, props: str, net_props: str, out: str) -> None:
    names = a.loads.split(",")
    snaps = vmm_counters.parse(out, DEVICE_PREFIX[dev])
    dev = label(dev, props, net_props)
    lines = dict(re.findall(r"^IPERF;([^;\n]+);(.*)$", out, re.M))
    if len(snaps) != 2 * len(names) or set(lines) != set(names):
        die(f"{dev}: {len(snaps)} snapshots and {len(lines)} iperf3 results "
            f"for {len(names)} loads (see --keep)")
    for i, name in enumerate(names):
        units, mbits, lost = iperf_result(dev, name, lines[name])
        d = vmm_counters.delta(snaps[2 * i], snaps[2 * i + 1], units)
        print("\t".join([dev, name, LOADS[name][1], f"{units:.0f}", *d, f"{mbits:.1f}", lost]),
              flush=True)


def wait_listening(port: int, server: subprocess.Popen) -> None:
    # iperf3 就绪时不打印固定的一行，直接看端口是否在监听；上限只兜底它起不来
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if server.poll() is not None:
            die(f"iperf3 server exited with code {server.returncode}")
        ss = subprocess.run(["ss", "-Hltn", f"sport = :{port}"], text=True,
                            stdout=subprocess.PIPE, check=True).stdout
        if ss.strip():
            return
        time.sleep(0.1)
    die(f"iperf3 server is not listening on port {port}")


def make_tap(net_props: str) -> None:
    """Replace tap0 with one that fits the netdev properties."""
    # 单队列和多队列的打开方式必须和接口一致（tun_set_iff），所以按 queues= 重建。
    # iperf3 服务端监听的地址消失再出现，已经在监听的 socket 不受影响
    m = re.search(r"\bqueues=(\d+)", net_props)
    mq = ["multi_queue"] if m and int(m.group(1)) > 1 else []
    subprocess.run(["ip", "link", "del", "tap0"], stderr=subprocess.DEVNULL, check=False)
    for cmd in (["ip", "tuntap", "add", "dev", "tap0", "mode", "tap", *mq],
                ["ip", "link", "set", "tap0", "up"], ["ip", "addr", "add", f"{HOST_IP}/24", "dev", "tap0"]):
        subprocess.run(cmd, check=True)


def run_in_netns(a: argparse.Namespace, image: Path) -> int:
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    make_tap("")
    server = subprocess.Popen(["iperf3", "--server", "--bind", HOST_IP],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait_listening(5201, server)
        print("\t".join(["device", "load", "unit", "units", *vmm_counters.COLUMNS, "Mbit/s", "lost%"]),
              flush=True)
        for dev in a.devices.split(","):
            # 根盘副本放在 build/ 下：/tmp 常是 tmpfs，放不下整个镜像
            for props, net_props in itertools.product(a.dev_props or [""], a.netdev_props or [""]):
                make_tap(net_props)
                with tempfile.TemporaryDirectory(prefix="net_iperf.", dir=ROOT / "build") as work:
                    report(a, dev, props, net_props,
                           boot(a, image, dev, props, net_props, Path(work)))
    finally:
        server.terminate()
        server.wait()
    return Exit.OK


def main(argv: list[str]) -> int:
    a = parse_args(argv)
    image = Path(os.environ.get("ARCH_IMAGE", ROOT / "arch-image"))
    if not (image / "disk.img").is_file():
        die(f"{image}/disk.img not found; run tools/build_arch_image.sh or set ARCH_IMAGE")
    if not os.access(a.vmm, os.X_OK):
        die(f"{a.vmm} not found; run make")
    for tool in ("blkid", "cp", "ip", "ss", "iperf3", "unshare"):
        if not shutil.which(tool):
            die(f"{tool} not found on this host")
    if os.environ.get(IN_NETNS) == "1":
        return run_in_netns(a, image)
    # 在新的 user + net namespace 里把自己再执行一次：TAP 和 iperf3 服务端都在
    # 里面，随进程退出消失，不碰 host 的网络配置
    os.environ[IN_NETNS] = "1"
    r = subprocess.run(["unshare", "-rn", sys.executable, __file__, *argv], stdin=subprocess.DEVNULL,
                       close_fds=False)
    return r.returncode


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except KeyboardInterrupt:
        die("interrupted")
