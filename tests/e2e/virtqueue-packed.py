#!/usr/bin/env python3
# tests/e2e/virtqueue-packed.py — virtio-blk/net/rng 在 PCI 和 MMIO 上协商 packed ring：读写校验、环绕、split irqchip、重启后重新协商、网卡双向传输
#
#   packed=on 的 virtio 设备提供 VIRTIO_F_RING_PACKED，没改过的 Linux 驱动
#   协商它，同一组设备代码在 packed ring 上照常工作：
#     PCI 和 MMIO 上的磁盘、熵设备都协商到第 34 位，packed=off 的盘没有
#     磁盘读写由 host 直接核对镜像；几千个请求让环绕过很多圈
#     --kernel-irqchip on 和 split 都通（中断路径不经过 ring 格式，换个放置
#     方式确认没有隐含假设）
#     reboot -f 之后重新协商 packed，复位前写的数据还在
#     网卡两个方向传随机数据比对哈希
#     vdpa= 的设备不接受 packed=，在创建 VM 之前报错
#
# 环的解析、wrap 计数、乱序完成、批量发布、event suppression 和各种畸形环
# 由单元测试 virtqueue_packed_test 验证（含和 split 的差分），任意环内容由
# fuzz suite 的 virtqueue target 覆盖；transport 上的特性提供和非 2 的幂
# Queue Size 由 virtio_pci_test 验证。
#
# 判据的来源：
#   /sys/bus/virtio/devices/*/features 是驱动协商结果，第 n 个字符是第 n 位
#   （Linux drivers/virtio/virtio.c 的 features_show），第 34 位是
#   VIRTIO_F_RING_PACKED（VirtIO 1.3 第 6 章）。

import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmnet import sha256
from vmtap import Tap
from vmtest import Case, Guest, Netns, Suite

# 容量各不相同，guest 按容量认盘。split 盘留着 packed 的默认值，和显式启用的两块盘对照。
DISKS = {"p": (32, "pci", True), "m": (48, "mmio", True), "s": (64, "pci", False)}
PARENT = {"pci": r"0000:[0-9a-f:.]+", "mmio": r"LNRO0005:\d+"}


def command_line(t: Suite) -> None:
    with t.case("packed= 是布尔属性") as c:
        c.parse_error("packed", "--device", "virtio-rng-pci,packed=maybe")
    # vDPA 设备自己决定 ring 格式；不存在的节点也先报 packed=，说明检查在打开设备之前。
    for dev in ("virtio-blk-pci", "virtio-net-mmio"):
        spec = f"{dev},vdpa=/nonexistent,packed=on"
        with t.case(f"--device {spec} 在打开 vDPA 设备之前报错") as c:
            err = c.parse_error("packed= does not apply to a vdpa= device", "--device", spec)
            c.lacks(err, "/nonexistent")


def device(c: Case, g: Guest, path: str, kind: int, bus: str, packed: bool) -> None:
    c.eq(f"{path} device ID", g.out(f"cat {path}/device"), f"0x{kind:04x}")
    c.eq(f"{path} packed", g.out(f"cat {path}/features")[34], "1" if packed else "0")
    c.match(g.out(f"basename $(readlink -f {path}/..)"), f"^{PARENT[bus]}$")


def probe(c: Case, g: Guest) -> dict[str, str]:
    # 设备 ID 2 是块设备、4 是熵设备。每次启动都按容量定位，避免两个 PCI 盘的协商结果对调也通过。
    # 还要按总线枚举结果数盘：多出同容量的设备时，按容量建的字典只会保留最后一块。
    ids = g.out("cat /sys/bus/virtio/devices/virtio*/device").splitlines()
    c.eq("virtio block devices", ids.count("0x0002"), len(DISKS))
    sizes = g.out('for b in /sys/block/vd*; do echo "$b $(cat $b/size)"; done')
    by_size = {int(size): path for path, size in (s.split() for s in sizes.splitlines())}
    disks = {}
    for name, (mib, bus, packed) in DISKS.items():
        path = by_size[mib * 2048]
        device(c, g, f"{path}/device", 2, bus, packed)
        disks[name] = f"/dev/{Path(path).name}"
    rng = g.out("for v in /sys/bus/virtio/devices/*; do if [ $(cat $v/device) = 0x0004 ]; then echo $v; fi; done")
    device(c, g, rng, 4, "pci", True)
    return disks


def disk_case(t: Suite, mode: str, g: Guest) -> None:
    with t.case(f"[{mode}] PCI 与 MMIO 上的 packed 盘、packed 熵设备和一块 split 盘，读写后重启") as c:
        digests = {}
        for name, dev in probe(c, g).items():
            g.run("dd if=/dev/urandom of=/tmp/a bs=64k count=64")
            g.run(f"dd if=/tmp/a of={dev} bs=64k oflag=direct")
            g.run(f"dd if={dev} of=/tmp/b bs=64k count=64 iflag=direct")
            g.run("cmp /tmp/a /tmp/b")
            # 每次 direct 读都是一个请求，3000 次足够让队列绕很多圈。
            g.run(f"dd if={dev} of=/dev/null bs=4k count=3000 iflag=direct")
            digests[name] = sha256(g, "cat /tmp/a")
        c.eq("entropy bytes", g.out("set -o pipefail; dd if=/dev/hwrng bs=512 count=8 | wc -c"), "4096")
        with g.reboot():
            g.start("reboot -f")
        for name, dev in probe(c, g).items():
            c.eq(f"{name} after reset", sha256(g, f"dd if={dev} bs=64k count=64 iflag=direct"), digests[name])
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "a virtqueue is broken")
        for name, digest in digests.items():
            with (t.work / f"{mode}-{name}.img").open("rb") as image:
                c.eq(f"{name} on host", hashlib.sha256(image.read(4 << 20)).hexdigest(), digest)


def auto_tests(t: Suite) -> None:
    ready = t.setup()
    command_line(t)
    if not ready:
        return
    guests = {}
    for mode in ("on", "split"):
        args = []
        for name, (mib, bus, packed) in DISKS.items():
            path = t.disk(f"{mode}-{name}.img", mib << 20)
            options = ",packed=on" if packed else ""
            args.extend(("--drive", f"id={name},file={path}", "--device", f"virtio-blk-{bus},drive={name}{options}"))
        guests[mode] = t.vmm(mode, "--kernel-irqchip", mode, *args, "--device", "virtio-rng-pci,packed=on", mem="512M")
    nets = {bus: Tap(t, bus, f"virtio-net-{bus},packed=on") for bus in PARENT} if Netns.usable() else {}
    for mode, g in guests.items():
        disk_case(t, mode, g)
    if not nets:
        t.skip("virtio-net packed=on", "unprivileged user namespaces are disabled")
    for bus, m in nets.items():
        with t.case(f"virtio-net-{bus} packed=on") as c:
            device(c, m.g, "/sys/class/net/eth0/device", 1, bus, True)
            m.up()
            m.ping(c)
            m.download(c)
            m.upload(c)
            c.eq("exit code", m.g.poweroff(), 0)
            c.lacks(m.g.log, "a virtqueue is broken")
            c.lacks(m.g.console, "Kernel panic")


def manual_guide() -> None:
    vmtest.guide("split 和 packed 的每次 I/O exit 与吞吐对比",
                 r"""python3 tests/blk_fio.py --devices virtio-blk-pci --dev-props packed=off --dev-props packed=on \
  --rw randread --depths 1,32""",
                 """两行的 dev_exits 都接近 0：通知经 ioeventfd、中断经 irqfd。
kvm_exits 和 irqs 两种格式应当相当：协商了 EVENT_IDX 时 packed 用 DESC 只请求一次 kick、
一次中断，和 split 的 avail_event / used_event 等价；packed 明显偏多说明通知抑制没起作用。
IOPS 的差别通常在多次运行的波动以内。""")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
