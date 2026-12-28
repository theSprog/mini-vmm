#!/usr/bin/env python3
# tests/e2e/vhost-user-blk.py — 另一个进程提供的 virtio-blk：自己的后端、qemu-storage-daemon、QEMU 交叉对照，数据路径不经过 VMM，带着在途请求重启，后端崩溃时指名报错
#
#   virtio-blk-pci / virtio-blk-mmio 加 vhost-user=SOCKET 时，磁盘由另一个进程
#   提供：它映射同一块 guest 内存，自己处理队列；kick 经 ioeventfd、中断经 irqfd
#   直达，数据路径不经过 VMM。guest 复位后重新交出队列；后端进程死掉时 VMM 报出
#   是哪一个、VM 继续运行
#
# 协议两头都是自己写的，互相测只能证明两边一致，不能证明符合协议。所以各拿一个
# 独立实现对照：
#   VMM（front end）         对 qemu-storage-daemon
#   build/vhost-user-blk     对 QEMU 的 vhost-user-blk-pci
#   两个自己的               合起来
# 没有装 QEMU 的这两个程序时，对应的用例 SKIP。
#
# 判据的来源：
#   数据：guest 写随机数据，host 直接核对镜像文件，重启后 guest 再读一遍。
#   绕过 VMM：info pci 的 MSI-X 消息数只数 VMM 自己发的，irqfd 直达时保持 0，而
#     guest 数到了成百上千次完成中断；irqfd=off 时由 I/O 线程中转，消息数随之增
#     长，是对照组。kick 同理看 exit-stats 里 bar0 的写 exit。
#   复位时的在途请求：qemu-storage-daemon 限速，保证重启时一定有没做完的请求；
#     VMM 的日志说明它等过，重启后的 guest 读到的数据仍然正确。
#   每条消息的内容和次序、各种错误回复由单元测试 vhost_user_test 和
#   vhost_user_backend_test 验证。

import json
import os
import re
import shutil
import select
import signal
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from disk_share import sha_file
from vmm_counters import stat_col
from vmtest import Guest, Suite

MAKEFILE = str(vmtest.ROOT / "Makefile")
BACKEND = str(vmtest.ROOT / "build" / "vhost-user-blk")
QSD = shutil.which("qemu-storage-daemon")
QEMU = shutil.which("qemu-system-x86_64")
# 磁盘用例写读的数据量，4 KiB 一次 direct I/O，每次一个完成中断
BLOCKS = 2048


def read_sum(g: Guest) -> str:
    return g.out(f"dd if=/dev/vda bs=4k count={BLOCKS} iflag=direct 2>/dev/null | sha256sum").split()[0]


def write_sum(g: Guest) -> str:
    g.run(f"dd if=/dev/urandom of=/tmp/a bs=4k count={BLOCKS}")
    g.run("dd if=/tmp/a of=/dev/vda bs=4k oflag=direct")
    return g.sha_file("/tmp/a")


def reset_image(path: Path, size: int, head: bytes = b"") -> None:
    with open(path, "wb") as f:
        f.write(head)
        f.truncate(size)


def image_sum(path: Path) -> str:
    return sha_file(path, BLOCKS * 4096)


def msix_sent(info: str) -> int | None:
    found = re.findall(
        r"^[0-9a-f:.]* virtio-blk-pci: MSI-X .*messages sent ([0-9]+) ", info, re.M)
    return int(found[-1]) if found else None


class OwnBackend:
    """The back end from this tree; it prints listening once the image is open."""
    def __init__(self, t: Suite, img: Path, vu: Path, *args: object) -> None:
        Path(vu).unlink(missing_ok=True)
        self.proc = t.start("backend", BACKEND, f"--socket-path={vu}", f"--blk-file={img}", *args)
        self.proc.err.wait("listening on")
        self.pid = self.proc.popen.pid

    def kill_hard(self) -> None:
        if self.proc.popen.poll() is not None:
            raise vmtest.Failed("back end exited before SIGKILL")
        self.proc.kill()
        if self.proc.wait() != -signal.SIGKILL:
            raise vmtest.Failed("back end did not exit on SIGKILL")

    def wait_exit(self, timeout: float = 30.0) -> int:
        # 前端断开时后端应自行退出，超时兜的是它没有退出。
        try:
            return self.proc.wait(timeout)
        finally:
            self.stop()

    def stop(self) -> None:
        if self.proc.popen.poll() is None:
            self.proc.kill()

    def log(self) -> str:
        return self.proc.err.text


class QsdBackend:
    """qemu-storage-daemon; --daemonize returns after the export is ready."""
    def __init__(self, t: Suite, img: Path, vu: Path, queues: int,
                 iops: int | None = None) -> None:
        Path(vu).unlink(missing_ok=True)
        pidfile = t.work / f"qsd.{time.monotonic_ns()}.pid"
        pidfile.unlink(missing_ok=True)
        node = "f"
        args = [QSD, "--daemonize", "--pidfile", str(pidfile),
                "--blockdev", f"driver=file,node-name=f,filename={img}"]
        if iops:
            node = "t"
            args += ["--object", f"throttle-group,id=tg,x-iops-total={iops}",
                     "--blockdev", "driver=throttle,node-name=t,throttle-group=tg,file=f"]
        args += ["--export", f"type=vhost-user-blk,id=e,node-name={node},"
                             f"addr.type=unix,addr.path={vu},writable=on,num-queues={queues}"]
        done = subprocess.run(args, capture_output=True, text=True)
        if done.returncode:
            raise vmtest.Failed(f"{QSD} failed: {done.stdout}{done.stderr}")
        self.pid = int(pidfile.read_text().strip())
        # 后端在多个用例之间重启；清理时不能凭可能已复用的 PID 再发信号。
        self.fd = os.pidfd_open(self.pid)
        t.on_exit(self.stop)

    def kill_hard(self) -> None:
        self._terminate(signal.SIGKILL)

    def stop(self) -> None:
        if self.fd >= 0:
            self._terminate(signal.SIGTERM)

    def _terminate(self, sig: int) -> None:
        poll = select.poll()
        poll.register(self.fd, select.POLLIN)
        try:
            signal.pidfd_send_signal(self.fd, sig)
            # 等进程退出；超时只兜底 daemon 不响应信号。
            if not poll.poll(30000):
                signal.pidfd_send_signal(self.fd, signal.SIGKILL)
                raise vmtest.Failed(f"qsd {self.pid} did not stop")
        except ProcessLookupError:
            if sig == signal.SIGKILL:
                raise vmtest.Failed("qsd exited before SIGKILL") from None
        finally:
            os.close(self.fd)
            self.fd = -1


def cmdline_cases(t: Suite, img: Path) -> None:
    t.head("命令行约束")
    vu = t.work / "cmdline.sock"
    missing = t.work / "none"

    # 这一组的命令都在启动 guest 之前结束
    with t.case("vhost-user= 和 drive= 不能同时给") as c:
        p = t.start("vmm", t.paths.vmm, "--mode", "linux", "--drive", "id=d0,file=x.img",
                    "--device", "virtio-blk-pci,vhost-user=/x,drive=d0",
                    "--initrd", MAKEFILE, MAKEFILE)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "virtio-blk-pci: vhost-user= takes the disk from the back-end process, "
                     "drive= does not apply")

    with t.case("vhost-user= 不接受 packed=on") as c:
        p = t.start("vmm", t.paths.vmm, "--mode", "linux",
                    "--device", "virtio-blk-mmio,vhost-user=/x,packed=on",
                    "--initrd", MAKEFILE, MAKEFILE)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "virtio-blk-mmio: packed= does not apply to a vhost-user= device")

    with t.case("--device help 写出 vhost-user=") as c:
        p = t.start("help", t.paths.vmm, "--device", "help")
        c.eq("exit code", p.wait(), 0)
        c.match(p.out, r"virtio-blk-pci .*vhost-user=SOCKET")
        c.match(p.out, r"virtio-blk-mmio .*vhost-user=SOCKET")

    with t.case("guest RAM 不是 memfd 时启动报错并给出改法") as c:
        p = t.start("vmm", t.paths.vmm, "--mode", "linux", "--mem", "64M",
                    "--device", f"virtio-blk-pci,vhost-user={missing}",
                    "--initrd", t.paths.initrd, t.paths.vmlinux)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "virtio-blk-pci: a vhost-user device needs guest RAM in shared memory "
                     "(--mem-backend memfd)")

    with t.case("后端没有启动时报错") as c:
        p = t.start("vmm", t.paths.vmm, "--mode", "linux", "--mem", "64M",
                    "--mem-backend", "memfd", "--device", f"virtio-blk-pci,vhost-user={missing}",
                    "--initrd", t.paths.initrd, t.paths.vmlinux)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, f"virtio-blk-pci: cannot connect to the vhost-user back end {missing}: "
                     "No such file or directory")
        c.lacks(p.err.text + p.out.text, "Linux version")

    with t.case("num-queues= 超过后端的队列数时报错") as c:
        backend = OwnBackend(t, img, vu, "--num-queues=2")
        p = t.start("vmm", t.paths.vmm, "--mode", "linux", "--mem", "64M",
                    "--mem-backend", "memfd",
                    "--device", f"virtio-blk-pci,vhost-user={vu},num-queues=3",
                    "--initrd", t.paths.initrd, t.paths.vmlinux)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, f"virtio-blk-pci: 3 queues requested, the vhost-user back end {vu} has 2")
        c.eq("the back end leaves when the VMM gives up", backend.wait_exit(), 0)

    with t.case("后端程序：镜像打不开时不监听") as c:
        p = t.start("backend", BACKEND, f"--socket-path={vu}", f"--blk-file={missing}.img")
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "No such file or directory")
        c.lacks(p.out.text + p.err.text, "listening")

    with t.case("后端程序：缺选项时报错") as c:
        p = t.start("backend", BACKEND, f"--blk-file={img}")
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "one of --socket-path, --fd are required")

    with t.case("后端程序：--print-capabilities 按协议的约定输出 JSON") as c:
        p = t.start("backend", BACKEND, "--print-capabilities")
        c.eq("exit code", p.wait(), 0)
        c.eq("capabilities", json.loads(p.out.text),
             {"type": "block", "features": ["read-only", "blk-file"]})


def data_case(t: Suite, backend_name: str, dev: str, img: Path, vu: Path) -> None:
    with t.case(f"{backend_name} + {dev}：读写、重启后重新交出队列") as c:
        reset_image(img, 64 << 20)
        backend = (OwnBackend(t, img, vu, "--num-queues=4") if backend_name == "vhost-user-blk"
                   else QsdBackend(t, img, vu, 4))
        stats = t.work / f"stats.{backend_name}.{dev.replace(',', '_')}.txt"
        g = t.vmm(f"data-{backend_name}-{dev.replace(',', '_')}", "--mem-backend", "memfd",
                  "--device", f"{dev},vhost-user={vu}",
                  "--exit-stats", str(stats), smp=4, mem="512M")
        nq = g.run("ls -d /sys/block/vda/mq/* | wc -l")
        sectors = g.run("cat /sys/block/vda/size")
        segs = g.run("cat /sys/block/vda/queue/max_segments")
        written = write_sum(g)
        read1 = read_sum(g)
        irqs = g.run("awk '/virtio0/ {for (i = 2; i < 6; i++) s += $i} END {print s}' "
                       "/proc/interrupts")
        info_pci = g.monitor("info pci")
        with g.reboot():
            g.start("reboot -f")
        read2 = read_sum(g)
        rc = g.poweroff()
        if isinstance(backend, OwnBackend):
            c.eq("back end exit code", backend.wait_exit(), 0)
        else:
            backend.stop()
        base = dev.split(",")[0]
        want_sum = image_sum(img)
        irq_count = int(irqs.out.strip()) if irqs.out.strip().isdigit() else None
        c.eq("exit code", rc, 0)
        c.has(g.log, f"{base}: vhost-user back end {vu} (pid {backend.pid})")
        c.eq("queues", nq.out.strip(), "4")
        c.eq("sectors", sectors.out.strip(), "131072")
        c.has(g.log, "guest requested reset via i8042")
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "needs reset")
        c.lacks(g.log, "lost the vhost-user back end")
        c.eq("the image has what the guest wrote", written, want_sum)
        c.eq("the guest reads it back", read1, want_sum)
        c.eq("and after a reboot", read2, want_sum)
        c.true(f"the guest counted {irqs.out.strip()} completions (need >= {2 * BLOCKS})",
               irq_count is not None and irq_count >= 2 * BLOCKS)
        if isinstance(backend, OwnBackend):
            # 一个请求的描述符数不能超过 Queue Size，而后端不知道它是多少，只能按最常见的
            # 128 报上限。本 VMM 的环更大，驱动用的就是后端报的值；环是 128 时较新的驱动会
            # 自己截断，报错了也看不出来
            c.eq("max segments", segs.out.strip(), "126")
        if base != "virtio-blk-pci":
            return
        msgs = msix_sent(info_pci)
        kicks = stat_col(stats, "virtio-blk-pci.bar0", 4)
        c.true(f"bar0 write exits ({kicks}) below a tenth of the completions ({irq_count})",
               kicks is not None and irq_count is not None and kicks * 10 < irq_count)
        if "irqfd=off" in dev:
            c.true(f"every completion was relayed by the VMM ({msgs} messages)",
                   msgs is not None and msgs >= 2 * BLOCKS)
        else:
            c.eq("no MSI-X message went through the VMM", msgs, 0)


def own_tests(t: Suite, img: Path, vu: Path) -> None:
    t.head("自己的后端进程")
    for dev in ("virtio-blk-pci", "virtio-blk-pci,irqfd=off", "virtio-blk-mmio"):
        data_case(t, "vhost-user-blk", dev, img, vu)

    with t.case("--read-only：guest 看到只读磁盘，写不进镜像") as c:
        reset_image(img, 64 << 20, os.urandom(1 << 20))
        before = image_sum(img)
        backend = OwnBackend(t, img, vu, "--read-only")
        g = t.vmm("readonly", "--mem-backend", "memfd",
                  "--device", f"virtio-blk-pci,vhost-user={vu}", mem="256M")
        ro = g.run("cat /sys/block/vda/ro")
        write = g.run("dd if=/dev/zero of=/dev/vda bs=4k count=1 oflag=direct", check=False)
        c.eq("read-only flag", ro.out.strip(), "1")
        c.eq("write refused", write.rc, 1)
        c.eq("the guest reads the image", read_sum(g), before)
        c.eq("exit code", g.poweroff(), 0)
        c.eq("back end exit code", backend.wait_exit(), 0)
        c.eq("the image did not change", image_sum(img), before)


def kill_boot(t: Suite, name: str, img: Path, vu: Path) -> None:
    with t.case(f"{name} 被 kill -9：VMM 指名报错，VM 和别的设备继续工作，重启后没有这块盘") as c:
        backend = OwnBackend(t, img, vu) if name == "vhost-user-blk" else QsdBackend(t, img, vu, 2)
        # 两块盘，另一块由 VMM 自己提供，用来证明别的设备不受影响
        other = t.disk(f"other.{name}.img", 1 << 20)
        pid = backend.pid
        g = t.vmm(f"crash-{name}", "--mem-backend", "memfd",
                  "--device", f"virtio-blk-pci,vhost-user={vu}",
                  "--drive", f"id=o,file={other}", "--device", "virtio-blk-pci,drive=o",
                  smp=2, mem="256M")
        before = g.run("dd if=/dev/vda of=/dev/null bs=4k count=1 iflag=direct 2>/dev/null")
        backend.kill_hard()
        # pidfd 通知进程已退出，不代表 I/O 线程已经处理完断连。要验证掉盘后的
        # I/O，不能等到 reboot 停环时才由 GET_VRING_BASE 发现连接断开。
        g.log.wait("device needs reset: the vhost-user back end is gone")
        g.start("dd if=/dev/vda of=/dev/null bs=4k count=1 iflag=direct 2>/dev/null")
        other_r = g.run("dd if=/dev/urandom of=/dev/vdb bs=4k count=8 oflag=direct 2>/dev/null")
        with g.reboot():
            g.start("reboot -f")
        disks = g.run("ls /sys/block | grep -c '^vd'")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.eq("read before the kill exit code", before.rc, 0)
        c.has(g.log, f"virtio-blk-pci: lost the vhost-user back end {vu} (pid {pid}): "
                     "it closed the connection")
        c.eq("other disk write exit code", other_r.rc, 0)
        c.has(g.log, f"FEATURES_OK refused: the vhost-user back end {vu} is gone")
        c.eq("disks after reboot", disks.out.strip(), "1")
        c.lacks(g.console, "Kernel panic")


def kill_during_reset(t: Suite, img: Path, vu: Path) -> None:
    with t.case("disconnect during GET_VRING_BASE: the guest can finish its reset") as c:
        backend = OwnBackend(t, img, vu)
        g = t.vmm("stop-ring", "--mem-backend", "memfd",
                  "--device", f"virtio-blk-pci,vhost-user={vu}", mem="256M")
        g.run("dd if=/dev/vda of=/dev/null bs=4k count=1 iflag=direct")
        # 空环也要等 GET_VRING_BASE 的回复。等前端确认正在等这条消息再断开，
        # 否则断连可能由 I/O 线程先处理，测不到停环回调里的错误。
        backend.proc.popen.send_signal(signal.SIGSTOP)
        with g.reboot():
            g.start("reboot -f")
            g.log.wait("has not answered GET_VRING_BASE")
            backend.kill_hard()
        c.has(g.log, "closed the connection during GET_VRING_BASE")
        c.has(g.log, "guest requested reset via i8042")
        c.has(g.log, f"FEATURES_OK refused: the vhost-user back end {vu} is gone")
        c.eq("exit code", g.poweroff(), 0)


def crash_tests(t: Suite, img: Path, vu: Path) -> None:
    t.head("后端进程崩溃")
    reset_image(img, 64 << 20)
    kill_boot(t, "vhost-user-blk", img, vu)
    kill_during_reset(t, img, vu)
    if QSD:
        kill_boot(t, "qemu-storage-daemon", img, vu)


def qsd_tests(t: Suite, img: Path, vu: Path) -> None:
    t.head("qemu-storage-daemon 作后端")
    if not QSD:
        t.skip("qemu-storage-daemon 用例", "install qemu-storage-daemon")
        return
    for dev in ("virtio-blk-pci", "virtio-blk-mmio"):
        data_case(t, "qemu-storage-daemon", dev, img, vu)

    # 每秒 40 个请求：八个 dd 的请求在重启那一刻一定还有没做完的。guest 用掉的读
    # 请求很少，限速不影响启动
    with t.case("重启时有在途请求：先等后端做完再停环，之后磁盘照常") as c:
        reset_image(img, 64 << 20, os.urandom(1 << 20))
        backend = QsdBackend(t, img, vu, 2, iops=40)
        g = t.vmm("inflight", "-vv", "--mem-backend", "memfd",
                  "--device", f"virtio-blk-pci,vhost-user={vu}", smp=2, mem="256M")
        # 每个进程各自提交读，重启不等它们结束；到底有没有请求在途由停环日志证明。
        for i in range(8):
            g.start(f"dd if=/dev/vda of=/dev/null bs=64k iflag=direct skip={i * 100} 2>/dev/null")
        with g.reboot():
            g.start("reboot -f")
        head = g.run("dd if=/dev/vda bs=1M count=1 iflag=direct 2>/dev/null | "
                       "sha256sum | cut -c1-64")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.match(g.log, r"ring [01]: the back end finished the last [1-9][0-9]* requests")
        c.lacks(g.log, "needs reset")
        c.lacks(g.log, "lost the vhost-user back end")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.console, "is not a head")
        c.eq("the guest reads the image after the reboot", head.out.strip(),
             sha_file(img, 1 << 20))
        backend.stop()


def qemu_tests(t: Suite, img: Path, vu: Path) -> None:
    t.head("QEMU 使用自己的后端进程")
    if not QEMU or not Path(t.paths.bzimage).is_file():
        t.skip("QEMU 用例", "install qemu-system-x86_64 and build the guest bzImage "
                           "(tools/build_guest_kernel.sh)")
        return
    with t.case("QEMU 的 vhost-user-blk-pci：固件和内核先后协商、读写、重启") as c:
        reset_image(img, 64 << 20)
        backend = OwnBackend(t, img, vu, "--num-queues=2")
        sockets = t.work / "qemu"
        argv = ["qemu-system-x86_64", "-accel", "kvm", "-machine", "q35,memory-backend=m",
                "-cpu", "host", "-smp", "2", "-m", "512", "-nodefaults", "-no-user-config",
                "-display", "none", "-serial", "stdio",
                "-chardev", f"socket,id=agent,path={sockets}.agent,server=on,wait=off",
                "-serial", "chardev:agent",
                "-object", "memory-backend-memfd,id=m,size=512M,share=on",
                "-chardev", f"socket,id=c,path={vu}",
                "-device", "vhost-user-blk-pci,chardev=c,num-queues=2",
                "-append", "console=ttyS0 reboot=k panic=-1",
                "-initrd", t.paths.initrd, "-kernel", t.paths.bzimage]
        g = vmtest.Guest(t, "qemu", argv, sockets)
        nq = g.run("ls -d /sys/block/vda/mq/* | wc -l")
        sectors = g.run("cat /sys/block/vda/size")
        written = write_sum(g)
        read1 = read_sum(g)
        with g.reboot():
            g.start("reboot -f")
        read2 = read_sum(g)
        rc = g.poweroff()
        want_sum = image_sum(img)
        c.eq("exit code", rc, 0)
        c.eq("queues", nq.out.strip(), "2")
        c.eq("sectors", sectors.out.strip(), "131072")
        c.lacks(g.console, "Kernel panic")
        c.eq("the image has what the guest wrote", written, want_sum)
        c.eq("the guest reads it back", read1, want_sum)
        c.eq("and after a reboot", read2, want_sum)
        c.eq("the back end exits cleanly after QEMU", backend.wait_exit(), 0)
        c.lacks(backend.log(), "ERR")


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    vu = t.work / "vu.sock"
    img = t.disk("disk.img", 64 << 20)
    cmdline_cases(t, img)
    own_tests(t, img, vu)
    qsd_tests(t, img, vu)
    qemu_tests(t, img, vu)
    crash_tests(t, img, vu)


def manual_guide() -> None:
    vmtest.guide(
        "后端在 VMM 里和在另一个进程里：谁花 CPU 时间",
        "mkdir -p build/tmp && truncate -s 256M build/tmp/blk.img\n"
        "run() {\n"
        "  rm -f build/tmp/cmp.sock\n"
        "  python3 tests/guest_shell.py --timeout 180 \\\n"
        "    --cmd 'dd if=/dev/vda of=/dev/null bs=4k count=50000 iflag=direct' \\\n"
        "    --host 'for t in /proc/$VMM_PID/task/*; do echo $(cat $t/comm) utime+stime "
        "$(cut -d\" \" -f14,15 $t/stat); done' \\\n"
        "    --host 'for p in $(pgrep vhost-user-blk); do echo back end utime+stime "
        "$(cut -d\" \" -f14,15 /proc/$p/stat); done' \\\n"
        "    --stop 'poweroff -f' -- build/vmm --mode linux --mem 256M "
        "--mem-backend memfd \"$@\" \\\n"
        "    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux | grep -aE 'copied|utime'\n"
        "}\n"
        "run --drive id=d0,file=build/tmp/blk.img --device virtio-blk-pci,drive=d0\n"
        "rm -f build/tmp/vu.sock\n"
        "build/vhost-user-blk --socket-path=build/tmp/vu.sock --blk-file=build/tmp/blk.img &\n"
        "until [ -S build/tmp/vu.sock ]; do sleep 0.1; done\n"
        "run --device virtio-blk-pci,vhost-user=build/tmp/vu.sock",
        "第一次：VMM 的 io 线程的 utime+stime 随请求数增长。\n"
        "第二次：io 线程几乎是 0，同样的开销出现在 back end 那一行，因为处理请求的代码搬到了"
        "另一个进程。\n"
        "吞吐相近：两边跑的是同一份 blk.c，kick 和中断都由内核直接送到")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
