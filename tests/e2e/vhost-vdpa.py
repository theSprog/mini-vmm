#!/usr/bin/env python3
# tests/e2e/vhost-vdpa.py — vhost-vdpa 后端的 virtio-net/blk：feature 与配置取自 vDPA 设备、数据环回与读写校验、kick 与中断不经用户态、重启后重新协商
#
#   virtio-net-pci / virtio-blk-pci 加 vdpa=/dev/vhost-vdpa-N 时，设备的
#   feature、配置空间和数据路径都来自 vDPA 设备：guest 的驱动和它直接对话，
#   kick 经 ioeventfd、中断经 irqfd 由内核接力，数据路径上没有用户态 exit；
#   guest 复位（reboot）之后重新协商，设备照常工作
#
# 设备是内核的 vDPA 模拟器（vdpa_sim）：网卡把发出的帧原样送回，磁盘是一块
# 内存盘。它们要 root 创建、重启后消失，由 tools/setup_vdpa.sh 建好并交给
# 普通用户；不在或打不开时 guest 用例 SKIP 并给出这条命令。
#
# 判据的来源：
#   数据：磁盘写随机数据、direct I/O 读回比对，重启后再读一遍（内存盘的内容
#     不随设备复位消失）；网卡用 tools/guest/ethloop 发帧、收回逐字节比对。
#   MAC 用 vdpa 工具从内核读取，容量按 vdpa_sim_blk 的固定大小核对。
#   绕过用户态：info pci 的 MSI-X 消息数只数 VMM 自己发的。中断由内核经
#     irqfd 直接注入时它保持 0，而 guest 数到的完成中断有成百上千；irqfd=off
#     时中断改由 I/O 线程中转，消息数随之增长，是对照组。kick 同理看
#     exit-stats 里 bar0 的写 exit：只有初始化时写 common cfg 的那些，远少于
#     完成中断。
#
# 控制路径的次序（队列在 DRIVER_OK 之前交给设备、复位时转发、call eventfd
# 跟着 MSI-X 屏蔽切换）由单元测试 vdpa_test 验证。

import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
import vmvdpa
from vmm_counters import msix_messages
from vmnet import sha256
from vmtest import Case, Guest, Suite

# 逐次做 4 KiB direct I/O，每次都要等完成中断，因此重启前后的计数应各自至少达到读请求数。
BLOCKS, FRAMES = 2048, 2000
SHARED = ("--mem-backend", "memfd")


def refused(c: Case, message: str, *args: str) -> None:
    t = c.suite
    p = t.start("vmm", *t.vmm_argv(args, mem="64M"))
    c.eq("exit code", p.wait(), 1)
    c.has(p.err, message)
    c.lacks(p.out, "Linux version")


def command_line(t: Suite) -> None:
    with t.case("vdpa= 和 netdev=、mac= 不能同时给") as c:
        c.parse_error("virtio-net-pci: vdpa= takes the NIC from the vDPA device, netdev=, "
                       "mac=, rss= and hash= do not apply",
                    "--device", "virtio-net-pci,vdpa=/dev/null,mac=52:54:00:00:00:01")
    with t.case("vdpa= 和 drive=、num-queues= 不能同时给") as c:
        c.parse_error("virtio-blk-pci: vdpa= takes the disk from the vDPA device, "
                      "drive=, vhost-user= and num-queues= do not apply",
                      "--device", "virtio-blk-pci,vdpa=/dev/null,num-queues=2")
    # 匿名私有内存交给 use_va 的设备时 vhost-vdpa 不报错、映射却是空的，所以要在打开设备前拒绝。
    with t.case("guest RAM 不是 memfd 时启动报错并给出改法") as c:
        refused(c, "virtio-blk-pci: a vDPA device needs guest RAM in shared memory (--mem-backend memfd)",
                "--device", "virtio-blk-pci,vdpa=/dev/vhost-vdpa-none")
    with t.case("设备节点打不开时启动报错") as c:
        refused(c, "virtio-net-pci: cannot open /dev/vhost-vdpa-none: No such file or directory",
                *SHARED, "--device", "virtio-net-pci,vdpa=/dev/vhost-vdpa-none")
    with t.case("--device help 写出 vdpa=") as c:
        p = t.start("help", t.paths.vmm, "--device", "help")
        c.eq("exit code", p.wait(), 0)
        for kind in ("net", "blk"):
            c.match(p.out, f"virtio-{kind}-pci .*vdpa=/dev/vhost-vdpa-N")


def shutdown(c: Case, g: Guest, device: str) -> None:
    c.eq("exit code", g.poweroff(), 0)
    c.has(g.log, f"{device}: vDPA device")
    c.has(g.log, "guest requested reset via i8042")
    c.has(g.log, "guest requested poweroff via ACPI S5")
    c.lacks(g.console, "Kernel panic")
    c.lacks(g.log, "needs reset")


def disk(t: Suite, node: str, irqfd: str, g: Guest) -> None:
    irqs = "awk '/virtio0-req/ {s += $2} END {print s}' /proc/interrupts"
    read = f"dd if=/dev/vda bs=4k count={BLOCKS} iflag=direct"
    with t.case(f"virtio-blk-pci,vdpa={node},irqfd={irqfd}：读写、重启后重新协商、数据还在") as c:
        # vdpa_sim_blk 的容量固定为 128 MiB，guest 从配置空间的 capacity 读到扇区数。
        c.eq("sectors", g.out("cat /sys/block/vda/size"), "262144")
        g.run(f"dd if=/dev/urandom of=/tmp/a bs=4k count={BLOCKS}")
        g.run("dd if=/tmp/a of=/dev/vda bs=4k oflag=direct")
        g.run(f"{read} of=/tmp/b && cmp /tmp/a /tmp/b")
        digest = sha256(g, "cat /tmp/a")
        before = int(g.out(irqs))
        first = msix_messages(g, "virtio-blk-pci")
        with g.reboot():
            g.start("reboot -f")
        c.eq("sha256 after reset", sha256(g, read), digest)
        after = int(g.out(irqs))
        sent = msix_messages(g, "virtio-blk-pci")
        shutdown(c, g, "virtio-blk-pci")
        stats = (t.work / irqfd).read_text()
        bar, = [line.split() for line in stats.splitlines() if line.split()[:1] == ["virtio-blk-pci.bar0"]]
        writes = int(bar[3])
        c.true(f"completions: {before}, {after}", min(before, after) >= BLOCKS)
        c.true(f"BAR0 writes: {writes}, completions: {before}", writes * 10 < before)
        if irqfd == "on":
            c.eq("MSI-X via VMM", (first, sent), (0, 0))
        else:
            c.true(f"relayed {sent} of {before}+{after} completions", sent >= before + after)


def network(t: Suite, node: str, mac: str, g: Guest) -> None:
    with t.case(f"virtio-net-pci,vdpa={node}：MAC 来自设备、环回帧逐字节比对、重启后重新协商") as c:
        for boot in range(2):
            if boot:
                with g.reboot():
                    g.start("reboot -f")
            c.eq("MAC", g.out("cat /sys/class/net/eth0/address"), mac)
            g.run("ip link set eth0 up")
            result = g.out(f"ethloop eth0 {FRAMES}").splitlines()
            c.eq("successful loop rounds", result.count(f"ETHLOOP-ok-{FRAMES}-bad-0-lost-0"), 1)
            irq = int(g.out("awk '/virtio0-input/ {s += $2} END {print s}' /proc/interrupts"))
            c.true("no receive interrupts", irq > 0)
            c.eq("MSI-X via VMM", msix_messages(g, "virtio-net-pci"), 0)
        shutdown(c, g, "virtio-net-pci")


def auto_tests(t: Suite) -> None:
    ready = t.setup()
    command_line(t)
    if not ready:
        return
    blk = vmvdpa.acquire(t, "vdpa-blk0")
    net = vmvdpa.acquire(t, "vdpa-net0")

    def boot(irqfd: str) -> Guest:
        return t.vmm(f"blk-{irqfd}", *SHARED, "--device", f"virtio-blk-pci,vdpa={blk},irqfd={irqfd}",
                     "--exit-stats", t.work / irqfd)

    first = boot("on") if blk else None
    nic = None
    mac = ""
    if net:
        with t.case("vDPA 设备的类型和前端不符时启动报错") as c:
            refused(c, "virtio-blk-pci: the vDPA device has virtio device ID 1, this device type needs 2",
                    *SHARED, "--device", f"virtio-blk-pci,vdpa={net}")
        cfg = t.start("config", "vdpa", "-j", "dev", "config", "show", "vdpa-net0")
        mac = json.loads(cfg.out.text)["config"]["vdpa-net0"].get("mac") if cfg.wait() == 0 else None
        if mac and mac != "00:00:00:00:00:00":
            nic = t.vmm("net", *SHARED, "--device", f"virtio-net-pci,vdpa={net}")
        else:
            t.skip("vdpa_sim 网卡收发", f"vdpa-net0 has no MAC address: {vmvdpa.SETUP}")
    else:
        t.skip("vdpa_sim 网卡用例", f"vdpa-net0 missing or not accessible: {vmvdpa.SETUP}")
    if blk and first:
        disk(t, blk, "on", first)
        disk(t, blk, "off", boot("off"))
    else:
        t.skip("vdpa_sim 磁盘用例", f"vdpa-blk0 missing or not accessible: {vmvdpa.SETUP}")
    if net and nic and mac:
        network(t, net, mac, nic)


def manual_guide() -> None:
    vmtest.guide("vDPA 磁盘与用户态 virtio-blk 的 exit、VMM CPU 时间和吞吐对比",
                 r"""sudo tools/setup_vdpa.sh
D=/dev/$(basename /sys/bus/vdpa/devices/vdpa-blk0/vhost-vdpa-*)
mkdir -p build/tmp && truncate -s 128M build/tmp/blk.img
for dev in "virtio-blk-pci,vdpa=$D" "virtio-blk-pci,drive=d0 --drive id=d0,file=build/tmp/blk.img"; do
  rm -f build/tmp/cmp.sock
  python3 tests/guest_shell.py --timeout 180 \
    --cmd 'dd if=/dev/vda of=/dev/null bs=4k count=20000 iflag=direct' \
    --cmd 'dd if=/dev/zero of=/dev/vda bs=4k count=20000 oflag=direct' \
    --host 'python3 tests/monitor_client.py --timeout 10 build/tmp/cmp.sock "info pci"' \
    --host 'for t in /proc/$VMM_PID/task/*; do echo $(cat $t/comm) utime+stime $(cut -d" " -f14,15 $t/stat); done' \
    --stop 'poweroff -f' -- build/vmm --mode linux --mem 256M --mem-backend memfd \
    --device $dev --monitor build/tmp/cmp.sock --exit-stats build/tmp/cmp.txt \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux | grep -aE 'copied|messages sent|utime'
  grep virtio-blk-pci.bar0 build/tmp/cmp.txt
done""",
                 """bar0 的写 exit 两边一样，只有初始化的几十次：用户态后端同样经 ioeventfd 收 kick，vCPU 不退出。
vDPA 的请求和中断全在内核里，messages sent 是 0。用户态后端每个请求一条消息（经 irqfd 写出），CPU 时间随请求数增长。
吞吐只作参考：vdpa_sim 在内核线程里逐个拷贝，不代表硬件 vDPA 的性能""")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
