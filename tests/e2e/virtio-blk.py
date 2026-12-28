#!/usr/bin/env python3
# tests/e2e/virtio-blk.py — virtio-blk：多队列各自中断，读写、fstrim、write zeroes 由 host 核对镜像，后端出错后恢复，从 /dev/vda 启动，整机复位
#
#   没改过的 Linux virtio_blk 驱动绑上 virtio-blk-pci：
#     --smp 4 时 4 个队列，各用自己的中断向量，各自的计数在涨
#     读写、flush、discard（fstrim 之后镜像的占用变小）、write zeroes 的结果
#     由 host 直接核对镜像；后端出错时 guest 收到 I/O 错误并继续可用
#     从 /dev/vda 启动；整机复位后重新探测；pci=nomsi 时退回 INTx
#
# 判据的来源：请求格式、检查、落盘时机和分批由单元测试 virtio_blk_test 验证；
# 数据的生产者和校验者分处 VMM 两侧，LBA、长度或方向弄错都对不上。和 AHCI 的 exit
# 次数与吞吐对比见人工指引。

import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Suite, host
from disk_share import check_upload, root_image, sha_file


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")

    cases = [
        ("virtio-blk-pci", "missing property 'drive'"),
        ("virtio-blk-pci,drive=d0,num-queues=0", "property 'num-queues' must be an integer in 1..32"),
        ("virtio-blk-pci,drive=d0,num-queues=33", "property 'num-queues' must be an integer in 1..32"),
        ("virtio-blk-pci,drive=d0,queues=2", "unknown property 'queues' (valid: "),
    ]
    for spec, message in cases:
        with t.case(f"--device {spec} 在创建 VM 之前报错") as c:
            c.parse_error(message, "--drive", "id=d0,file=x.img", "--device", spec,
                          both_streams=True)


def queue_tests(t: Suite) -> None:
    t.head("多队列")

    disk = t.disk("q.img", 64 << 20)
    g = t.vmm("queues", "--drive", f"id=q0,file={disk}",
              "--device", "virtio-blk-pci,drive=q0", smp=4, mem="512M")
    with t.case("--smp 4：4 个硬件队列，每个 CPU 映射到一个，各有自己的 MSI-X 向量") as c:
        c.eq("queues", g.out("ls -d /sys/block/vda/mq/* | wc -l"), "4")
        c.eq("cpus", g.out("nproc"), "4")
        mapping = g.out("cat /sys/block/vda/mq/*/cpu_list").split()
        c.eq("cpu map", sorted(mapping), list("0123"))
        irqs = g.out("grep -a virtio0 /proc/interrupts")
        # 从 mq/N/cpu_list 找到使用队列 N 的 CPU，在它上面直读，检查对应的向量。
        for n in range(4):
            c.match(irqs, rf"PCI-MSIX-0000:00:01\.0 +{n + 1}-edge +virtio0-req\.{n}$")
            awk = (f"awk '/virtio0-req\\.{n}$/ {{for (i=2; i<6; i++) s += $i}} "
                   "END {print s+0}' /proc/interrupts")
            before = int(g.out(awk))
            g.run(f"set -e; c=$((1 << $(cat /sys/block/vda/mq/{n}/cpu_list))); i=0; "
                  "while [ $i -lt 40 ]; do taskset $c dd if=/dev/vda of=/dev/null bs=4k "
                  "skip=$((i * 64)) count=1 iflag=direct 2>/dev/null; i=$((i + 1)); done")
            after = int(g.out(awk))
            c.true(f"queue {n}: interrupts {before} -> {after}", after >= before + 40)
        c.eq("nr_requests", g.out("cat /sys/block/vda/queue/nr_requests"), "256")
        c.eq("max_segments", g.out("cat /sys/block/vda/queue/max_segments"), "254")
        c.eq("serial", g.out("cat /sys/block/vda/serial"), "q0")
        c.eq("exit code", g.poweroff(), 0)
        c.has(g.log, "virtio-blk: drive q0 (131072 sectors), 4 queues")

    g2 = t.vmm("queues2", "--drive", f"id=q0,file={disk}",
               "--device", "virtio-blk-pci,drive=q0,num-queues=2", smp=4, mem="512M")
    with t.case("num-queues=2：两个硬件队列") as c:
        nq2 = g2.run("ls -d /sys/block/vda/mq/* | wc -l")
        rc2 = g2.poweroff()
        c.eq("exit code", rc2, 0)
        c.eq("queues", nq2.out.strip(), "2")


# d0 由 host 准备、guest 只读挂载后读；d1 由 guest mkfs 并写入，host 核对。数据
# 的生产者和校验者分处 VMM 两侧，LBA、长度或方向弄错都对不上
def data_tests(t: Suite) -> None:
    t.head("guest 读写磁盘，host 核对镜像")

    src = t.work / "src"
    src.mkdir()
    blob = src / "blob"
    blob.write_bytes(os.urandom(4 << 20))
    blob_sha = sha_file(blob)
    d0 = t.work / "d0.img"
    host("mke2fs", "-q", "-F", "-t", "ext2", "-d", src, d0, "64M")
    d0_sha = sha_file(d0)
    d1 = t.disk("d1.img", 32 << 20)

    g = t.vmm("data", "--drive", f"id=d0,file={d0},readonly=on",
              "--device", "virtio-blk-pci,drive=d0",
              "--drive", f"id=d1,file={d1}", "--device", "virtio-blk-pci,drive=d1",
              smp=2, mem="512M")
    with t.case("读：只读盘整盘直读和文件内容都与 host 的镜像一致") as c:
        g.run("mkdir -p /m1 /m2 && mount -o ro -t ext2 /dev/vda /m1")
        c.eq("read-only flags", g.out("cat /sys/block/vda/ro /sys/block/vdb/ro").split(), ["1", "0"])
        raw = g.out("dd if=/dev/vda bs=1M iflag=direct 2>/dev/null | sha256sum")
        c.eq("raw read sha", raw.split()[0], d0_sha)
        c.eq("file read sha", g.sha_file("/m1/blob"), blob_sha)

    wr_sha = ""
    with t.case("写：mkfs 之后写入文件，卸载时的 flush 到达后端，全程没有 I/O 错误") as c:
        g.run("mkfs.ext2 /dev/vdb >/dev/null && mount -t ext2 /dev/vdb /m2")
        g.run("dd if=/dev/urandom of=/m2/up bs=1M count=8")
        wr_sha = g.sha_file("/m2/up")
        g.run("umount /m2 && umount /m1")
        c.eq("exit code", g.poweroff(), 0)
        c.match(g.log, r"drive d0: read [1-9][0-9]* ops [0-9]+ bytes, "
                       r"write 0 ops 0 bytes, [0-9]+ flushes, 0 errors")
        c.match(g.log, r"drive d1: read [0-9]+ ops [0-9]+ bytes, "
                       r"write [1-9][0-9]* ops [0-9]+ bytes, [1-9][0-9]* flushes, 0 errors")

    with t.case("host 用 debugfs 取出的文件与 guest 写的一致，e2fsck 无错") as c:
        check_upload(c, d1, wr_sha, 8 << 20)


def zeroes_tests(t: Suite) -> None:
    t.head("write zeroes")

    z = t.disk("z.img", 16 << 20)
    z.write_bytes(os.urandom(16 << 20))
    before = t.work / "z.before"
    before.write_bytes(z.read_bytes())
    host("sync", z)
    b0 = os.stat(z).st_blocks
    g = t.vmm("zeroes", "--drive", f"id=z0,file={z}",
              "--device", "virtio-blk-pci,drive=z0", mem="512M")
    # 两段各清 2 MiB：punch 允许释放空间（virtio 请求带 UNMAP），zero 要求保留分配
    with t.case("zero 保留 host 上的分配，punch 释放它") as c:
        g.run("blkzero zero /dev/vda $((4 * 1048576)) $((2 * 1048576)) && sync")
        host("sync", z)
        b1 = os.stat(z).st_blocks
        g.run("blkzero punch /dev/vda $((8 * 1048576)) $((2 * 1048576)) && sync")
        c.eq("exit code", g.poweroff(), 0)
        b2 = os.stat(z).st_blocks
        c.match(g.log, r"drive z0: discard 0 ops 0 bytes, "
                       r"write zeroes [1-9][0-9]* ops 4194304 bytes")
        c.true(f"image blocks: {b0}, after zero {b1}, after punch {b2}",
               b1 >= b0 and b1 - b2 >= 4000)

    with t.case("两段都读出全 0，其余数据原样不变") as c:
        now, old = z.read_bytes(), before.read_bytes()
        outside = [(0, 4), (6, 8), (10, 16)]
        zeroed = [(4, 6), (8, 10)]
        c.true("ranges outside the zeroed ones changed",
               all(now[a << 20:b << 20] == old[a << 20:b << 20] for a, b in outside))
        c.true("zeroed ranges are not all zero",
               all(now[a << 20:b << 20] == bytes((b - a) << 20) for a, b in zeroed))


def discard_tests(t: Suite) -> None:
    t.head("discard")

    img = t.disk("t.img", 64 << 20)
    g = t.vmm("discard", "--drive", f"id=t0,file={img}",
              "--device", "virtio-blk-pci,drive=t0", mem="512M")
    with t.case("fstrim：丢弃到达后端，镜像在 host 上的占用变小") as c:
        g.run("set -e; mkfs.ext2 /dev/vda >/dev/null; mkdir -p /m; mount -t ext2 /dev/vda /m")
        g.run("set -e; dd if=/dev/urandom of=/m/big bs=1M count=48 2>/dev/null; sync")
        full = os.stat(img).st_blocks
        # 先写满再删除，fstrim 让 ext2 把空闲块丢弃，镜像在 host 上的占用应当降下来。
        # 缩小多少取决于 host 文件系统的分配方式，所以只要求比写满时少一半以上
        fstrim = g.run("set -e; rm /m/big; sync; fstrim -v /m")
        g.run("set -e; echo keep > /m/keep; umount /m")
        rc = g.poweroff()
        after = os.stat(img).st_blocks
        c.eq("exit code", rc, 0)
        c.match(fstrim.out, r"/m: [1-9][0-9]+ bytes trimmed")
        c.match(g.log, r"drive t0: discard [1-9][0-9]* ops [1-9][0-9]* bytes")
        c.true(f"image blocks: {full} before fstrim, {after} after",
               full > 0 and after * 2 < full)

    with t.case("丢弃之后文件系统完好，没有丢掉还在用的数据") as c:
        host("e2fsck", "-fn", img)
        c.eq("kept file", host("debugfs", "-R", "cat /keep", img), b"keep\n")


# guest 运行中 host 把镜像截短，读后半段时后端报错：请求的状态是 IOERR，
# guest 得到 I/O 错误，设备照常服务后面的请求
def error_tests(t: Suite) -> None:
    t.head("后端出错")

    img = t.disk("e.img", 64 << 20)
    g = t.vmm("error", "--drive", f"id=e0,file={img}",
              "--device", "virtio-blk-pci,drive=e0", mem="512M")
    with t.case("读出错：guest 报 I/O error，之后的读照常完成，设备没有要求复位") as c:
        pre = g.run("dd if=/dev/vda of=/dev/null bs=1M count=4 iflag=direct 2>/dev/null")
        os.truncate(img, 32 << 20)
        bad = g.run("dd if=/dev/vda of=/dev/null bs=4k skip=12288 count=1 "
                      "iflag=direct 2>/dev/null", check=False)
        ok = g.run("dd if=/dev/vda bs=4k count=1 iflag=direct 2>/dev/null | wc -c")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.eq("first read exit code", pre.rc, 0)
        c.match(g.console, r"I/O error, dev vda, sector 98304")
        c.eq("failed read exit code", bad.rc, 1)
        c.eq("read after the error", ok.out.strip(), "4096")
        c.match(g.log, r"drive e0: read [0-9]+ ops [0-9]+ bytes, "
                       r"write 0 ops 0 bytes, [0-9]+ flushes, 1 errors")
        c.lacks(g.log, "needs reset")


# rdinit 指向不存在的路径，内核转去挂 root=。
def root_tests(t: Suite) -> None:
    t.head("从 /dev/vda 启动")

    root = root_image(t, "minivmm-disk-root")

    g = t.vmm("root", "--drive", f"id=r0,file={root}",
              "--device", "virtio-blk-pci,drive=r0",
              append="root=/dev/vda rdinit=/nonexistent init=/init", smp=2, mem="512M")
    with t.case("root=/dev/vda：内核从 virtio 盘挂根，init 和 shell 来自磁盘") as c:
        disk_root = g.run("cat /disk-root")
        mounts = g.run("grep -a ' / ' /proc/mounts")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.match(g.console, r"VFS: Mounted root \(ext2 filesystem\) on device [0-9]+:0\.")
        c.eq("marker on the disk", disk_root.out.strip(), "minivmm-disk-root")
        c.match(mounts.out, r"^/dev/root / ext2 rw")
        c.has(g.log, "guest requested poweroff via ACPI S5")


# 复位发生在设备用过之后：队列、feature 协商和中断都要回到初始状态，驱动才能
# 重新探测
def reset_tests(t: Suite) -> None:
    t.head("整机复位")

    img = t.disk("s.img", 32 << 20)
    g = t.vmm("reset", "--drive", f"id=s0,file={img}",
              "--device", "virtio-blk-pci,drive=s0", smp=4, mem="512M")
    with t.case("reboot -f 之后 4 个队列重新可用，读回复位前写的数据") as c:
        g.run("set -e; echo marker > /tmp/m; dd if=/tmp/m of=/dev/vda bs=512 count=1 conv=sync "
              "oflag=direct 2>/dev/null; sync")
        with g.reboot():
            g.start("reboot -f")
        again = g.run("dd if=/dev/vda bs=512 count=1 iflag=direct 2>/dev/null | head -c 6")
        nq = g.run("ls -d /sys/block/vda/mq/* | wc -l")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.eq("data written before reset", again.out.strip(), "marker")
        c.eq("queues", nq.out.strip(), "4")
        c.lacks(g.console, "Kernel panic")


def nomsi_tests(t: Suite) -> None:
    t.head("没有 MSI-X")

    img = t.disk("n.img", 32 << 20)
    g = t.vmm("nomsi", "--drive", f"id=n0,file={img}",
              "--device", "virtio-blk-pci,drive=n0", append="pci=nomsi", smp=2, mem="512M")
    with t.case("pci=nomsi：所有队列共用 INTx，读数据照常") as c:
        rd = g.run("dd if=/dev/vda of=/dev/null bs=1M count=8 iflag=direct 2>/dev/null")
        irqs = g.run("grep -a virtio0 /proc/interrupts")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.eq("read exit code", rd.rc, 0)
        c.match(irqs.out, r"IO-APIC +[0-9]+-fasteoi +virtio0")
        c.lacks(irqs.out, "PCI-MSIX")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    cmdline_cases(t)
    if not setup:
        return
    queue_tests(t)
    data_tests(t)
    discard_tests(t)
    zeroes_tests(t)
    error_tests(t)
    root_tests(t)
    reset_tests(t)
    nomsi_tests(t)


def manual_guide() -> None:
    vmtest.guide(
        "和 AHCI 对比每次 I/O 的 exit 次数与吞吐",
        "ARCH_DISTRO_BASELINE=1 BASELINE_RUNS=blk ./tests/e2e/arch-distro.sh -a",
        "同一镜像、同一 fio 负载下 ahci 和 virtio-blk 两组行，队列深度 1 和 32")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
