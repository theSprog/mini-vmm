#!/usr/bin/env python3
"""Compare ways to connect a guest to TCP servers on the host: throughput, CPU and exits.

The same guest (guest-kernel/, the BusyBox initramfs plus iperf3 of this host)
boots once per configuration and talks to an iperf3 server of the host at
10.0.2.2. Everything runs inside a new user + net namespace, the network of the
host is not touched.

  user          this VMM, --netdev user: the TCP stack inside the process
  tap           this VMM, --netdev tap: the TCP stack of the host kernel
  tap-vhost     the same with the data path in the kernel (vhost=on)
  af-xdp        this VMM on a queue of a veth, --netdev af-xdp: the TCP stack of the
                host kernel is at the other end
  passt         this VMM and the separate process passt, --netdev stream
  passt-vu      the same, passt works on the virtqueues, --netdev vhost-user
  qemu-slirp    QEMU, -netdev user: libslirp inside the process
  qemu-tap      QEMU, -netdev tap
  qemu-passt    QEMU and passt, connected by a socket
  qemu-passt-vu the same, passt works on the virtqueues (vhost-user)
"""

# 为什么 guest 是 initramfs 而不是发行版：启动只要一两秒，两种 VMM 用同一个内核、同一套程序，剩下的
# 差别就只有网络。
# 为什么连 10.0.2.2：它在每一种方式里都通到 host 自己，TAP 的地址也取它，于是外面那一段总是 host 的
# 环回网络，不受物理网卡限制。
# CPU 时间取自 /proc/PID/stat，分成 guest（vCPU 在 guest 里的）、user 和 sys。host 内核处理一个包的
# 时间算在触发它的系统调用头上，所以 iperf3 服务端的也要列出来，否则换一种方式只是把活推给了它也
# 看不出来。

import argparse
import array
import fcntl
import itertools
import json
import os
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from enum import IntEnum
from pathlib import Path
from typing import NoReturn

import machine_slots


class Exit(IntEnum):
    OK = 0
    FAIL = 1
    USAGE = 2


ROOT = Path(__file__).resolve().parent.parent
HOST_IP = "10.0.2.2"
GUEST_IP = "10.0.2.15"
IN_NETNS = "NET_COMPARE_IN_NETNS"
# 装载 XDP 程序的权限只在最初的 user namespace 里有效，由 tools/setup_privileges.sh 装的副本代办
XDP_PRIVILEGED = "/usr/local/libexec/minivmm-xdp-load"
# 挂上程序之后才知道 fd 的号码，把参数里的 XSK_FDS 换成它再执行
WITH_XSK_FDS = ("import os, sys; a = [x.replace('XSK_FDS', os.environ['XSK_FDS']) for x in sys.argv[1:]]; "
                "os.execvp(a[0], a)")
LOADS = {"tx": "", "rx": "-R"}      # guest 发，guest 收
# guest 一侧的开关，名字见 net_device features 的字符串表
FEATURES = ("tx-checksum-ip-generic", "tx-tcp-segmentation", "tx-tcp6-segmentation",
            "rx-gro-hw", "rx-checksum")
COLUMNS = ("backend", "offload", "mtu", "load", "Mbit/s", "guest", "vmm-user", "vmm-sys", "helper",
           "server", "total", "exits/MiB")


@dataclass
class Backend:
    vmm: str                # "mini" 或 "qemu"
    args: list[str]
    wire: str = ""          # 归 host 协议栈的接口：tap0，或者 veth 的另一头 vx1
    helper: list[str] | None = None
    mtu: int = 1500


def backends(work: Path) -> dict[str, Backend]:
    sock = work / "passt.sock"
    passt = ["passt", "-f", "-q", "-s", str(sock), "-a", GUEST_IP, "-n", "24", "-g", HOST_IP, "-4",
             "-i", "outside"]
    stream = f"stream,id=n0,server=off,addr.type=unix,addr.path={sock}"
    # 去掉 legacy 接口，和这个 VMM 一样只有 modern
    nic = "virtio-net-pci,netdev=n0,disable-legacy=on"
    ram = ["-object", "memory-backend-memfd,id=ram,size=1G,share=on", "-machine", "memory-backend=ram"]
    return {
        "user": Backend("mini", ["--netdev", "user,id=n0"]),
        "tap": Backend("mini", ["--netdev", "tap,id=n0,ifname=tap0"], wire="tap0"),
        "af-xdp": Backend("mini", ["--netdev", "af-xdp,id=n0,ifname=vx0,fds=XSK_FDS"], wire="vx1"),
        "tap-vhost": Backend("mini", ["--netdev", "tap,id=n0,ifname=tap0,vhost=on"], wire="tap0"),
        "passt": Backend("mini", ["--netdev", stream], helper=passt, mtu=65520),
        "passt-vu": Backend("mini", ["--mem-backend", "memfd", "--netdev", f"vhost-user,id=n0,path={sock}"],
                            helper=[*passt, "--vhost-user"], mtu=65520),
        "qemu-slirp": Backend("qemu", ["-netdev", "user,id=n0", "-device", nic]),
        "qemu-tap": Backend("qemu", ["-netdev", "tap,id=n0,ifname=tap0,script=no,downscript=no",
                                     "-device", nic], wire="tap0"),
        # passt 经 DHCP 建议 guest 用这个 MTU，不靠分段卸载也能一次传很多
        "qemu-passt": Backend("qemu", ["-netdev", stream,
                                       "-device", nic], helper=passt, mtu=65520),
        "qemu-passt-vu": Backend("qemu", [*ram, "-chardev", f"socket,id=c0,path={sock}",
                                          "-netdev", "vhost-user,id=n0,chardev=c0", "-device", nic],
                                 helper=[*passt, "--vhost-user"], mtu=65520),
    }


def die(msg: str, code: Exit = Exit.FAIL) -> NoReturn:
    print(f"net_compare.py: {msg}", file=sys.stderr)
    sys.exit(code)


def parse_args(argv: list[str]) -> argparse.Namespace:
    names = list(backends(Path("/")))
    p = argparse.ArgumentParser(
        prog="tests/net_compare.py", description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""EXAMPLE
  # everything, with the offloads of the guest's NIC on and off
  $ tests/net_compare.py | column -t -s $'\\t'
  # one backend, longer runs, a standard MTU as well
  $ tests/net_compare.py --backends qemu-passt --mtu 0 --mtu 1500 --seconds 20

NOTE
  * Needs /dev/kvm, unprivileged user namespaces, iperf3 and ip; QEMU, libslirp and
    passt only for the backends named after them, af-xdp needs tools/setup_privileges.sh.
    Build first: make all, guest-kernel/.
  * Output is one tab-separated header line and one line per load. tx is guest to
    host. guest to total are milliseconds of host CPU time per GiB of payload: the
    vCPUs inside the guest, the rest of the VMM in user space and in the kernel, the
    helper process (passt), the iperf3 server, and their sum. exits/MiB counts every
    VM exit.
  * --syscalls prints one more line per load, '# syscalls' and the system calls of all
    threads of the VMM per 1000 frames on the wire, both directions counted. strace
    slows them down, so the other columns of such a run mean nothing.
  * Numbers depend on the host and its load; compare rows of one run only.""")
    p.add_argument("--backends", default=",".join(names), metavar="LIST",
                   help="default: %(default)s")
    p.add_argument("--loads", default=",".join(LOADS), metavar="LIST", help="default: %(default)s")
    p.add_argument("--offload", default="on,off", metavar="LIST",
                   help="whether the guest uses the checksum and segmentation offloads of its NIC "
                        "(default: %(default)s)")
    p.add_argument("--mtu", type=int, action="append", metavar="N",
                   help="MTU of the guest, repeatable; 0 (the default) is what the backend is made for")
    p.add_argument("--seconds", type=int, default=5, help="duration of a load (default: %(default)s)")
    p.add_argument("--parallel", type=int, default=1, metavar="N", help="connections (default: 1)")
    p.add_argument("--smp", type=int, default=2, help="guest vCPUs (default: %(default)s)")
    p.add_argument("--syscalls", action="store_true",
                   help="count system calls with strace; only backends with an interface: tap, af-xdp")
    p.add_argument("--vmm", type=Path, default=ROOT / "build" / "vmm", help="default: build/vmm")
    p.add_argument("--keep", metavar="DIR", type=Path, help="save the output of the guests to DIR")
    a = p.parse_args(argv)
    for option, known in (("backends", names), ("loads", LOADS), ("offload", ("on", "off"))):
        given = getattr(a, option).split(",")
        for x in given:
            if x not in known:
                p.error(f"--{option}: unknown '{x}' (known: {', '.join(known)})")
        setattr(a, option, given)
    if a.syscalls and any(not backends(Path("/"))[n].wire for n in a.backends):
        p.error("--syscalls counts frames on an interface, choose from tap, tap-vhost, af-xdp, qemu-tap")
    if a.seconds < 1 or a.parallel < 1 or a.smp < 1:
        p.error("--seconds, --parallel and --smp must be positive")
    a.mtu = a.mtu or [0]
    return a


# ----------------------------------------------------------------------
# 快照：guest_shell.py --host 在负载前后各执行一次 "net_compare.py snapshot"
# ----------------------------------------------------------------------
def cpu_ms(pid: str) -> dict[str, float]:
    # 第二个字段是带括号的名字，里面可以有空格；数字从它后面开始，state 是第 3 个
    f = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    user, system, guest = (int(f[i - 3]) for i in (14, 15, 43))
    tick = 1000 / os.sysconf("SC_CLK_TCK")
    return {"guest": guest * tick, "user": (user - guest) * tick, "sys": system * tick}


def mini_exits(path: str) -> int:
    out = subprocess.run([sys.executable, ROOT / "tests" / "monitor_client.py", "--timeout", "10", path,
                          "info exit-stats"], text=True, stdout=subprocess.PIPE, check=True).stdout
    return int(re.search(r"^\s+exits\s+(\d+)", out, re.M).group(1))


def qemu_exits(path: str) -> int:
    with socket.socket(socket.AF_UNIX) as s:
        s.connect(path)
        f = s.makefile("rw")
        f.readline()
        for command in ({"execute": "qmp_capabilities"},
                        {"execute": "query-stats", "arguments": {
                            "target": "vcpu", "providers": [{"provider": "kvm", "names": ["exits"]}]}}):
            f.write(json.dumps(command) + "\n")
            f.flush()
            reply = json.loads(f.readline())
    return sum(x["value"] for vcpu in reply["return"] for x in vcpu["stats"])


def snapshot() -> int:
    path = os.environ["MONITOR"]
    exits = mini_exits(path) if os.environ["KIND"] == "mini" else qemu_exits(path)
    cpu = {who: cpu_ms(os.environ[pid])
           for who, pid in (("vmm", "VMM_PID"), ("server", "SERVER_PID"), ("helper", "HELPER_PID"))
           if os.environ.get(pid)}
    # 不读 /sys/class/net：挂载的 sysfs 属于外面的 network namespace
    counters = re.search(rf"^\s*{os.environ['WIRE'] or 'lo'}:(.*)", Path("/proc/net/dev").read_text(), re.M)[1].split()
    frames = int(counters[1]) + int(counters[9])
    print("SNAP;" + json.dumps({"exits": exits, "cpu": cpu, "frames": frames}))
    return Exit.OK


def strace(action: str) -> int:
    """在负载前后开始和结束统计。strace 接上所有线程才算开始，它结束时把表写进文件。"""
    pid, table = os.environ["VMM_PID"], Path(os.environ["STRACE_TABLE"])
    pidfile = table.with_suffix(".pid")
    if action == "start":
        with table.with_suffix(".err").open("w") as err:
            p = subprocess.Popen(["strace", "-f", "-c", "-U", "calls,name", "-o", table, "-p", pid],
                                 stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=err,
                                 start_new_session=True)
        wait_for("strace", lambda: all("TracerPid:\t0\n" not in t.read_text()
                                       for t in Path(f"/proc/{pid}/task").glob("*/status")), p)
        pidfile.write_text(str(p.pid))
        return Exit.OK
    fd = os.pidfd_open(int(pidfile.read_text()))
    signal.pidfd_send_signal(fd, signal.SIGINT)
    select.select([fd], [], [], 10)
    calls = {f[1]: int(f[0]) for line in table.read_text().splitlines()
             if len(f := line.split()) == 2 and f[0].isdigit() and f[1] != "total"}
    print("CALLS;" + json.dumps(calls))
    return Exit.OK


# ----------------------------------------------------------------------
# 一次启动
# ----------------------------------------------------------------------
def guest_steps(a: argparse.Namespace, offload: str, mtu: int) -> list[str]:
    snap = f"python3 {Path(__file__).resolve()} snapshot"
    steps = ["--cmd", f"ip link set lo up; ip link set eth0 mtu {mtu} up; ip addr add {GUEST_IP}/24 dev eth0"]
    if offload == "off":
        steps += [x for f in FEATURES for x in ("--cmd", f"ethfeat eth0 {f} off")]
    # 第一个连接：ARP、iperf3 自己的载入都不算进负载里
    steps += ["--cmd", f"PATH=$PATH:{os.path.dirname(shutil.which('iperf3'))}; iperf3 -c {HOST_IP} -n 1M > /dev/null; echo WARM-RC-$?"]
    trace = f"python3 {Path(__file__).resolve()} strace"
    for name in a.loads:
        steps += [*(["--host", f"{trace} start"] if a.syscalls else []), "--host", snap,
                  "--cmd", f"echo 'IPERF;{name};'$(iperf3 -c {HOST_IP} -f m -t {a.seconds} -P {a.parallel} "
                           f"{LOADS[name]} | grep receiver | tail -n 1)",
                  "--host", snap, *(["--host", f"{trace} stop"] if a.syscalls else [])]
    return steps


def vmm_command(a: argparse.Namespace, b: Backend, initrd: Path, mon: Path) -> list[str]:
    kernel = ROOT / "guest-kernel" / "arch" / "x86" / "boot" / "bzImage"
    if b.vmm == "mini":
        return [str(a.vmm), "--mode", "linux", "--smp", str(a.smp), "--mem", "1G", *b.args,
                "--device", "virtio-net-pci,netdev=n0", "--monitor", str(mon), "--initrd", str(initrd), str(kernel)]
    return ["qemu-system-x86_64", "-accel", "kvm", "-machine", "q35", "-cpu", "host", "-smp", str(a.smp),
            "-m", "1G", "-nodefaults", "-no-user-config", "-display", "none", "-serial", "stdio",
            "-qmp", f"unix:{mon},server=on,wait=off", *b.args, "-initrd", str(initrd),
            "-append", "console=ttyS0 reboot=k panic=-1", "-kernel", str(kernel)]


def wait_for(what: str, done, proc: subprocess.Popen) -> None:
    # 两个程序就绪时都不打印固定的一行，直接看结果；上限只兜底它起不来
    deadline = time.monotonic() + 10
    while not done():
        if proc.poll() is not None or time.monotonic() > deadline:
            die(f"{what} did not come up (exit code {proc.returncode})")
        time.sleep(0.05)


def boot(a: argparse.Namespace, name: str, b: Backend, offload: str, mtu: int, initrd: Path, work: Path,
         server: subprocess.Popen) -> str:
    mon = work / "mon.sock"
    env = dict(os.environ, KIND=b.vmm, MONITOR=str(mon), SERVER_PID=str(server.pid),
               WIRE=b.wire, STRACE_TABLE=str(work / "strace"))
    helper = None
    mon.unlink(missing_ok=True)
    if b.wire:
        make_wire(b.wire)
    if b.helper:
        sock = Path(b.helper[b.helper.index("-s") + 1])
        sock.unlink(missing_ok=True)
        helper = subprocess.Popen(b.helper, stdin=subprocess.DEVNULL)
        wait_for("passt", sock.exists, helper)
        env["HELPER_PID"] = str(helper.pid)
    cmd = [sys.executable, str(ROOT / "tests" / "guest_shell.py"), "--timeout", "300", "--inherit-fds",
           *guest_steps(a, offload, mtu), "--stop", "poweroff -f", "--", *vmm_command(a, b, initrd, mon)]
    if b.wire == "vx1":
        cmd = [str(ROOT / "build" / "xdp-load"), "attach", "vx0", sys.executable, "-I", "-c", WITH_XSK_FDS, *cmd]
    # 装好的 XDP 程序是从外面继承来的 fd
    r = subprocess.run(cmd, text=True, errors="replace", env=env, stdin=subprocess.DEVNULL, close_fds=False,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if helper:
        helper.terminate()
        helper.wait()
    if b.wire:
        subprocess.run(["ip", "link", "del", b.wire], check=True)
    out = r.stdout.replace("\r", "")
    if a.keep:
        a.keep.mkdir(parents=True, exist_ok=True)
        (a.keep / f"{name},offload={offload},mtu={mtu}.out").write_text(out)
    if r.returncode != 0 or "WARM-RC-0" not in out:
        print("\n".join(out.splitlines()[-30:]), file=sys.stderr)
        die(f"{name}: the guest run failed with exit code {r.returncode}")
    return out


def report(a: argparse.Namespace, name: str, offload: str, mtu: int, out: str) -> None:
    snaps = [json.loads(s) for s in re.findall(r"^SNAP;(.*)$", out, re.M)]
    calls = [json.loads(s) for s in re.findall(r"^CALLS;(.*)$", out, re.M)]
    # 传输量按大小自动选单位，且按 1024 进位
    lines = re.findall(r"^IPERF;(\w+);.*? ([\d.]+) ([KMG])Bytes +([\d.]+) Mbits/sec", out, re.M)
    if len(snaps) != 2 * len(a.loads) or [x[0] for x in lines] != a.loads:
        print(out, file=sys.stderr)
        die(f"{name}: {len(snaps)} snapshots and {len(lines)} results for {len(a.loads)} loads")
    for i, (load, amount, unit, rate) in enumerate(lines):
        before, after = snaps[2 * i], snaps[2 * i + 1]
        gib = float(amount) * {"K": 2**-20, "M": 2**-10, "G": 1}[unit]
        cost = {who: {k: (after["cpu"][who][k] - before["cpu"][who][k]) / gib for k in before["cpu"][who]}
                for who in before["cpu"]}
        parts = [cost["vmm"]["guest"], cost["vmm"]["user"], cost["vmm"]["sys"],
                 sum(cost.get("helper", {}).values()), sum(cost["server"].values())]
        print("\t".join([name, offload, str(mtu), load, rate, *(f"{x:.0f}" for x in [*parts, sum(parts)]),
                         f"{(after['exits'] - before['exits']) / gib / 1024:.1f}"]), flush=True)
        if a.syscalls:
            frames = (after["frames"] - before["frames"]) / 1000
            print("# syscalls", name, load, *(f"{k}={v / frames:.1f}" for k, v in sorted(
                calls[i].items(), key=lambda x: -x[1]) if v / frames >= 0.1), flush=True)


def make_wire(wire: str) -> None:
    if wire == "tap0":
        cmds = ["tuntap add dev tap0 mode tap"]
    else:
        cmds = ["link add vx0 type veth peer name vx1", "link set vx0 up"]
    for cmd in [*cmds, f"addr add {HOST_IP}/24 dev {wire}", f"link set {wire} up"]:
        subprocess.run(["ip", *cmd.split()], check=True)
    if wire == "vx1":
        # ethtool -K vx1 tx off：veth 两头之间不补全校验和，XDP 看到的就是没算完的
        value = array.array("I", [0x17, 0])                                 # ETHTOOL_STXCSUM
        ifr = struct.pack("16sP", wire.encode(), value.buffer_info()[0])
        with socket.socket() as s:
            fcntl.ioctl(s, 0x8946, ifr)                                     # SIOCETHTOOL


def make_initrd(work: Path) -> Path:
    """The initramfs of the suites plus this host's iperf3 with its libraries."""
    initrd, iperf = work / "initramfs.cpio.gz", shutil.which("iperf3")
    ldd = subprocess.run(["ldd", iperf], text=True, stdout=subprocess.PIPE, check=True).stdout
    # 每一行里的绝对路径，动态链接器那一行有的有两个。在 guest 里放在同样的路径上，就都找得到
    libs = set(re.findall(r"(?:^|\s)(/\S+)", ldd))
    # glibc 结束线程时才用 dlopen 载入它，ldd 看不出来
    libs |= {str(x) for lib in libs if (x := Path(lib).with_name("libgcc_s.so.1")).exists()}
    adds = [f"{x}:{x}" for x in [iperf, *sorted(libs)]]
    subprocess.run([ROOT / "tools" / "build_initramfs.sh", initrd, *(x for s in adds for x in ("--add", s))],
                   check=True, stdout=subprocess.DEVNULL)
    return initrd


def run_in_netns(a: argparse.Namespace) -> int:
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    if any("passt" in name for name in a.backends):
        # passt 要一块有地址和默认路由的网卡做样板
        for cmd in ("tuntap add dev outside mode tap", "addr add 192.0.2.2/24 dev outside", "link set outside up",
                    "route add default via 192.0.2.1"):
            subprocess.run(["ip", *cmd.split()], check=True)
    with tempfile.TemporaryDirectory(prefix="net_compare.") as tmp:
        work = Path(tmp)
        initrd = make_initrd(work)
        server = subprocess.Popen(["iperf3", "--server"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            wait_for("the iperf3 server", lambda: subprocess.run(
                ["ss", "-Hltn", "sport = :5201"], text=True, stdout=subprocess.PIPE, check=True).stdout.strip(),
                server)
            print("\t".join(COLUMNS), flush=True)
            for name, mtu, offload in itertools.product(a.backends, a.mtu, a.offload):
                b = backends(work)[name]
                report(a, name, offload, mtu or b.mtu,
                       boot(a, name, b, offload, mtu or b.mtu, initrd, work, server))
        finally:
            server.terminate()
            server.wait()
    return Exit.OK


def main(argv: list[str]) -> int:
    if argv == ["snapshot"]:
        return snapshot()
    if argv[:1] == ["strace"] and argv[1:] in (["start"], ["stop"]):
        return strace(argv[1])
    a = parse_args(argv)
    if os.environ.get(IN_NETNS) == "1":
        return run_in_netns(a)
    for tool in ["ip", "ss", "ldd", "iperf3", "unshare",
                 *(["qemu-system-x86_64"] if any(n.startswith("qemu") for n in a.backends) else []),
                 *(["strace"] if a.syscalls else []),
                 *([XDP_PRIVILEGED] if "af-xdp" in a.backends else []),
                 *(["passt"] if any("passt" in n for n in a.backends) else [])]:
        if not shutil.which(tool):
            die(f"{tool} not found on this host")
    if not os.access(a.vmm, os.X_OK):
        die(f"{a.vmm} not found; run make")
    os.environ[IN_NETNS] = "1"
    with machine_slots.Slots(machine_slots.ALL) as slots:
        loader = [XDP_PRIVILEGED, "prog"] if "af-xdp" in a.backends else []
        return subprocess.run([*loader, "unshare", "-rn", sys.executable, __file__, *argv],
                              stdin=subprocess.DEVNULL, env=slots.env).returncode


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except KeyboardInterrupt:
        die("interrupted")
