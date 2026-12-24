#!/usr/bin/env python3
"""Compare disk controllers under one fio load: exits per I/O and throughput.

For every controller a guest boots from a fresh copy of the Arch image (root
always behind ahci, so it is the same everywhere) with one more data disk
attached to the controller under test. Every fio job issues a fixed number of
4 KiB O_DIRECT requests; `info exit-stats` is read through the monitor right
before and right after it, and the differences are divided by that number.
With --fs the requests go through a file on ext4 and the guest page cache
instead; the file system is mounted with DAX where the disk supports it.
"""

# 为什么不用 --exit-stats：它从启动累积到退出，要另跑一次空载再相减，启动阶段的
# 差异就混进了每次 I/O 的数字；在同一次启动里前后各取一次快照没有这个问题。
# 前端之间只比较“同一份数据盘、同一个 guest、同一个 fio 命令”，所以根盘固定在
# ahci 上。数据盘按大小认，不按名字：两个 SATA 盘谁是 sda 取决于探测的先后。

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from enum import IntEnum
from pathlib import Path
from typing import NoReturn


class Exit(IntEnum):
    OK = 0
    FAIL = 1
    USAGE = 2


ROOT = Path(__file__).resolve().parent.parent
DISK_MB = 256
FILE_MB = 192               # --fs 时文件的大小，给 ext4 的元数据留出余地
BLOCK = 4096
# 设备自己在 exit 统计里的名字前缀：数它的 MMIO 访问里有多少落到用户态
DEVICE_PREFIX = {"ahci": "ahci.", "virtio-blk-pci": "virtio-blk-pci.",
                 "virtio-pmem-pci": "virtio-pmem-pci."}


def scratch_parent() -> str:
    """临时目录的父目录：设了 TMPDIR 用它，否则用 build/tmp。
    这里放的是guest 镜像的副本，约 1 GiB，常见的 tmpfs /tmp 装不下，
    写满时连别的程序都跟着失败；build/ 已被 git 忽略，和构建产物在同一块盘上。"""
    env = os.environ.get("TMPDIR")
    if env:
        return env
    path = ROOT / "build" / "tmp"
    path.mkdir(parents=True, exist_ok=True)
    return str(path)


def die(msg: str, code: Exit = Exit.FAIL) -> NoReturn:
    print(f"blk_fio.py: {msg}", file=sys.stderr)
    sys.exit(code)


def parse_args(argv: list[str]) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        prog="tests/blk_fio.py", description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""EXAMPLE
  # ahci against virtio-blk, random reads and writes at depth 1 and 32
  $ tests/blk_fio.py
  # one controller, one load, four fio jobs
  $ tests/blk_fio.py --devices virtio-blk-pci --rw randread --depths 32 --jobs 4
  # virtio-blk with and without the in-kernel fast paths, in one run
  $ tests/blk_fio.py --devices virtio-blk-pci \\
        --dev-props ioeventfd=on,irqfd=on --dev-props ioeventfd=off,irqfd=off
  # what a program sees that maps a file: virtio-blk against virtio-pmem with DAX
  $ tests/blk_fio.py --devices virtio-blk-pci,virtio-pmem-pci --fs --engine mmap --depths 1
  # and one that makes every write durable
  $ tests/blk_fio.py --devices virtio-blk-pci,virtio-pmem-pci --fs --engine psync \\
        --depths 1 --rw randwrite --fsync 1 --ios 8192
  # align the columns
  $ tests/blk_fio.py | column -t -s $'\\t'

NOTE
  * Needs /dev/kvm, build/vmm (or --vmm) and the image of tools/build_arch_image.sh
    in arch-image/ (or $ARCH_IMAGE); the image is copied, never written.
  * Output is one tab-separated header line and one line per measurement.
    dev_exits is user-space exits on the controller's registers, user_exits all
    user-space exits, kvm_exits every exit, irqs the interrupts KVM injected;
    all four are per I/O. iops and MiB/s come from fio. cache_MiB is how much the
    guest page cache grew; it is dropped before every measurement.
  * Numbers depend on the host and its load; compare rows of one run only.
  * The device column is the controller followed by its --dev-props, if any.
  * One boot per controller and property set, about 1 GiB of free space in $TMPDIR
    (build/tmp when TMPDIR is unset).""")
    p.add_argument("--devices", default="ahci,virtio-blk-pci", metavar="LIST",
                   help="controllers to compare (default: %(default)s)")
    p.add_argument("--rw", default="randread,randwrite", metavar="LIST",
                   help="fio rw modes (default: %(default)s)")
    p.add_argument("--depths", default="1,32", metavar="LIST",
                   help="fio iodepth values (default: %(default)s)")
    p.add_argument("--jobs", type=int, default=1, help="fio numjobs (default: %(default)s)")
    p.add_argument("--ios", type=int, default=65536,
                   help="4 KiB requests per fio job (default: %(default)s)")
    p.add_argument("--fs", action="store_true",
                   help="buffered I/O to a file on ext4 (dax=always on virtio-pmem) "
                        "instead of O_DIRECT to the disk")
    p.add_argument("--engine", default="libaio", choices=("libaio", "psync", "mmap"),
                   help="fio ioengine (default: %(default)s); mmap needs --fs")
    p.add_argument("--fsync", type=int, default=0, metavar="N",
                   help="fsync after every N writes (default: never)")
    p.add_argument("--smp", type=int, default=4, help="guest vCPUs (default: %(default)s)")
    p.add_argument("--vmm", type=Path, default=ROOT / "build" / "vmm",
                   help="VMM binary (default: build/vmm)")
    p.add_argument("--dev-props", action="append", default=[], metavar="PROPS",
                   help="properties appended to the controller's --device option (e.g. "
                        "ioeventfd=off,irqfd=off); repeat to compare several sets in one run")
    p.add_argument("--keep", metavar="DIR", type=Path, help="save the guest output to DIR")
    a = p.parse_args(argv)
    for d in a.devices.split(","):
        if d not in DEVICE_PREFIX:
            p.error(f"unknown device '{d}' (known: {', '.join(DEVICE_PREFIX)})")
    if any(not d.isdigit() or int(d) < 1 for d in a.depths.split(",")):
        p.error("--depths needs a comma-separated list of positive integers")
    if a.engine == "mmap" and not a.fs:
        p.error("--engine mmap needs --fs")
    if a.ios < 1 or a.jobs < 1 or a.smp < 1:
        p.error("--ios, --jobs and --smp must be positive")
    return a


def guest_file(a: argparse.Namespace, dev: str) -> list[str]:
    """Return the guest commands that set $T to what fio works on."""
    find = f"D=/dev/$(lsblk -bdno NAME,SIZE | awk '$2=={DISK_MB << 20} {{print $1}}'); echo DISK-$D"
    if not a.fs:
        return [find, "T=$D"]
    dax = "dax=always" if "pmem" in dev else "defaults"
    return [find, f"mkfs.ext4 -q -F -b 4096 $D && mount -o {dax} $D /mnt && T=/mnt/f",
            f"dd if=/dev/urandom of=$T bs=1M count={FILE_MB} conv=fsync status=none; echo FILE-$?"]


def guest_steps(a: argparse.Namespace, dev: str, sock: Path) -> tuple[list[str], list[str]]:
    """Return the guest_shell.py steps and the name of every measurement."""
    snap = f"python3 {ROOT}/tests/monitor_client.py --timeout 10 {sock} 'info exit-stats'"
    steps = [x for c in guest_file(a, dev) for x in ("--cmd", c)]
    steps += ["--cmd", f"F=\"--filename=$T --direct={int(not a.fs)} --bs=4k --size={FILE_MB if a.fs else DISK_MB}M "
                       f"--io_size={a.ios * BLOCK // 1024}k --numjobs={a.jobs} --ioengine={a.engine} "
                       f"--fsync={a.fsync} --group_reporting --output-format=terse\"",
              "--cmd", "c() { awk '/^Cached/{print $2}' /proc/meminfo; }"]
    names = []
    for rw in a.rw.split(","):
        for depth in a.depths.split(","):
            name = f"{rw}-{depth}"
            names.append(name)
            # terse 第 5 个字段是错误码，读、写的 KiB/s 和 IOPS 在 7、8 和 48、49
            steps += ["--cmd", "sync; echo 3 > /proc/sys/vm/drop_caches; A=$(c)", "--host", snap, "--cmd",
                      f"fio --name={name} --rw={rw} --iodepth={depth} $F | cut -d';' -f3,5,7,8,48,49 | sed 's/^/FIO;/'",
                      "--host", snap, "--cmd", f"echo \"CACHE;{name};$(($(c) - A))\""]
    return steps, names


def boot(a: argparse.Namespace, image: Path, dev: str, props: str,
         work: Path) -> tuple[str, list[str]]:
    root, data, sock = work / "root.img", work / "data.img", work / "mon.sock"
    subprocess.run(["cp", "--sparse=always", image / "disk.img", root], check=True)
    # 每个控制器都用重新写的数据盘，写负载不会影响下一个；内容非零，host 上有真实的
    # 分配，后端走的是和真实磁盘镜像一样的页缓存路径
    subprocess.run(["dd", "if=/dev/urandom", f"of={data}", "bs=1M", f"count={DISK_MB}",
                    "status=none", "conv=fsync"], check=True)
    uuid = subprocess.run(["blkid", "-p", "-o", "value", "-s", "UUID", root],
                          check=True, text=True, stdout=subprocess.PIPE).stdout.strip()
    steps, names = guest_steps(a, dev, sock)
    cmd = [sys.executable, str(ROOT / "tests" / "guest_shell.py"), "--timeout", "600",
           "--login", "root", *steps, "--stop", "exec systemctl poweroff", "--",
           str(a.vmm), "--mode", "linux", "--smp", str(a.smp), "--mem", "2G",
           "--drive", f"id=d0,file={root}", "--device", "ahci,drive=d0",
           "--drive", f"id=d1,file={data}", "--device", device_opt(dev, "drive=d1", props),
           "--monitor", str(sock), "--initrd", str(image / "initramfs-linux.img"),
           "--append", f"root=UUID={uuid} rw", str(image / "vmlinuz-linux")]
    r = subprocess.run(cmd, text=True, errors="replace", stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if a.keep:
        a.keep.mkdir(parents=True, exist_ok=True)
        (a.keep / f"{label(dev, props)}.out").write_text(r.stdout)
    if r.returncode != 0:
        print("\n".join(r.stdout.splitlines()[-30:]), file=sys.stderr)
        die(f"{label(dev, props)}: the guest run failed with exit code {r.returncode}")
    return r.stdout.replace("\r", ""), names


def device_opt(dev: str, backend: str, props: str) -> str:
    return ",".join(x for x in (dev, backend, props) if x)


def label(dev: str, props: str) -> str:
    """The device column: the device type and the properties under test."""
    return f"{dev},{props}" if props else dev


def snapshots(out: str, prefix: str) -> list[dict[str, int]]:
    """Counters of every `info exit-stats` reply, in order."""
    res = []
    for body in re.findall(r"^mon> info exit-stats\n(.*?)^OK$", out, re.M | re.S):
        # total 行只出现在第一段，设备行是 "名字 空间 读 写"，KVM 行第一列是合计
        dev = sum(int(r) + int(w) for n, r, w in
                  re.findall(r"^\s+(\S+)\s+(?:PIO|MMIO)\s+(\d+)\s+(\d+)\s*$", body, re.M)
                  if n.startswith(prefix))
        c = {"dev_exits": dev}
        for key, name in (("user_exits", "total"), ("kvm_exits", "exits"), ("irqs", "irq_injections")):
            m = re.search(rf"^\s+{name}\s+(\d+)", body, re.M)
            if not m:
                die(f"no '{name}' line in the exit statistics")
            c[key] = int(m.group(1))
        res.append(c)
    return res


def report(a: argparse.Namespace, dev: str, props: str, out: str, names: list[str]) -> None:
    snaps = snapshots(out, DEVICE_PREFIX[dev])
    dev = label(dev, props)
    fio = {m[0]: m[1:] for m in re.findall(r"^FIO;([^;\n]+);(\d+);(\d+);(\d+);(\d+);(\d+)$", out, re.M)}
    cache = dict(re.findall(r"^CACHE;([^;\n]+);(-?\d+)$", out, re.M))
    if len(snaps) != 2 * len(names) or set(fio) != set(names) or set(cache) != set(names):
        die(f"{dev}: {len(snaps)} snapshots and {len(fio)} fio results for {len(names)} measurements")
    for i, name in enumerate(names):
        err, rbw, riops, wbw, wiops = (int(x) for x in fio[name])
        if err:
            die(f"{dev}: fio {name} failed with error {err}")
        rw, depth = name.rsplit("-", 1)
        n = a.ios * a.jobs
        d = [f"{(snaps[2 * i + 1][k] - snaps[2 * i][k]) / n:.2f}" for k in snaps[0]]
        print("\t".join([dev, rw, depth, str(a.jobs), *d, str(riops + wiops),
                         f"{(rbw + wbw) / 1024:.0f}", f"{int(cache[name]) / 1024:.0f}"]), flush=True)


def main(argv: list[str]) -> int:
    a = parse_args(argv)
    image = Path(os.environ.get("ARCH_IMAGE", ROOT / "arch-image"))
    if not (image / "disk.img").is_file():
        die(f"{image}/disk.img not found; run tools/build_arch_image.sh or set ARCH_IMAGE")
    if not os.access(a.vmm, os.X_OK):
        die(f"{a.vmm} not found; run make")
    for tool in ("blkid", "dd", "cp"):
        if not shutil.which(tool):
            die(f"{tool} not found on this host")
    print("device\trw\tdepth\tjobs\tdev_exits\tuser_exits\tkvm_exits\tirqs\tiops\tMiB/s\tcache_MiB", flush=True)
    for dev in a.devices.split(","):
        for props in a.dev_props or [""]:
            with tempfile.TemporaryDirectory(prefix="blk_fio.", dir=scratch_parent()) as work:
                out, names = boot(a, image, dev, props, Path(work))
                report(a, dev, props, out, names)
    return Exit.OK


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except KeyboardInterrupt:
        die("interrupted")
