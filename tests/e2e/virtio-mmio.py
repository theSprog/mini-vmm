#!/usr/bin/env python3
# tests/e2e/virtio-mmio.py — virtio-blk/net/rng 挂到 MMIO：经 DSDT 或内核命令行发现、读写校验、电平与边沿中断、ioeventfd、split irqchip、重启
#
#   virtio-blk / virtio-net / virtio-rng 的设备代码不变，挂到 MMIO transport
#   上（--device virtio-*-mmio），没改过的 Linux virtio_mmio 驱动经 DSDT 或
#   内核命令行找到它们，和挂在 PCI 上的同类设备用同一个设备驱动：
#     读写的数据由 host 直接核对镜像；网卡两个方向传随机数据比对哈希
#     ACPI 描述的设备用 IOAPIC 20 起的脚、电平触发；命令行描述的用 ISA
#     IRQ、边沿触发；两种中断控制器放置方式（--kernel-irqchip on/split）都通
#     ioeventfd=on 时队列通知不再退出到用户态
#     reboot -f 之后两种发现方式都重新探测，数据还在
#     vdpa= 的磁盘挂在 MMIO 上：中断经本进程转发，数据照样正确
#
# 寄存器语义、访问宽度、InterruptACK 之后补边沿、地址和中断线的分配由单元
# 测试 virtio_mmio_test 验证；DSDT 里的 Device 由 boot_tables_test 检查、
# tables suite 交给 iasl 反汇编。
#
# 判据的来源：
#   exit 次数：exit-stats 按设备记用户态 MMIO exit。MMIO 设备的中断处理每次
#     读一次 InterruptStatus、写一次 InterruptACK，所以读和写的 exit 都和
#     完成中断差不多多；队列通知另外再加一次写。写减读的差就是通知的次数：
#     ioeventfd=on 时它远小于完成中断，off 时和完成中断相当。

import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
import vmvdpa
from vmnet import sha256
from vmtap import Tap
from vmtest import ROOT, Case, Guest, Netns, Suite

# 容量各不相同，guest 按容量认盘，不能靠探测次序。
DISKS = {"a": (32, r"LNRO0005:00"), "c": (48, r"virtio-mmio\.0"), "p": (64, r"0000:00:0[0-9a-f]\.0")}
ACPI = "virtio-blk-mmio,drive=a"
CMDLINE = "virtio-blk-mmio,drive=c,discovery=cmdline"
IRQ = "awk '/virtio0/ {print $2}' /proc/interrupts"


def command_line(t: Suite) -> None:
    with t.case("discovery= 只认 acpi 和 cmdline") as c:
        c.parse_error("discovery=dsdt: expected acpi or cmdline",
                      "--device", "virtio-rng-mmio,discovery=dsdt")
    # 中断必须经过本进程更新 InterruptStatus，MMIO 设备没有 irqfd 属性。
    with t.case("irqfd= 不属于 MMIO 设备") as c:
        c.parse_error("unknown property 'irqfd' (valid: ", "--device", "virtio-rng-mmio,irqfd=on")
    with t.case("最多 4 个 virtio-mmio 设备，第 5 个在启动前报错") as c:
        args = ["--device", "virtio-rng-mmio"] * 4 + ["--device", "virtio-rng-mmio,discovery=cmdline"]
        dummy = ROOT / "Makefile"
        p = t.start("limit", *t.vmm_argv(args, initrd=str(dummy), kernel=str(dummy)))
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "virtio-rng-mmio: at most 4 virtio-mmio devices are supported")
        c.lacks(p.err, "entering guest")


def disks(c: Case, g: Guest, names: str) -> dict[str, str]:
    sizes = g.out('for b in /sys/block/vd*; do echo "$b $(cat $b/size)"; done')
    by_size = {int(size): path for path, size in (s.split() for s in sizes.splitlines())}
    result = {}
    for name in names:
        mib, parent = DISKS[name]
        path = by_size[mib * 2048]
        c.eq(name, g.out(f"basename $(readlink {path}/device/driver)"), "virtio_blk")
        c.match(g.out(f"basename $(readlink -f {path}/device/..)"), f"^{parent}$")
        result[name] = f"/dev/{Path(path).name}"
    return result


def round_trip(g: Guest, dev: str, kib: int) -> None:
    g.run(f"dd if=/dev/urandom of=/tmp/a bs={kib}k count={4096 // kib}")
    g.run(f"dd if=/tmp/a of={dev} bs={kib}k oflag=direct")
    g.run(f"dd if={dev} of=/tmp/b bs={kib}k count={4096 // kib} iflag=direct")
    g.run("cmp /tmp/a /tmp/b")


def shutdown(c: Case, g: Guest) -> None:
    c.eq("exit code", g.poweroff(), 0)
    c.lacks(g.console, "Kernel panic")


def mixed(t: Suite, mode: str, g: Guest) -> None:
    with t.case(f"[{mode}] 两种发现方式的 virtio-blk-mmio、virtio-rng-mmio 和 virtio-blk-pci 并存") as c:
        digests = {}
        for name, dev in disks(c, g, "acp").items():
            round_trip(g, dev, 64)
            digests[name] = sha256(g, "cat /tmp/a")
        c.match(g.out("cat /sys/class/misc/hw_random/rng_current"), r"^virtio_rng\.[0-9]$")
        c.eq("entropy bytes", g.out("set -o pipefail; dd if=/dev/hwrng bs=512 count=8 | wc -c"), "4096")
        irqs = g.out("cat /proc/interrupts")
        # ACPI 描述的两个设备用电平触发，命令行描述的那个用边沿触发。
        for pin, trigger in ((20, "fasteoi"), (22, "fasteoi"), (6, "edge")):
            c.match(irqs, rf"^ +{pin}: +[1-9]\d* +IO-APIC +{pin}-{trigger} +virtio")
        shutdown(c, g)
        # 等三块盘都写完、VMM 退出再核对镜像，才能发现后一次写把别的盘也改了。
        for name, digest in digests.items():
            with (t.work / f"{mode}-{name}.img").open("rb") as image:
                c.eq(f"{name} on host", hashlib.sha256(image.read(4 << 20)).hexdigest(), digest)
        c.has(g.log, "virtio-blk-mmio: virtio-mmio at 0xfeb00000, GSI 20 (ACPI)")
        c.has(g.log, "virtio-blk-mmio: virtio-mmio at 0xfeb01000, IRQ 6 (kernel command line)")
        c.has(g.log, "virtio-rng-mmio: virtio-mmio at 0xfeb02000, GSI 22 (ACPI)")
        c.has(g.console, "virtio_mmio.device=0x1000@0xfeb01000:6")


def ioeventfd(t: Suite, fp: str, g: Guest) -> None:
    with t.case(f"ioeventfd={fp}：读 500 次，比较 MMIO 写 exit 和完成中断") as c:
        g.run("dd if=/dev/vda of=/dev/null bs=4k count=500 iflag=direct")
        irqs = int(g.out(IRQ))
        shutdown(c, g)
        stats = (t.work / f"{fp}.stats").read_text()
        row, = [s.split() for s in stats.splitlines() if s.split()[:1] == ["virtio-blk-mmio"]]
        reads, writes = map(int, row[2:4])
        counts = f"completions {irqs}, MMIO exits: reads {reads}, writes {writes}"
        c.true(counts, irqs >= 500)
        if fp == "on":
            c.has(g.log, "virtio-blk-mmio: virtio-mmio at 0xfeb00000, GSI 20 (ACPI), queue notifications via ioeventfd")
            c.true(counts, (writes - reads) * 10 < irqs)
        else:
            c.has(g.log, "queue notifications via MMIO exits")
            c.true(counts, (writes - reads) * 10 >= irqs * 9)


def reset(t: Suite, g: Guest) -> None:
    with t.case("reboot -f 之后两种发现方式都重新探测，读回复位前写的数据") as c:
        for name, dev in disks(c, g, "ac").items():
            sectors = DISKS[name][0] * 2048
            g.run(f"echo mark{sectors} | dd of={dev} bs=512 count=1 conv=sync oflag=direct")
        g.run("sync")
        with g.reboot():
            g.start("reboot -f")
        for name, dev in disks(c, g, "ac").items():
            sector = f"mark{DISKS[name][0] * 2048}\n".encode().ljust(512, b"\0")
            c.eq(name, sha256(g, f"dd if={dev} bs=512 count=1 iflag=direct"), hashlib.sha256(sector).hexdigest())
        shutdown(c, g)
        c.eq("registrations", g.console.text.count("virtio-mmio: Registering device virtio-mmio.0 at 0xfeb01000"), 2)


def auto_tests(t: Suite) -> None:
    ready = t.setup()
    command_line(t)
    if not ready:
        return

    def drives(prefix: str, names: str) -> list[str]:
        args = []
        for name in names:
            path = t.disk(f"{prefix}-{name}.img", DISKS[name][0] << 20)
            args.extend(("--drive", f"id={name},file={path}"))
        return args

    guests = {mode: t.vmm(mode, "--kernel-irqchip", mode, *drives(mode, "acp"), "--device", ACPI,
                          "--device", CMDLINE, "--device", "virtio-rng-mmio", "--device", "virtio-blk-pci,drive=p",
                          mem="512M") for mode in ("on", "split")}
    notify = {fp: t.vmm(f"notify-{fp}", "--drive", f"id=e,file={t.disk(fp + '.img', 16 << 20)}",
                        "--device", f"virtio-blk-mmio,drive=e,ioeventfd={fp}", "--exit-stats", t.work / f"{fp}.stats")
              for fp in ("on", "off")}
    reboot = t.vmm("reset", *drives("reset", "ac"), "--device", ACPI, "--device", CMDLINE)
    for mode, g in guests.items():
        mixed(t, mode, g)

    # 两台网卡 guest 各需 512 MiB，等混合设备用例退出再启动，整组不超过 2 GiB。
    nets = {disc: Tap(t, disc, f"virtio-net-mmio,discovery={disc}")
            for disc in ("acpi", "cmdline")} if Netns.usable() else {}
    node = vmvdpa.acquire(t, "vdpa-blk0")
    if node:
        with t.case(f"vdpa={node} 的 virtio-blk-mmio：中断经本进程转发，读写一致") as c:
            g = t.vmm("vdpa", "--mem-backend", "memfd", "--device", f"virtio-blk-mmio,vdpa={node}")
            round_trip(g, "/dev/vda", 4)
            irqs = int(g.out(IRQ))
            c.true(f"completions: {irqs}", irqs >= 2048)
            shutdown(c, g)
    else:
        t.skip("vdpa= 的磁盘挂在 MMIO 上", f"no usable vdpa-blk0; {vmvdpa.SETUP}")
    for fp, g in notify.items():
        ioeventfd(t, fp, g)
    reset(t, reboot)
    if not nets:
        t.skip("virtio-net-mmio", "unprivileged user namespaces are disabled")
    for disc, m in nets.items():
        with t.case(f"virtio-net-mmio discovery={disc}") as c:
            path = "/sys/class/net/eth0/device"
            c.eq("driver", m.g.out(f"basename $(readlink {path}/driver)"), "virtio_net")
            c.eq("parent", m.g.out(f"basename $(readlink -f {path}/..)"),
                 "LNRO0005:00" if disc == "acpi" else "virtio-mmio.0")
            m.up()
            m.ping(c)
            m.download(c)
            m.upload(c)
            shutdown(c, m.g)


def manual_guide() -> None:
    vmtest.guide("和 virtio-blk-pci 对比每次 I/O 的 exit",
                 r"""truncate -s 64M /tmp/m.img
for t in pci mmio; do
  python3 tests/guest_shell.py --timeout 120 \
    --cmd 'dd if=/dev/vda of=/dev/null bs=4k count=20000 iflag=direct' --stop 'poweroff -f' \
    -- build/vmm --mode linux --mem 256M --drive id=d,file=/tmp/m.img --device virtio-blk-$t,drive=d \
       --exit-stats /tmp/stats-$t.txt --initrd build/initramfs.cpio.gz guest-kernel/vmlinux >/dev/null
  grep virtio-blk /tmp/stats-$t.txt
done""",
                 """pci 那一行的读写 exit 只有初始化时的几十次：通知经 ioeventfd，中断经 MSI-X 和 irqfd。
mmio 那一行读和写各有两万左右：每个完成中断都要读一次 InterruptStatus、写一次
InterruptACK，这两次访问必须由本进程回答。dd 的吞吐 mmio 那一行更低。""")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
