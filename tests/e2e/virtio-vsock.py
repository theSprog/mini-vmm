#!/usr/bin/env python3
# tests/e2e/virtio-vsock.py — AF_VSOCK：guest 与 host 互相发起连接、双向传输，一个连接停住不影响别的，几百个连接、进程被杀、连着时复位之后不剩连接和 fd，PCI 与 MMIO
#
#   没改过的 Linux AF_VSOCK 和 virtio transport，guest 里用普通的 socket API：
#     guest 和 host 互相发起连接，两个方向同时传随机数据，比对哈希；没有人监听时被拒绝
#     流控：一个连接的 host 一端只发不收，停下的只有它自己，别的连接照样能用，之后一个
#       字节也不少
#     资源：几百个连接、两边的进程被杀掉、达到连接数上限、连着时整机复位，之后设备里没
#       有剩下的连接，VMM 打开的 fd 数和开始时相同，对方都看到连接关闭
#     PCI 与 MMIO，split 与 packed virtqueue
#
# 判据的来源：内容由 guest 和 host 两边的 sha256 核对；包头的每个字段、额度的计算和回绕、
# 协议错误、超时由单元测试 virtio_vsock_test 验证；和 unix socket 之间的握手、关闭由
# vsock_uds_test 验证。

import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import monitor_client
import vmtest
from vmm_counters import count_fds
from vmsock import PEER, XFER, listening, transfer
from vmtest import Guest, Suite

FDS_TIMEOUT = 10.0      # 只兜底泄漏


def fds_idle(g: Guest, mon: monitor_client.Conn) -> int:
    """Wait until the device has no connections, return the number of fds the VMM has open."""
    # 关闭一个连接要两边各说一次，进程退出时还没有做完；做完的标志是连接数为 0。mon 从头到尾是
    # 同一个连接：每次新建的话，VMM 关掉它的时刻不定，会混进 fd 数里
    deadline = time.monotonic() + FDS_TIMEOUT
    while True:
        body, end = mon.command("info vsock")
        text = "\n".join(body)
        if end != "OK":
            raise vmtest.Failed(f"info vsock: {end or 'connection closed'}")
        if "connections 0," in text:
            return count_fds(g)
        if time.monotonic() >= deadline:
            raise vmtest.Failed(f"{g.name}: connections did not drain in {FDS_TIMEOUT:g} s: {text}")
        time.sleep(0.05)


def cmdline_cases(t: Suite) -> None:
    with t.case("guest-cid=2 是保留的") as c:
        c.refuses("property 'guest-cid' must be an integer in 3..4294967294",
                  "--device", f"virtio-vsock-pci,guest-cid=2,uds-path={t.work / 'c'}")
    with t.case("guest-cid=4294967295 是保留的") as c:
        c.refuses("property 'guest-cid' must be an integer in 3..4294967294",
                  "--device", f"virtio-vsock-pci,guest-cid=4294967295,uds-path={t.work / 'c'}")
    with t.case("两个属性都必须写") as c:
        c.refuses("missing property 'uds-path'", "--device", "virtio-vsock-pci,guest-cid=3")
    with t.case("uds-path 后面要放得下 _<端口>") as c:
        c.refuses("uds-path must be 1 to 96 bytes",
                  "--device", f"virtio-vsock-pci,guest-cid=3,uds-path=/tmp/{'a' * 100}")
    path = t.work / "file"
    path.write_text("keep\n")
    with t.case("uds-path 是普通文件时不覆盖它") as c:
        c.refuses("exists and is not a socket",
                  "--device", f"virtio-vsock-pci,guest-cid=3,uds-path={path}")
        c.eq("file content after the refused start", path.read_text(), "keep\n")


def pci_cases(t: Suite, g: Guest, s: Path, d: Path, down: Path) -> None:
    with t.case("guest 和 host 互相发起连接，两个方向同时传 4 MiB") as c:
        transfer(c, g, s, d, down)
        c.has(g.log, f"virtio-vsock-pci: guest CID 42, host side at {s}")
        c.lacks(g.console, "Kernel panic")

    with t.case("没有人监听的端口、别的 CID：连接被拒绝") as c:
        refused = t.start("refused", PEER, "connect", s, 9999, "--once")
        c.eq("refused connect exit code", refused.wait(), 3)
        c.has(refused.out, "PEER-REFUSED")
        r = g.run("vsock connect 2 9999 < /dev/null", check=False)
        c.eq("connect to an unlistened port", r.rc, 1)
        c.has(r.err, "vsock: connect: Connection reset by peer")
        r = g.run("vsock connect 9 5000 < /dev/null", check=False)
        c.eq("connect to another CID", r.rc, 1)

    with t.case("流控：一个连接停住时别的连接照样能用，停住的数据一个字节也不少") as c:
        g.start("vsock echo 80")
        stall = t.start("stall", PEER, "stall", s, 80)
        c.eq("stall exit code", stall.wait(), 0)
        c.match(stall.out, r"^PEER-STALL after [0-9]+ KiB")
        c.has(stall.out, "PEER-OTHER works")
        c.has(stall.out, "PEER-DRAINED intact")

    mon = monitor_client.Conn(g.monitor_path, vmtest.RUN_TIMEOUT)
    t.on_exit(mon.close)
    base = 0
    with t.case("500 个连接、两边各 50 个连接时 guest 的进程被杀掉：没有剩下连接和 fd") as c:
        base = fds_idle(g, mon)
        churn = t.start("churn", PEER, "churn", s, 80, 500)
        c.eq("churn exit code", churn.wait(), 0)
        c.has(churn.out, "PEER-CHURN 500 connections, 0 bad")
        hold_in = listening(t, "hold-in", "hold-in", s, 5002, 50)
        hold_out = t.start("hold-out", PEER, "hold-out", s, 80, 50)
        hold_out.out.wait(r"^PEER-HOLDING 50$")
        held = g.start("vsock hold 2 5002 50")
        held.out.wait(r"^held 50$")
        g.run("killall -9 vsock")
        held.wait(check=False)
        c.eq("hold-in exit code", hold_in.wait(), 0)
        c.eq("hold-out exit code", hold_out.wait(), 0)
        c.eq("fds after the guest processes were killed", fds_idle(g, mon), base)

    with t.case("连接数上限：第 257 个被拒绝，前面的关闭之后全部收回") as c:
        many = listening(t, "many", "hold-in", s, 5003, 256)
        r = g.run("vsock hold 2 5003 300", check=False)
        c.eq("connections held", r.out.strip(), "held 256")
        c.eq("hold exit code past the limit", r.rc, 1)
        c.eq("hold-in exit code", many.wait(), 0)
        c.eq("fds after the limit", fds_idle(g, mon), base)

    with t.case("连着时整机复位：对方都看到关闭，没有剩下连接和 fd，新的连接正常") as c:
        hold_in = listening(t, "in2", "hold-in", s, 5004, 20)
        g.start("vsock echo 80")
        held = g.start("vsock hold 2 5004 20")
        held.out.wait(r"^held 20$")
        hold_out = t.start("out2", PEER, "hold-out", s, 80, 20)
        hold_out.out.wait(r"^PEER-HOLDING 20$")
        with g.reboot():
            g.start("reboot -f")
        c.eq("hold-in exit code", hold_in.wait(), 0)
        c.eq("hold-out exit code", hold_out.wait(), 0)
        c.has(hold_in.out, "PEER-RELEASED 20")
        c.has(hold_out.out, "PEER-RELEASED 20")
        g.start("vsock echo 80")
        c.eq("fds after the reset", fds_idle(g, mon), base)
        again = t.start("again", PEER, "churn", s, 80, 40)
        c.eq("churn after the reset exit code", again.wait(), 0)
        c.has(again.out, "PEER-CHURN 40 connections, 0 bad")

    with t.case("VMM 退出时删除 socket 文件") as c:
        c.eq("exit code", g.poweroff(), 0)
        c.true(f"{s} still exists", not s.exists())


def mmio_case(t: Suite, g: Guest, s: Path, d: Path, down: Path) -> None:
    with t.case("MMIO transport 和 packed virtqueue：双向传输和流控") as c:
        transfer(c, g, s, d, down)
        g.start("vsock echo 80")
        stall = t.start("stall", PEER, "stall", s, 80)
        c.eq("stall exit code", stall.wait(), 0)
        c.has(stall.out, "PEER-OTHER works")
        c.has(stall.out, "PEER-DRAINED intact")
        c.lacks(g.console, "Kernel panic")
        c.eq("exit code", g.poweroff(), 0)


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    t.head("命令行约束")
    cmdline_cases(t)
    if not setup:
        return
    pci_dir, mmio_dir = t.work / "pci", t.work / "mmio"
    pci_dir.mkdir()
    mmio_dir.mkdir()
    pci_sock, mmio_sock = pci_dir / "v", mmio_dir / "v"
    down = t.work / "down"
    down.write_bytes(os.urandom(XFER))
    pci = t.vmm("pci", "--device", f"virtio-vsock-pci,guest-cid=42,uds-path={pci_sock}",
                mem="512M", smp=2)
    mmio = t.vmm("mmio", "--device", f"virtio-vsock-mmio,guest-cid=43,uds-path={mmio_sock},packed=on",
                 mem="512M")
    t.head("virtio-vsock-pci")
    pci_cases(t, pci, pci_sock, pci_dir, down)
    t.head("virtio-vsock-mmio")
    mmio_case(t, mmio, mmio_sock, mmio_dir, down)


def manual_guide() -> None:
    vmtest.guide("guest 没有网卡时从 host 进去",
                 "./build/vmm --mode linux --mem 512M --device virtio-vsock-pci,guest-cid=3,"
                 "uds-path=/tmp/v.sock --initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
                 "    在 guest 里：vsock listen 5000\n"
                 "    在 host 上：socat - UNIX-CONNECT:/tmp/v.sock，然后输入 CONNECT 5000",
                 "host 收到 OK <端口号>，之后两边输入的内容出现在对方那里；host 一侧按 Ctrl-D，guest 的命令结束")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
