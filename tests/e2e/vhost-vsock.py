#!/usr/bin/env python3
# tests/e2e/vhost-vsock.py — virtio-vsock 的收发队列交给 host 内核：AF_VSOCK 对端、不唤醒 I/O 线程、SEQPACKET、CID 冲突、复位、MMIO
#
#   同一组步骤分别用 vhost=off（本进程处理，host 一侧是 unix socket）和 vhost=on（host 内核
#   处理，host 一侧是 AF_VSOCK socket）跑：guest 里的命令一个字都不改，看到的设备相同，数
#   据完整；vhost=on 时 VMM 的 I/O 线程不为传输醒来，也不自己发中断
#   vhost=on 特有的：SOCK_SEQPACKET 保留记录边界；同一个 CID 只能有一台 guest；几百个连
#   接、进程被杀、连着时整机复位之后对方都看到连接关闭，新的连接正常
#   PCI 与 MMIO，以及关掉 irqfd 和 ioeventfd
#
# 判据的来源：guest 和 host 两侧的内容用 sha256 核对；vhost=off 与 vhost=on 协商到的
# feature 只差 SEQPACKET 一位；I/O 线程的唤醒次数取自 /proc/PID/task/*/status 的
# voluntary_ctxt_switches，中断是否经过 VMM 取自 info pci 的 MSI-X 消息数。
# 交给内核的参数、复位时换实例的次序、环坏掉之后的处理由单元测试 vhost_vsock_test 验证。

import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmm_counters import count_fds, io_wakeups
import vmsock
from vmsock import PEER, XFER, listening
from vmtest import Case, Guest, Suite

BULK_MIB = 64
# CID 和 AF_VSOCK 的端口号整台 host 共用，按进程号取，同时跑的几份才不会撞上
CID = 1000000 + os.getpid()
PORT = 1000000 + os.getpid() * 10


def transfer(c: Case, g: Guest, addr: object, d: Path, down: Path) -> vmtest.Result:
    """Both directions start once, each with 4 MiB at the same time."""
    # Linux UAPI 的 VIRTIO_ID_VSOCK 是 19；两种后端都必须由同一种 guest 驱动识别。
    c.eq("virtio device ID", int(g.out("cat /sys/bus/virtio/devices/virtio0/device"), 0), 19)
    vmsock.transfer(c, g, addr, d, down, port=PORT, timeout=20)
    refused = g.run(f"vsock connect 2 {PORT + 9} < /dev/null", check=False)
    c.eq("connect to an unlistened port", refused.rc, 1)
    return refused


# 从 host 往 guest 传 BULK_MIB MiB，前后各记一次 I/O 线程的唤醒次数
def bulk(c: Case, t: Suite, g: Guest, addr: object, bulk_file: Path) -> tuple[int, str, str]:
    """Send BULK_MIB from the host; return I/O wakeups and the monitor's info vsock and info pci."""
    guest_reads = g.start("vsock listen 5010 < /dev/null | wc -c > /tmp/bulk")
    before = io_wakeups(g)
    p = t.start("bulk", PEER, "connect", addr, 5010, "--send", bulk_file)
    c.eq("bulk connect exit code", p.wait(), 0)
    after = io_wakeups(g)
    guest_reads.wait()
    c.eq("bytes through the bulk connection", g.out("cat /tmp/bulk"), str(BULK_MIB << 20))
    vsock_info = g.monitor("info vsock")
    return after - before, vsock_info, g.monitor("info pci")


def compare_off(t: Suite, down: Path, bulk_file: Path) -> tuple[str, int] | None:
    d = t.work / "off"
    d.mkdir()
    addr = t.work / "v"
    g = t.vmm("off", "--device", f"virtio-vsock-pci,uds-path={addr},guest-cid={CID}", mem="512M", smp=2)
    with t.case("vhost=off：双向传输完整") as c:
        features = g.out("cat /sys/bus/virtio/devices/virtio0/features")
        transfer(c, g, addr, d, down)
        wakeups, _, _ = bulk(c, t, g, addr, bulk_file)
        c.eq("exit code", g.poweroff(), 0)
        return features, wakeups
    return None


def compare_on(t: Suite, down: Path, bulk_file: Path) -> tuple[str, int, str] | None:
    d = t.work / "on"
    d.mkdir()
    addr = f"cid:{CID}"
    g = t.vmm("on", "--device", f"virtio-vsock-pci,vhost=on,guest-cid={CID}", mem="512M", smp=2)
    name = "vhost=on：同样的 guest 命令，host 一侧换成 AF_VSOCK socket，双向传输完整，没人监听时被拒绝"
    with t.case(name) as c:
        features = g.out("cat /sys/bus/virtio/devices/virtio0/features")
        refused = transfer(c, g, addr, d, down)
        wakeups, vsock_info, pci_info = bulk(c, t, g, addr, bulk_file)
        c.has(g.log, f"guest CID {CID}, packets handled by vhost-vsock")
        c.has(refused.err, "vsock: connect: Connection reset by peer")
        c.has(vsock_info, f"virtio-vsock-pci: guest-cid {CID}, handled by vhost-vsock")
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.console, "Kernel panic")
        return features, wakeups, pci_info
    return None


def compare_cases(t: Suite, down: Path, bulk_file: Path) -> None:
    t.head("同一组步骤，vhost=off 与 vhost=on")
    off = compare_off(t, down, bulk_file)
    on = compare_on(t, down, bulk_file)
    if off is None or on is None:
        return  # 传输失败的用例已经报告，缺少一边的测量值不能比较。
    off_features, off_io = off
    on_features, on_io, on_pci_info = on
    # feature 按位排成一行，第 1 位（从 0 数）是 SEQPACKET，只有内核实现了它
    with t.case("guest 协商到的 feature 只差 SEQPACKET 一位") as c:
        c.true("feature strings are present", bool(off_features) and bool(on_features))
        c.eq("features other than SEQPACKET",
             off_features[:1] + "0" + off_features[2:], on_features[:1] + "0" + on_features[2:])
        c.eq("SEQPACKET bit", off_features[1:2] + on_features[1:2], "01")
    name = (f"传 {BULK_MIB} MiB 期间 I/O 线程醒来 {on_io} 次（vhost=off 时 {off_io} 次），"
            "中断全部由 KVM 直接注入")
    # 用户态实现每批包、每次补 buffer 都要醒，这里只要求十倍
    with t.case(name) as c:
        c.true(f"want {on_io} * 10 < {off_io}", 0 <= on_io * 10 < off_io)
        c.match(on_pci_info, r"virtio-vsock-pci: MSI-X .*messages sent 0")


def vhost_cases(t: Suite, down: Path) -> None:
    t.head("vhost=on：连接的数量和生命周期")
    d = t.work / "more"
    d.mkdir()
    addr = f"cid:{CID}"
    g = t.vmm("more", "--device", f"virtio-vsock-pci,vhost=on,guest-cid={CID}", mem="512M", smp=2)
    fds_before = None
    with t.case("流控：一个连接停住时别的连接照样能用，停住的数据一个字节也不少") as c:
        transfer(c, g, addr, d, down)
        g.start("vsock echo 80")
        g.start("vsock echo-records 81")
        stall = t.start("stall", PEER, "stall", addr, 80)
        c.eq("stall exit code", stall.wait(), 0)
        lines = stall.out.text.splitlines()
        c.true(f"stall output has three lines: {lines}", len(lines) == 3)
        c.match(lines[0] if lines else "", r"^PEER-STALL after [0-9]+ KiB$")
        c.eq("the other connection and the drained bytes", lines[1:],
             ["PEER-OTHER works", "PEER-DRAINED intact"])

    with t.case("SOCK_SEQPACKET：300 条长度不同的记录，边界和内容都不变") as c:
        records = t.start("records", PEER, "records", addr, 81, 300)
        c.eq("records exit code", records.wait(), 0)
        c.eq("records result", records.out.text.strip(), "PEER-RECORDS 300, 0 bad")

    with t.case("同一个 CID 的第二台 guest 启动报错") as c:
        second = t.start("second", *t.vmm_argv(["--device", f"virtio-vsock-pci,guest-cid={CID},vhost=on"]))
        c.eq("second VMM exit code", second.wait(), 1)
        c.has(second.err, f"guest CID {CID} is already in use on this host")

    with t.case("500 个连接；两边各 50 个连接时 guest 的进程被杀掉，host 都看到关闭") as c:
        fds_before = count_fds(g)
        churn = t.start("churn", PEER, "churn", addr, 80, 500)
        c.eq("churn exit code", churn.wait(), 0)
        c.eq("churn result", churn.out.text.strip(), "PEER-CHURN 500 connections, 0 bad")
        hold_in = listening(t, "hold-in", "hold-in", addr, PORT + 1, 50, timeout=20)
        hold_out = t.start("hold-out", PEER, "hold-out", addr, 80, 50)
        hold_out.out.wait(r"^PEER-HOLDING 50$")
        held = g.start(f"vsock hold 2 {PORT + 1} 50")
        held.out.wait(r"^held 50$")
        g.run("killall -9 vsock")
        c.eq("vsock hold killed by SIGKILL", held.wait(check=False).rc, 128 + 9)
        c.eq("connections held", held.out.text.strip(), "held 50")
        c.eq("hold-in exit code", hold_in.wait(timeout=20), 0)
        c.eq("hold-out exit code", hold_out.wait(timeout=20), 0)
        for peer in (hold_in, hold_out):
            c.eq(f"{peer.name} released", peer.out.text.splitlines().count("PEER-RELEASED 50"), 1)

    with t.case("连着时整机复位：host 都看到关闭，VMM 的 fd 没有变多，新的连接正常") as c:
        hold_in = listening(t, "in2", "hold-in", addr, PORT + 2, 20, timeout=20)
        g.start("vsock echo 80")
        held = g.start(f"vsock hold 2 {PORT + 2} 20")
        held.out.wait(r"^held 20$")
        hold_out = t.start("out2", PEER, "hold-out", addr, 80, 20)
        hold_out.out.wait(r"^PEER-HOLDING 20$")
        with g.reboot():
            g.start("reboot -f")
        c.eq("hold-in exit code", hold_in.wait(timeout=20), 0)
        c.eq("hold-out exit code", hold_out.wait(timeout=20), 0)
        for name, p in (("in2", hold_in), ("out2", hold_out)):
            lines = [line for line in p.out.text.splitlines() if line == "PEER-RELEASED 20"]
            c.eq(f"{name} released", lines, ["PEER-RELEASED 20"])
        g.start("vsock echo 80")
        c.eq("fd count after reboot", count_fds(g), fds_before)
        again = t.start("again", PEER, "churn", addr, 80, 40)
        c.eq("churn after reset exit code", again.wait(), 0)
        c.eq("churn after reset result", again.out.text.strip(),
             "PEER-CHURN 40 connections, 0 bad")
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.log, "needs reset")


def variant_cases(t: Suite, down: Path) -> None:
    t.head("别的 transport 和通知路径")
    for name, case_name, device in (
        ("mmio", "MMIO transport：双向传输完整", "virtio-vsock-mmio,vhost=on"),
        ("slow", "irqfd=off,ioeventfd=off：通知和中断经过 VMM 中转，双向传输完整",
         "virtio-vsock-pci,vhost=on,irqfd=off,ioeventfd=off"),
    ):
        d = t.work / name
        d.mkdir()
        addr = f"cid:{CID}"
        g = t.vmm(name, "--device", f"{device},guest-cid={CID}", mem="512M", smp=2)
        with t.case(case_name) as c:
            transfer(c, g, addr, d, down)
            c.eq("exit code", g.poweroff(), 0)


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")
    with t.case("vhost=on 时没有 uds-path") as c:
        c.refuses("uds-path= does not apply with vhost=on", "--device",
                  f"virtio-vsock-pci,guest-cid=3,vhost=on,uds-path={t.work / 'c'}")
    with t.case("vhost=on 不能和 packed=on 一起用") as c:
        c.refuses("vhost-vsock only implements split virtqueues", "--device",
                  "virtio-vsock-pci,guest-cid=3,vhost=on,packed=on")


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    cmdline_cases(t)
    try:
        fd = os.open("/dev/vhost-vsock", os.O_RDWR)
        os.close(fd)
    except OSError:
        t.skip("vhost-vsock 用例",
               "cannot open /dev/vhost-vsock: load the vhost_vsock module and give this user "
               "read-write access")
        return
    down = t.work / "down"
    down.write_bytes(os.urandom(XFER))
    bulk_file = t.work / "bulk"
    with open(bulk_file, "wb") as f:
        f.truncate(BULK_MIB << 20)
    compare_cases(t, down, bulk_file)
    vhost_cases(t, down)
    variant_cases(t, down)


def manual_guide() -> None:
    vmtest.guide("host 的程序直接连 guest",
                 "./build/vmm --mode linux --mem 512M --device virtio-vsock-pci,guest-cid=42,vhost=on "
                 "--initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
                 "    在 guest 里：vsock listen 5000\n"
                 "    在 host 上：socat - VSOCK-CONNECT:42:5000",
                 "两边输入的内容出现在对方那里；guest 里执行 reboot -f 时 socat 报连接被重置")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
