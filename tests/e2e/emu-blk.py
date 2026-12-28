#!/usr/bin/env python3
# tests/e2e/emu-blk.py — --drive 磁盘后端，AHCI 控制器的探测与端口枚举
#
#   --drive 磁盘后端的命令行约束
#   AHCI 控制器：Linux ahci 驱动探测、端口枚举、链路建立、INTx
#   ATA 命令：IDENTIFY、DMA 读写、FLUSH，host 侧核对镜像；从盘启动
#
# 判据的来源：后端的参数、引用、加锁和读写由单元测试 blockdev_test 验证，HBA 寄存器
# 语义由 ahci_test 验证；这里验证真实的 vmm 程序把它们接进了命令行，以及 guest 里
# 没改过的 Linux ahci 驱动认得这个控制器。数据的生产者和校验者分处 VMM 两侧，两边
# 的判据都是 sha256，中间任何一处 LBA、PRD 或方向弄错都对不上。

import hashlib
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Suite, host
from disk_share import check_upload, root_image, sha_file

SERIAL64 = str(vmtest.ROOT / "build" / "serial64.bin")


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")

    with t.case("--drive 只能和 --mode linux 一起用") as c:
        p = t.start("vmm", t.paths.vmm, "--mode", "long64", "--drive", "id=d0,file=x.img", SERIAL64)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--drive requires --mode linux")

    def refused(name: str, args: list[str], message: str) -> None:
        with t.case(name) as c:
            c.parse_error(message, *args, both_streams=True)

    refused("没有控制器引用的 --drive 是错误", ["--drive", "id=d0,file=x.img"],
            "--drive id=d0,file=x.img: not used by any --device "
            "(a disk controller needs drive=d0)")
    refused("--drive 的属性名拼错：启动前报错并列出合法属性",
            ["--drive", "id=d0,flie=x.img"],
            "--drive id=d0,flie=x.img: unknown property 'flie' (valid: ")
    refused("--drive 只支持 raw 格式", ["--drive", "id=d0,file=x.img,format=qcow2"],
            "unsupported format 'qcow2' (only raw)")
    refused("两个 --drive 用了同一个 id",
            ["--drive", "id=d0,file=a.img", "--drive", "id=d0,file=b.img"],
            "--drive id=d0,file=b.img: duplicate id 'd0' "
            "(also used by --drive id=d0,file=a.img)")


def probe_cases(t: Suite) -> None:
    t.head("AHCI 控制器：探测与端口枚举")

    disk = t.disk("disk.img", 64 << 20)
    # 控制器也有 MSI capability，pci=nomsi 让 guest 不申请 MSI，这次启动验证的
    # 是 INTx 这条路（MSI 由 pci-msi suite 验证）
    g = t.vmm("probe", "--drive", f"id=d0,file={disk}", "--device", "ahci,drive=d0",
              "--exit-stats", "-", append="pci=nomsi", mem="512M")
    dmesg = irq = ""
    with t.case("guest 启动并正常关机") as c:
        dmesg = g.out("dmesg")
        irq = g.out("awk '/ahci/ {print $2}' /proc/interrupts")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "stopped with error")

    # 驱动按 class 010601 绑定，打印的是它从 VS、CAP、PI 读出的值
    with t.case("ahci 驱动绑定，CAP/PI/VS 被如实读出") as c:
        c.has(g.log, "pci 00:01.0 ahci [1234:0003] class 010601")
        c.has(dmesg, "ahci 0000:00:01.0: AHCI vers 0001.0301, 32 command slots, 6 Gbps, SATA mode")
        c.has(dmesg, "ahci 0000:00:01.0: 6/6 ports implemented (port mask 0x3f)")
        c.has(dmesg, "ahci 0000:00:01.0: flags: 64bit ncq clo only pio")
        c.has(dmesg, "ata6: SATA max UDMA/133 abar m8192@0xc0000000 port 0xc0000380 irq 17")

    # COMRESET 之后 libata 读 SStatus：有盘的端口 DET=3、Gen3、active，
    # 空端口收不到 COMINIT，停在 0
    with t.case("端口枚举：端口 0 链路建立，端口 1-5 没有设备") as c:
        c.has(dmesg, "ata1: SATA link up 6.0 Gbps (SStatus 133 SControl 300)")
        for n in range(2, 7):
            c.has(dmesg, f"ata{n}: SATA link down (SStatus 0 SControl 300)")

    # 命令完成经 PxIS -> IS -> INTx 到 IOAPIC 17 号脚
    with t.case("命令完成产生 INTx 中断，寄存器访问经 BAR5") as c:
        c.match(irq, r"^[1-9][0-9]*$")
        c.lacks(g.log, "MSI enabled")
        c.match(g.log, r"^  ahci\.bar5 +MMIO +[1-9][0-9]* +[1-9][0-9]*$")


def trace_counts(path: Path, addresses: tuple[str, ...]) -> dict[str, int]:
    counts = dict.fromkeys(addresses, 0)
    for line in path.read_text().splitlines():
        fields = line.split()
        if len(fields) >= 4 and fields[3] == "W4" and fields[2] in counts:
            counts[fields[2]] += 1
    return counts


def data_tests(t: Suite) -> None:
    t.head("AHCI 控制器：guest 读写磁盘，host 核对镜像")

    src = t.work / "src"
    src.mkdir()
    blob = src / "blob"
    blob.write_bytes(os.urandom(4 << 20))
    blob_sha = sha_file(blob)
    d0 = t.work / "d0.img"
    host("mke2fs", "-q", "-F", "-t", "ext2", "-d", src, d0, "64M")
    d0_sha = sha_file(d0)
    d1 = t.disk("d1.img", 32 << 20)
    trace = t.work / "mmio.txt"

    # 两个控制器各接一块盘：d0 是 host 用 mke2fs -d 做好的 ext2 镜像，guest
    # 只读挂载后读；d1 是空盘，guest 自己 mkfs、写文件、卸载，关机后 host 用
    # debugfs 从镜像里取出文件核对。两边的判据都是 sha256，数据的生产者和
    # 校验者分处 VMM 两侧，中间任何一处 LBA、PRD 或方向弄错都对不上。
    g = t.vmm("data", "--drive", f"id=d0,file={d0}", "--device", "ahci,drive=d0",
              "--drive", f"id=d1,file={d1}", "--device", "ahci,drive=d1",
              "--trace-mmio", str(trace), mem="512M")
    with t.case("IDENTIFY DEVICE：Linux 认出型号、LBA48、UDMA 和两块盘的容量") as c:
        dmesg = g.out("dmesg")
        for line in ("ata1.00: ATA-8: MINIVMM AHCI DISK, 1.0, max UDMA/133",
                     "ata1.00: 131072 sectors, multi 0: LBA48 NCQ (depth 32)",
                     "ata1.00: configured for UDMA/133",
                     "[sda] 131072 512-byte logical blocks: (67.1 MB/64.0 MiB)",
                     "[sdb] 65536 512-byte logical blocks: (33.6 MB/32.0 MiB)",
                     "[sda] Write cache: enabled, read cache: enabled"):
            c.has(dmesg, line)

    # Linux 发 NCQ 命令时先写 PxSACT 再写 PxCI（ahci_qc_issue），非 NCQ 命令
    # 只写 PxCI；两个控制器的 ABAR 在 0xc0000000、0xc0002000，端口 0 的 PxSACT 在 0x134。
    with t.case("NCQ：队列深度 32，文件系统的读写走 FPDMA（两个控制器都写了 PxSACT）") as c:
        c.eq("queue depth", g.out("cat /sys/block/sda/device/queue_depth"), "32")

    wr_sha = ""
    with t.case("读：整盘直读和文件内容都与 host 的镜像一致，只读挂载不改镜像") as c:
        raw = g.out("dd if=/dev/sda bs=1M iflag=direct 2>/dev/null | sha256sum")
        c.eq("raw read sha", raw.split()[0], d0_sha)
        g.run("mkdir -p /mnt && mount -o ro -t ext2 /dev/sda /mnt")
        c.eq("file read sha", g.sha_file("/mnt/blob"), blob_sha)

    with t.case("写：guest mkfs 后写入的文件，guest 算出了 sha256") as c:
        g.run("mkdir -p /m2 && mkfs.ext2 /dev/sdb >/dev/null && mount -t ext2 /dev/sdb /m2")
        g.run("dd if=/dev/urandom of=/m2/up bs=1M count=8")
        wr_sha = g.sha_file("/m2/up")
        c.match(wr_sha, r"^[0-9a-f]{64}$")
        g.run("umount /m2 && umount /mnt")
        c.lacks(g.out("dmesg"), "failed command")
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.console, "failed command")
        c.lacks(g.log, "not supported, aborted")

    # 只读挂载不写盘，镜像在 guest 运行之后必须原样不变。flush 不计：关机时
    # sd 驱动对每块盘都发 SYNCHRONIZE CACHE（"Synchronizing SCSI cache"）
    with t.case("d0 镜像在 guest 运行后没有变化") as c:
        c.match(g.log, r"drive d0: read [1-9][0-9]* ops [0-9]+ bytes, "
                       r"write 0 ops 0 bytes, [0-9]+ flushes, 0 errors")
        c.eq("d0 sha256", sha_file(d0), d0_sha)

    with t.case("MMIO trace 里两个控制器端口 0 的 PxSACT 写次数") as c:
        counts = trace_counts(trace, ("c0000134", "c0002134"))
        c.true(f"SACT0={counts['c0000134']} SACT1={counts['c0002134']}",
               counts["c0000134"] > 0 and counts["c0002134"] > 0)

    with t.case("host 用 debugfs 从 d1 镜像取出的文件与 guest 写的一致，e2fsck 无错") as c:
        check_upload(c, d1, wr_sha, 8 << 20)

    # 写缓存默认开着，卸载时 ext2 通过块层发 FLUSH CACHE EXT，后端执行 fdatasync
    with t.case("FLUSH CACHE EXT：卸载时 flush 到达后端，全程没有 I/O 错误") as c:
        c.match(g.log, r"drive d1: read [0-9]+ ops [0-9]+ bytes, "
                       r"write [1-9][0-9]* ops [0-9]+ bytes, [1-9][0-9]* flushes, 0 errors")


# libata.force=noncq 时 Linux 不用 NCQ，读写回到 READ/WRITE DMA (EXT)：
# 这条路径在 NCQ 打开时只剩探测和 flush 在用，单独验证一遍数据
def noncq_tests(t: Suite) -> None:
    t.head("AHCI 控制器：关掉 NCQ 后的 DMA 读写")

    n0 = t.disk("n0.img", 64 << 20)
    n0.write_bytes(os.urandom(64 << 20))
    d0_head = hashlib.sha256(n0.read_bytes()[:1 << 20]).hexdigest()
    trace = t.work / "n0-mmio.txt"

    g = t.vmm("noncq", "--drive", f"id=n0,file={n0}", "--device", "ahci,drive=n0",
              "--trace-mmio", str(trace), append="libata.force=noncq", mem="512M")
    w_sha = ""
    with t.case("libata.force=noncq：NCQ 不用，READ DMA 读出的数据与镜像一致") as c:
        c.has(g.out("dmesg"), "ata1.00: 131072 sectors, multi 0: LBA48 NCQ (not used)")
        raw = g.out("dd if=/dev/sda bs=1M count=1 iflag=direct 2>/dev/null | sha256sum")
        c.eq("raw read sha", raw.split()[0], d0_head)
        g.run("dd if=/dev/urandom of=/tmp/w bs=1M count=2")
        w_sha = g.sha_file("/tmp/w")
        g.run("dd if=/tmp/w of=/dev/sda bs=1M seek=8 oflag=direct conv=fsync")
        c.eq("exit code", g.poweroff(), 0)

    with t.case("WRITE DMA 写进镜像的 2 MiB 与 guest 写的一致，全程没有 PxSACT 写") as c:
        with open(n0, "rb") as f:
            f.seek(8 << 20)
            written = hashlib.sha256(f.read(2 << 20)).hexdigest()
        c.eq("written sha", w_sha or "guest-reported-no-sha", written)
        # 非 NCQ 也必须有 PxCI 写，否则空 trace 就能通过。
        counts = trace_counts(trace, ("c0000134", "c0000138"))
        c.true("no PxCI writes", counts["c0000138"] > 0)
        c.eq("PxSACT writes", counts["c0000134"], 0)


# NCQ 命令执行出错：guest 运行中 host 把镜像截短一半，guest 读后半段时
# 后端读到文件尾报 EIO，设备回 ERR+UNC 的 SDB FIS 并停止接受命令。
# Linux 的 EH 用 READ LOG EXT 读日志 10h 找出是哪个 tag 出的错
# （ata_eh_analyze_ncq_error），日志不对时它会打印 "failed to read log
# page 10h"、"invalid checksum" 或 "inactive tag"。恢复之后的读照常完成。
def ncq_error_tests(t: Suite) -> None:
    t.head("AHCI 控制器：NCQ 出错与恢复")

    e0 = t.disk("e0.img", 64 << 20)
    e0.write_bytes(os.urandom(64 << 20))
    g = t.vmm("ncq-error", "--drive", f"id=e0,file={e0}", "--device", "ahci,drive=e0",
              mem="512M")
    with t.case("读出错：Linux 报 READ FPDMA QUEUED 的 UNC，经日志 10h 找到 tag 后恢复") as c:
        pre = g.run("dd if=/dev/sda of=/dev/null bs=1M count=4 iflag=direct 2>/dev/null")
        os.truncate(e0, 32 << 20)
        bad = g.run("dd if=/dev/sda of=/dev/null bs=4k skip=12288 count=1 "
                      "iflag=direct 2>/dev/null", check=False)
        ok = g.run("dd if=/dev/sda bs=4k count=1 iflag=direct 2>/dev/null | wc -c")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.eq("first read exit code", pre.rc, 0)
        c.has(g.log, "drive e0: read 4096 bytes at offset 0x3000000: Input/output error")
        for line in ("ata1.00: failed command: READ FPDMA QUEUED",
                     "ata1.00: status: { DRDY ERR }",
                     "ata1.00: error: { UNC }",
                     "ata1: EH complete"):
            c.has(g.console, line)
        c.eq("failed read exit code", bad.rc, 1)
        c.eq("read after recovery", ok.out.strip(), "4096")
        for line in ("log page 10h", "invalid checksum", "inactive tag"):
            c.lacks(g.console, line)
        c.match(g.log, r"drive e0: read [0-9]+ ops [0-9]+ bytes, "
                       r"write 0 ops 0 bytes, [0-9]+ flushes, 1 errors")


# 根文件系统在 AHCI 盘上：镜像由 initramfs 的内容加一个标记文件做成。
# initrd 照样传（VMM 的 linux 模式要求有），rdinit 指向不存在的路径，
# 内核找不到 initramfs 里的 init 就转去挂 root=（init/main.c
# kernel_init_freeable -> prepare_namespace），之后的 init 来自磁盘。
def root_tests(t: Suite) -> None:
    t.head("AHCI 控制器：从磁盘启动")

    root = root_image(t, "minivmm-disk-root")

    g = t.vmm("root", "--drive", f"id=r0,file={root}", "--device", "ahci,drive=r0",
              append="root=/dev/sda rdinit=/nonexistent init=/init", mem="512M")
    with t.case("root=/dev/sda：内核从 AHCI 盘挂根，init 和 shell 来自磁盘") as c:
        disk_root = g.run("cat /disk-root")
        mounts = g.run("grep -a ' / ' /proc/mounts")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.match(g.console, r"VFS: Mounted root \(ext2 filesystem\) on device 8:0\.")
        c.eq("marker on the disk", disk_root.out.strip(), "minivmm-disk-root")
        c.match(mounts.out, r"^/dev/root / ext2 rw")
        c.has(g.log, "guest requested poweroff via ACPI S5")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    cmdline_cases(t)
    if not setup:
        return
    probe_cases(t)
    data_tests(t)
    noncq_tests(t)
    ncq_error_tests(t)
    root_tests(t)


def manual_guide() -> None:
    vmtest.guide(
        "准备一个 raw 镜像",
        "truncate -s 64M disk.img          # 全零的空盘\n"
        "mke2fs -q -t ext2 -d DIR disk.img   # 或者直接带上 DIR 里的文件，不需要 root",
        "--drive id=d0,file=disk.img 就能用；镜像在 VM 运行期间加锁，\n"
        "另一个 vmm 同时打开会报 'is locked by another process'")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
