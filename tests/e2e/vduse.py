#!/usr/bin/env python3
# tests/e2e/vduse.py — VDUSE 磁盘：build/vduse-blk 在内核的 vDPA 总线上成为 /dev/vdX，或者经 vhost-vdpa 成为另一个 VM 的磁盘；进程被杀之后新进程接管，请求不丢
#
# 设备所在的“host”大多数时候是一个 guest：杀掉服务进程、在有请求在途时取下设备会留下醒不过来的
# 内核线程，在真正的 host 上只有重启才能清掉。guest 里用 host 自己的 vdpa 命令，连同它的动态库一
# 起带进去。
#
# 给另一个 VM 用的情形要 /dev/kvm，所以在 host 上做：接到总线上需要 root，由
# tools/setup_privileges.sh 安装的 minivmm-vduse 代劳，没有安装时 SKIP。

import signal
import os
import shutil
import stat
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from disk_share import sha_file
from guest_transcript import finished, transcript
from vmtest import Proc, Suite, host

RUNNER = str(vmtest.ROOT / "tools" / "guest_run" / "guest_run.py")
BLOCK_DEV = str(vmtest.ROOT / "build" / "vduse-blk")
ATTACH = "/usr/local/sbin/minivmm-vduse"

COMMON_SH = r"""LD="$(ls /programs/lib/ld-linux*)"
VDPA="$LD --library-path /programs/lib /programs/vdpa"
begin() { echo "begin $1"; }
random() { dd if=/dev/urandom bs=1k count=$1 2>/dev/null; }
BLK="$LD --library-path /programs/lib /programs/vduse-blk --name=disk0 --blk-file=/tmp/img"
# 起一个服务进程，等到它说在服务。PID 在 S，日志在 LOG
serve() {
    N=$((N + 1)); LOG=/tmp/server.$N
    : > $LOG        # 后台的 shell 打开它之前，下面的 grep 就可能来读
    $BLK "$@" > $LOG 2>&1 &
    S=$!
    until grep -q serving $LOG; do
        kill -0 $S 2>/dev/null || { cat $LOG; return 1; }
        sleep 0.02
    done
}
crash() { kill -9 $S || exit 1; wait $S 2>/dev/null; [ $? -eq 137 ] || exit 1; }
stop() { kill $S; wait $S; echo "server $?"; }
# 最后一个服务进程的日志里有没有这句话
said() { grep -o "$1" $LOG || cat $LOG; }
# 接到总线上，给 DRIVER
attach() {
    echo 0 > /sys/bus/vdpa/drivers_autoprobe
    $VDPA dev add name disk0 mgmtdev vduse && echo disk0 > /sys/bus/vdpa/drivers/$1/bind
}
state() { cut -d' ' -f3 /proc/$1/stat 2>/dev/null || echo gone; }
written() { awk '{ print $7 }' /sys/block/vda/stat; }
in_flight() { awk '{ print $1 + $2 }' /sys/block/vda/inflight; }
image() { cmp /tmp/img "$1" && echo "the image has it"; }
"""

IO_SH = r"""#!/bin/sh
. ./common.sh
random 16384 > /tmp/img; cp /tmp/img /tmp/copy
begin disk
serve --num-queues=2 && attach virtio_vdpa || exit 99
echo "$(cat /sys/block/vda/size) sectors, $(ls /sys/block/vda/mq | wc -l) queues"
dd if=/dev/vda bs=1M iflag=direct 2>/dev/null | cmp - /tmp/copy && echo "read"
random 1280 > /tmp/new
dd if=/tmp/new of=/tmp/copy bs=64k seek=7 conv=notrunc 2>/dev/null || exit 1
dd if=/tmp/new of=/dev/vda bs=64k seek=7 oflag=direct 2>/dev/null || exit 1; image /tmp/copy
begin again
DEV=$(basename $(readlink /sys/block/vda/device))
echo $DEV > /sys/bus/virtio/drivers/virtio_blk/unbind || exit 1
echo $DEV > /sys/bus/virtio/drivers/virtio_blk/bind || exit 1
dd if=/dev/vda bs=1M iflag=direct 2>/dev/null | cmp - /tmp/copy && echo "read"
begin second
$BLK --blk-file=/tmp/copy 2>&1 | grep -o "another process serves this device"
begin load
# 四个进程各写自己的 4 MiB，一遍 A 一遍 B，漏掉的写会留下上一遍的内容
for w in 0 1 2 3; do
    random 4096 > /tmp/A$w; random 4096 > /tmp/B$w
    (while :; do
        for x in A B; do
            dd if=/tmp/$x$w of=/dev/vda bs=16k seek=$((w * 256)) oflag=direct 2>/dev/null || echo failed
            [ -e /tmp/enough ] && { cp /tmp/$x$w /tmp/last$w; exit; }
        done
    done) &
    W="$W $!"
done
for i in 1 2 3 4 5; do
    a=$(written); until [ $(written) -gt $((a + 1000)) ]; do :; done
    crash
    until [ $(in_flight) = 4 ]; do :; done
    a=$(written); sleep 0.3
    echo "$(in_flight) in flight, $(($(written) - a)) written"
    serve --num-queues=2; said "taken over"
done
touch /tmp/enough; wait $W
cat /tmp/last0 /tmp/last1 /tmp/last2 /tmp/last3 > /tmp/copy; image /tmp/copy
begin restart
stop; said "waits for a new server"
$BLK 2>&1 | grep -o "different number of queues"
serve --num-queues=2
dd if=/dev/vda bs=1M iflag=direct 2>/dev/null | cmp - /tmp/copy && echo "read"
begin remove
$VDPA dev del disk0; echo $?
stop; said "disk0 removed"
ls /dev/vduse
begin end
"""

GONE_SH = r"""#!/bin/sh
. ./common.sh
random 1024 > /tmp/img
# 没有服务进程时内核等一个回答的时间
timeout_1s() { echo 1 > /sys/class/vduse/disk0/msg_timeout; }
begin waiting
serve && attach virtio_vdpa && timeout_1s || exit 99
crash
dd if=/dev/vda of=/tmp/back bs=64k count=1 iflag=direct 2>/dev/null & R=$!
until [ $(in_flight) = 1 ]; do :; done
$VDPA dev del disk0 & D=$!
sleep 3
echo "after three timeouts: reader $(state $R), removal $(state $D)"
begin rescued
serve; said "taken over"
wait $D; echo "removal $?"; wait $R; echo "reader $?"; cmp -n 65536 /tmp/back /tmp/img && echo "read"
stop; said "disk0 removed"
begin broken
serve && attach virtio_vdpa && timeout_1s || exit 99
crash
basename $(readlink /sys/block/vda/device) > /sys/bus/virtio/drivers/virtio_blk/unbind
echo "unbind $?"
serve > /dev/null; said "remove it from the vDPA bus before starting again"
$VDPA dev del disk0; echo "removal $?"
serve; said "disk0 removed"
attach virtio_vdpa
dd if=/dev/vda bs=64k iflag=direct 2>/dev/null | cmp - /tmp/img && echo "read"
$VDPA dev del disk0; stop
begin end
"""


def write_programs(p: Path) -> None:
    (p / "lib").mkdir(parents=True, exist_ok=True)
    shutil.copy2(BLOCK_DEV, p / "vduse-blk")
    vdpa = shutil.which("vdpa")
    if not vdpa:
        raise vmtest.Failed("the vdpa command is missing")
    shutil.copy2(vdpa, p / "vdpa")
    cmd = (f'ldd "{p}/vduse-blk" "{p}/vdpa" | grep -o "/[^ ]*" | grep -v ":$" | '
           f'sort -u | xargs -I{{}} cp -L {{}} "{p}/lib/"')
    done = subprocess.run(["sh", "-c", cmd], capture_output=True, text=True)
    if done.returncode:
        raise vmtest.Failed(f"copying shared libraries failed: {done.stderr}")
    for name, text in (("common.sh", COMMON_SH), ("io.sh", IO_SH), ("gone.sh", GONE_SH)):
        (p / name).write_text(text)
    for name in ("io.sh", "gone.sh"):
        (p / name).chmod(0o755)


def start_guest(t: Suite, kdir: Path, programs: Path, results: Path, name: str) -> Proc:
    return t.start(name, "python3", RUNNER, "--kernel", kdir, "--programs", programs,
                   "--results", results / name, "--timeout", "90", "--", f"./{name}.sh")


def cmdline_cases(t: Suite) -> None:
    t.head("command line")
    with t.case("a queue count that is not a number") as c:
        p = t.start("vduse-blk", BLOCK_DEV, "--name=x", "--blk-file=/dev/null",
                    "--num-queues=2x")
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--num-queues: '2x' is not a number in 1..")
    with t.case("the name of the control device is refused") as c:
        p = t.start("vduse-blk", BLOCK_DEV, "--name=control", "--blk-file=/dev/null")
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "must not be 'control'")


def guest_cases(t: Suite, w: Path, io: Proc, gone: Proc) -> None:
    t.head("the kernel of a guest uses the disk")
    transcript(t, w, "a disk with the size and the queues of the server, "
                     "reads and writes reach the image", "io", "disk", """\
32768 sectors, 2 queues
read
the image has it""", first=io)
    transcript(t, w, "the driver lets go of the device and comes back", "io", "again",
               "read")
    transcript(t, w, "a second server for the same device is refused", "io", "second",
               "another process serves this device")
    transcript(t, w, "the server is killed five times under load, "
                     "the next one does what was in flight", "io", "load", """\
4 in flight, 0 written
taken over
4 in flight, 0 written
taken over
4 in flight, 0 written
taken over
4 in flight, 0 written
taken over
4 in flight, 0 written
taken over
the image has it""")
    transcript(t, w, "a server that is told to stop leaves a disk that is in use "
                     "to the next one", "io", "restart", """\
server 0
waits for a new server
different number of queues
read""")
    transcript(t, w, "without users the device goes when its server goes", "io", "remove", """\
0
server 0
disk0 removed
control""")
    finished(t, "io", io)
    t.head("nobody serves the disk")
    transcript(t, w, "requests wait without a time limit, and so does the removal of the disk",
               "gone", "waiting", "after three timeouts: reader D, removal D", first=gone)
    transcript(t, w, "a new server ends both waits", "gone", "rescued", """\
taken over
removal 0
reader 0
read
server 0
disk0 removed""")
    transcript(t, w, "a message nobody answers breaks the device, "
                     "a new server replaces it off the bus", "gone", "broken", """\
unbind 0
remove it from the vDPA bus before starting again
removal 0
disk0 removed
read
server 0""")
    finished(t, "gone", gone)


class HostDisk:
    def __init__(self, t: Suite, name: str, img: Path, data: Path) -> None:
        self.t, self.name, self.img, self.data = t, name, img, data
        self.proc: Proc | None = None
        t.on_exit(self.cleanup)

    def on_bus(self) -> bool:
        return Path(f"/sys/bus/vdpa/devices/{self.name}").exists()

    def alive(self) -> bool:
        return self.proc is not None and self.proc.popen.poll() is None

    def serve(self) -> None:
        self.proc = self.t.start("vduse-server", BLOCK_DEV, f"--name={self.name}",
                                 f"--blk-file={self.img}", "--num-queues=2")
        try:
            self.proc.err.wait("serving", timeout=30)
        except vmtest.Failed:
            raise vmtest.Failed(f"vduse server did not start: "
                                f"{self.proc.err.text}") from None

    def kill_hard(self) -> None:
        p, self.proc = self.proc, None
        if p is None:
            raise vmtest.Failed("no server to kill")
        p.kill()
        if p.wait() != -signal.SIGKILL:
            raise vmtest.Failed("server was not killed by SIGKILL")

    def stop(self) -> tuple[str, int]:
        p, self.proc = self.proc, None
        if p is None:
            return "", 0
        if p.popen.poll() is None:
            p.popen.terminate()
        try:
            rc = p.wait(30)
        except vmtest.Failed:
            p.kill()
            rc = p.wait(5)
        return p.out.text + p.err.text, rc

    def cleanup(self) -> None:
        # 无论测试停在哪一步，都不留下设备。没有服务进程的设备取不下来，所以先补上一个
        try:
            if self.on_bus():
                if not self.alive():
                    self.serve()
                subprocess.run(["sudo", "-n", ATTACH, "detach", self.name],
                               capture_output=True)
            if self.alive():
                self.stop()
        except Exception:
            pass

    def crash_loop(self, count: int) -> int:
        taken = 0
        for _ in range(count):
            before = self.img.stat().st_mtime_ns
            deadline = time.monotonic() + 30.0
            while self.img.stat().st_mtime_ns == before:
                if time.monotonic() >= deadline:
                    raise vmtest.Failed("the guest stopped writing the image")
                time.sleep(0.01)
            self.kill_hard()
            self.serve()
            if not self.proc or self.proc.err.text.count("taken over from the previous server") != 1:
                raise vmtest.Failed("the new server did not report taking over")
            taken += 1
        return taken


# host 自己用这块磁盘：读写都不经过 page cache，和镜像文件比对
def host_disk_case(t: Suite, dev: HostDisk) -> None:
    with t.case("virtio-vdpa: a disk appears on this host") as c:
        dev.serve()
        node = host("sudo", "-n", ATTACH, "attach", dev.name, "virtio").decode().strip()
        c.match(node, r"^/dev/vd[a-z]+$")
        if not c.bad:
            c.true(f"{node} is not a block device", stat.S_ISBLK(os.stat(node).st_mode))
    if c.bad:
        return
    with t.case("what this host writes to the disk is in the image, "
                "and what it reads comes from there") as c:
        host("dd", f"if={dev.data}", f"of={node}", "bs=256k", "oflag=direct")
        data = dev.data.read_bytes()
        c.true("image differs from the data written", dev.img.read_bytes() == data)
        read = host("dd", f"if={node}", "bs=256k", "iflag=direct")
        c.true("read differs from the data written", read == data)
    with t.case("the disk leaves the bus") as c:
        p = t.start("detach", "sudo", "-n", ATTACH, "detach", dev.name)
        c.eq("exit code", p.wait(), 0)
        c.true(f"{node} is still there", not os.path.exists(node))


# 同一个服务进程，这次给另一个 VM。guest 写的时候服务进程被杀五次，之后 guest 重启
def vm_case(t: Suite, dev: HostDisk) -> None:
    with t.case("vhost-vdpa: the same server, now with a node for a VMM") as c:
        node = host("sudo", "-n", ATTACH, "attach", dev.name, "vhost").decode().strip()
        c.match(node, r"^/dev/vhost-vdpa-[0-9]+$")
        if not c.bad:
            c.true(f"{node} is not a character device", stat.S_ISCHR(os.stat(node).st_mode))
    if c.bad:
        return
    with t.case("a guest writes while the server is killed five times, "
                "and reads after a reboot") as c:
        g = t.vmm("vm-vdpa", "--mem-backend", "memfd",
                  "--device", f"virtio-blk-pci,vdpa={node}", mem="256M")
        read = "set -o pipefail; dd if=/dev/vda bs=64k iflag=direct | sha256sum"
        c.eq("first read sha", g.out(read).split()[0], sha_file(dev.data))
        writer = g.start("set -e; while [ ! -e /tmp/enough ]; do "
                         "dd if=/dev/urandom of=/tmp/a bs=1M count=16 2>/dev/null; "
                         "dd if=/tmp/a of=/dev/vda bs=16k oflag=direct 2>/dev/null; done")
        c.eq("servers that took over", dev.crash_loop(5), 5)
        g.run("touch /tmp/enough")
        writer.wait()
        total = g.sha_file("/tmp/a")
        with g.reboot():
            g.start("reboot -f")
        again = g.out(read).split()[0]
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.console, "Kernel panic")
        img_sha = sha_file(dev.img)
        c.eq("guest write sha", total, img_sha)
        c.eq("read after reboot sha", again, img_sha)


def stop_case(t: Suite, dev: HostDisk) -> None:
    with t.case("nobody uses the device: the server removes it when it is told to stop") as c:
        p = t.start("detach-final", "sudo", "-n", ATTACH, "detach", dev.name)
        c.eq("detach exit code", p.wait(), 0)
        log, rc = dev.stop()
        c.eq("server exit code", rc, 0)
        c.has(log, f"{dev.name} removed")
        c.true(f"/dev/vduse/{dev.name} is still there",
               not os.path.exists(f"/dev/vduse/{dev.name}"))


def host_tests(t: Suite, w: Path) -> None:
    if not (Path(ATTACH).is_file() and os.access(ATTACH, os.X_OK)
            and os.access("/dev/vduse/control", os.R_OK | os.W_OK)):
        t.skip("a VDUSE disk for this host and for a VM",
               "needs the vduse module and 'sudo tools/setup_privileges.sh'")
        return
    t.head("a disk for this host and for a VM")
    name = f"minivmm-e2e-{os.getpid()}"
    # 服务程序会接管已有的同名设备。确认是新名字之后才能登记清理动作。
    if Path(f"/dev/vduse/{name}").exists() or Path(f"/sys/bus/vdpa/devices/{name}").exists():
        with t.case("virtio-vdpa: a disk appears on this host") as c:
            c.fail(f"device {name} already exists")
        return
    data = w / "data"
    data.write_bytes(os.urandom(16 << 20))
    dev = HostDisk(t, name, t.disk("host.img", 16 << 20), data)
    host_disk_case(t, dev)
    if not t.failed:
        vm_case(t, dev)
    if not t.failed:
        stop_case(t, dev)


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    w = t.work
    programs = w / "programs"
    bzimage = t.paths.bzimage
    kdir = Path(bzimage).resolve().parents[3] if bzimage else None
    guests = None
    if kdir is not None and kdir.is_dir() and shutil.which("vdpa"):
        write_programs(programs)
        guests = (start_guest(t, kdir, programs, w, "io"),
                  start_guest(t, kdir, programs, w, "gone"))
    cmdline_cases(t)
    if guests is None:
        t.skip("a VDUSE disk inside a guest",
               "needs the vdpa command (iproute2) and a guest kernel "
               "(tools/build_guest_kernel.sh)")
    else:
        guest_cases(t, w, *guests)
    # 一个有毛病的服务进程不该接到这台机器自己的内核上
    if not t.failed and setup:
        host_tests(t, w)
    else:
        t.skip("a VDUSE disk for this host and for a VM",
               "the cases before have failed" if t.failed else "the guest is unavailable")


def manual_guide() -> None:
    vmtest.guide(
        "put a file system on a disk that is a process",
        "build/vduse-blk --name=minivmm-demo --blk-file=disk.img &\n"
        "sudo minivmm-vduse attach minivmm-demo virtio      # prints /dev/vdX\n"
        "mkfs.ext4 -E nodiscard /dev/vdX\n"
        "sudo minivmm-vduse detach minivmm-demo\n"
        "kill %1; file disk.img",
        "disk.img contains an ext4 file system")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
