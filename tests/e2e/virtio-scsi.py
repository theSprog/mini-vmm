#!/usr/bin/env python3
# tests/e2e/virtio-scsi.py — SCSI 控制器：target/LUN 与命令行一致，读写 host 核对，出错报告 sense，复位后 unit attention，PCI/MMIO，从盘启动
#
#   没改过的 Linux virtio_scsi 和 sd 驱动，一个控制器带多块磁盘：
#     扫描出的 target、LUN 与命令行一致，INQUIRY、容量、写缓存、序列号都由 guest 读回
#     读写由 host 核对镜像；FUA 写和 fsync 到达后端；磁盘出错时 guest 看到 sense 并继续
#     LOGICAL UNIT RESET 之后设备报告 unit attention，驱动照常使用
#     PCI 与 MMIO、多个控制器、从 /dev/sda 启动、整机复位
#
# 判据的来源：命令的每个字段、chain 的切分和 task management 的顺序由单元测试
# scsi_test 和 virtio_scsi_test 验证；e2e 的 oracle 是 Linux 自己的扫描结果与命令行
# 一致，以及 host 核对镜像。
#
# sd 的编号按探测完成的先后分配，几块盘的 sd 名字没有固定的对应，所以用例按
# /sys/bus/scsi/devices/H:C:T:L 找盘，或者只接一块盘。

import hashlib
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Suite, host
from disk_share import check_upload, root_image, sha_file

# guest 的 shell 函数：$1 是 H:C:T:L，打印它的 /dev/sdX
FIND = "of() { echo /dev/$(ls /sys/bus/scsi/devices/$1/block); };"


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")

    cases = [
        ("scsi-hd", "missing property 'drive'"),
        ("virtio-scsi-pci,num-queues=0", "property 'num-queues' must be an integer in 1..30"),
        ("virtio-scsi-pci,num-queues=31", "property 'num-queues' must be an integer in 1..30"),
        ("scsi-hd,drive=d0,lun=16384", "property 'lun' must be an integer in 0..16383"),
        ("scsi-hd,drive=d0,scsi-id=256", "property 'scsi-id' must be an integer in 0..255"),
        ("virtio-scsi-pci,max-target=256", "property 'max-target' must be an integer in 0..255"),
        ("scsi-hd,drive=d0,bus=s0", "bus=s0 must be the id of a controller followed by .0"),
    ]
    for spec, message in cases:
        with t.case(f"--device {spec} 在创建 VM 之前报错") as c:
            c.parse_error(message, "--drive", "id=d0,file=x.img", "--device", spec,
                          both_streams=True)


def combined_case(t: Suite) -> None:
    a = t.disk("a.img", 1 << 20)
    b = t.disk("b.img", 1 << 20)
    tiny = t.disk("tiny.img", 100)
    hba = ["--device", "virtio-scsi-pci"]
    da = ["--drive", f"id=a,file={a}"]
    db = ["--drive", f"id=b,file={b}"]
    dt = ["--drive", f"id=t,file={tiny}"]
    cases = [
        (da + ["--device", "scsi-hd,drive=a"], "no SCSI controller before this disk"),
        (da + ["--device", "virtio-scsi-pci,id=s0", "--device", "virtio-scsi-pci,id=s1",
               "--device", "scsi-hd,drive=a"],
         "there are several SCSI controllers, bus= must name one"),
        (da + ["--device", "virtio-scsi-pci,id=s0", "--device", "scsi-hd,drive=a,bus=s1.0"],
         "no SCSI controller with id 's1' (it must come before its disks)"),
        (da + db + hba + ["--device", "scsi-hd,drive=a,lun=2", "--device", "scsi-hd,drive=b,lun=2"],
         "target 0 has a disk at lun 2 already"),
        (dt + hba + ["--device", "scsi-hd,drive=t"],
         "drive t: 100 bytes is less than one block of 512"),
    ]
    with t.case("没有控制器、控制器不明确、LUN 重复、镜像不满一块时报错") as c:
        for args, message in cases:
            p = t.start("vmm", t.paths.vmm, "--mode", "linux", "--mem", "64M", *args,
                        "--initrd", t.paths.initrd, t.paths.vmlinux)
            c.eq(f"exit code for {message}", p.wait(), 1)
            c.has(p.err, message)
            c.lacks(p.err.text + p.out.text, "Linux version")


# 一个控制器带四块盘：LUN 0 和 1、大于 255 的 LUN、另一个 target；t2 只读。
# LUN 300 用 flat 写法是 412ch，Linux 把写法的两位也算进编号，所以显示成 16684
def topology_tests(t: Suite) -> None:
    t.head("一个控制器，几个 target 和 LUN")

    imgs = []
    for d in range(4):
        img = t.disk(f"t{d}.img", 1 << 20)
        img.write_bytes(os.urandom((4 + d) << 20))
        imgs.append(img)
    host_shas = [sha_file(img) for img in imgs]
    before = imgs[1].read_bytes()

    g = t.vmm("topology", "--device", "virtio-scsi-pci,id=s0",
              "--drive", f"id=t0,file={imgs[0]}",
              "--device", "scsi-hd,drive=t0,bus=s0.0",
              "--drive", f"id=t1,file={imgs[1]}", "--device", "scsi-hd,drive=t1",
              "--drive", f"id=t2,file={imgs[2]},readonly=on",
              "--device", "scsi-hd,drive=t2,lun=300",
              "--drive", f"id=t3,file={imgs[3]}",
              "--device", "scsi-hd,drive=t3,scsi-id=5", smp=2, mem="512M")
    with t.case("guest 扫描出的地址与命令行一致，每个地址上是对应的镜像") as c:
        addrs = ["0:0:0:0", "0:0:0:1", "0:0:0:16684", "0:0:5:0"]
        c.eq("LUNs", sorted(g.out("ls /sys/bus/scsi/devices | grep ^0:0:").splitlines()), addrs)
        for addr, want, ro in zip(addrs, host_shas, ("0", "0", "1", "0"), strict=True):
            dev = g.out(f"ls /sys/bus/scsi/devices/{addr}/block")
            c.eq(f"{addr} sha256", g.sha_file(f"/dev/{dev}"), want)
            c.eq(f"{addr} read-only", g.out(f"cat /sys/block/{dev}/ro"), ro)

    with t.case("设备信息：厂商、序列号、写缓存和 FUA、每个 vCPU 一个请求队列") as c:
        d1 = "/sys/bus/scsi/devices/0:0:0:1"
        vendor = g.run(f"cat {d1}/vendor")
        model = g.run(f'cat {d1}/model | tr -s " "')
        dtype = g.run(f"cat {d1}/type")
        serial = g.run(f"tail -c +5 {d1}/vpd_pg80")
        wwid = g.run(f'cat {d1}/wwid | tr -s " "')
        attrs = g.run(f"set -e; b={d1}/block/*; cat $b/queue/write_cache; cat $b/queue/fua; "
                        "cat $b/queue/rotational; cat $b/queue/max_segments")
        nq = g.run(f"b={d1}/block/*; ls -d $b/mq/* | wc -l")
        irqs = g.run("grep -a virtio0 /proc/interrupts")
        c.eq("vendor", vendor.out.strip(), "MINI-VMM")
        c.eq("model", model.out.strip(), "VIRTUAL DISK")
        c.eq("device type", dtype.out.strip(), "0")
        c.eq("serial", serial.out.strip(), "t1")
        c.eq("wwid", wwid.out.strip(), "t10.MINI-VMMt1")
        c.eq("caching attributes", attrs.out.splitlines(), ["write back", "1", "0", "254"])
        c.eq("queues", nq.out.strip(), "2")
        c.match(irqs.out, "virtio0-control")
        c.match(irqs.out, "virtio0-request")

    with t.case("REPORT LUNS：小于 256 的 LUN 用 peripheral 写法，300 用 flat 写法") as c:
        report = g.run(f"{FIND} scsicmd $(of 0:0:0:0) 64 a0 0 0 0 0 0 0 0 0 40 0 0")
        c.eq("REPORT LUNS status", report.out.splitlines()[0], "status 0 sense 0/00/00 len 32")
        c.match(report.out, r"^0000  00 00 00 18 00 00 00 00 00 00 00 00 00 00 00 00 ")
        c.match(report.out, r"^0010  00 01 00 00 00 00 00 00 41 2c 00 00 00 00 00 00 ")

    with t.case("写进一块盘的数据只到达它的镜像，只读盘不能写") as c:
        g.run("dd if=/dev/urandom of=/tmp/w bs=64k count=5 2>/dev/null")
        wsha = g.run("sha256sum < /tmp/w | cut -c1-64")
        g.run(f'{FIND} dd if=/tmp/w of=$(of 0:0:0:1) bs=64k seek=7 oflag=direct 2>/dev/null')
        rowwrite = g.run(f'{FIND} dd if=/tmp/w of=$(of 0:0:0:16684) bs=64k '
                           "oflag=direct 2>/dev/null", check=False)
        c.eq("exit code", g.poweroff(), 0)
        for i in (0, 2, 3):
            c.eq(f"unchanged disk t{i}", sha_file(imgs[i]), host_shas[i])
        after = imgs[1].read_bytes()
        c.eq("written slice sha", wsha.out.strip(),
             hashlib.sha256(after[7 * 65536:12 * 65536]).hexdigest())
        c.eq("write to read-only disk exit code", rowwrite.rc, 1)
        c.true("image changed outside the written range",
               after[:7 * 65536] == before[:7 * 65536]
               and after[12 * 65536:] == before[12 * 65536:])
        c.match(g.log, r"drive t0: read [1-9][0-9]* ops [0-9]+ bytes, write 0 ops")
        c.match(g.log, r"drive t2: read [1-9][0-9]* ops [0-9]+ bytes, write 0 ops")
        c.lacks(g.log, "needs reset")


# 两个控制器，一个在 PCI 一个在 MMIO。文件系统的内容由 host 核对。PCI 上的是 host 建好的
# ext4：它提交日志时最后一块用 FUA 写，命令从 guest 的 tracepoint 里看到
def fs_tests(t: Suite) -> None:
    t.head("文件系统，PCI 与 MMIO")

    p = t.disk("p.img", 32 << 20)
    m = t.disk("m.img", 32 << 20)
    host("mke2fs", "-q", "-F", "-t", "ext4", p)
    pm = (f'{FIND} P=$(of $(ls /sys/bus/scsi/devices | grep :3:0$)); '
          "M=$(of $(ls /sys/bus/scsi/devices | grep :4:0$));")
    g = t.vmm("fs", "--device", "virtio-scsi-pci,id=a,num-queues=1",
              "--device", "virtio-scsi-mmio,id=b",
              "--drive", f"id=p0,file={p}", "--device", "scsi-hd,drive=p0,bus=a.0,scsi-id=3",
              "--drive", f"id=m0,file={m}", "--device", "scsi-hd,drive=m0,bus=b.0,scsi-id=4",
              append="trace_event=scsi:scsi_dispatch_cmd_start", smp=2, mem="512M")
    up_p = up_m = ""
    with t.case("两个控制器各带一块盘，写入文件系统，FUA 写和 flush 到达设备") as c:
        g.run("dmesg -n 1; mkdir -p /p /m")
        paths = g.run(f"{pm} echo $(readlink -f /sys/block/${{P#/dev/}} | grep -c pci0000) "
                        f"$(readlink -f /sys/block/${{M#/dev/}} | grep -c LNRO0005)")
        mount = g.run(f"{pm} mkfs.ext2 $M >/dev/null && mount -t ext2 $M /m && "
                        "mount -t ext4 $P /p")
        g.run("set -e; for d in /p /m; do dd if=/dev/urandom of=$d/up bs=1M count=8 conv=fsync "
                "2>/dev/null; done")
        up_p = g.sha_file("/p/up")
        up_m = g.sha_file("/m/up")
        umount = g.run("umount /p /m")
        fua = g.run("mount -t tracefs t /sys/kernel/tracing && "
                      'grep -a WRITE_10 /sys/kernel/tracing/trace | grep -c "raw=2a 08"')
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.eq("paths through PCI and MMIO", paths.out.strip(), "1 1")
        c.eq("mount exit code", mount.rc, 0)
        c.eq("umount exit code", umount.rc, 0)
        c.true(f"FUA writes seen: {fua.out.strip()}", fua.rc == 0 and fua.out.strip().isdigit()
               and int(fua.out) > 0)
        c.match(g.log, r"drive p0: .* write [1-9][0-9]* ops [0-9]+ bytes, "
                       r"[1-9][0-9]* flushes, 0 errors")
        c.match(g.log, r"drive m0: .* write [1-9][0-9]* ops [0-9]+ bytes, "
                       r"[1-9][0-9]* flushes, 0 errors")
        c.lacks(g.log, "needs reset")

    for name, img, guest_sha in (("p", p, up_p), ("m", m, up_m)):
        with t.case(f"host 从 {name}.img 取出的文件与 guest 写的一致，e2fsck 无错") as c:
            check_upload(c, img, guest_sha, 8 << 20)


# 镜像中途被截短，读后半段时后端出错；对磁盘发复位；发不支持的命令和越界的读
def error_tests(t: Suite) -> None:
    t.head("错误与复位")

    img = t.disk("e.img", 64 << 20)
    g = t.vmm("errors", "--device", "virtio-scsi-pci", "--drive", f"id=e0,file={img}",
              "--device", "scsi-hd,drive=e0", mem="512M")
    with t.case("后端读出错：guest 收到 Medium Error，之后的读照常") as c:
        pre = g.run("dmesg -n 1 && dd if=/dev/sda of=/dev/null bs=1M count=4 "
                      "iflag=direct 2>/dev/null")
        os.truncate(img, 32 << 20)
        bad = g.run("dd if=/dev/sda of=/dev/null bs=4k skip=12288 count=1 "
                      "iflag=direct 2>/dev/null", check=False)
        dmesg = g.run("dmesg")
        ok = g.run("dd if=/dev/sda bs=4k count=1 iflag=direct 2>/dev/null | wc -c")
        c.eq("first read exit code", pre.rc, 0)
        c.has(dmesg.out, "Sense Key : Medium Error")
        c.has(dmesg.out, "Add. Sense: Unrecovered read error")
        c.has(dmesg.out, "critical medium error, dev sda, sector 98304")
        c.eq("failed read exit code", bad.rc, 1)
        c.eq("read after the error", ok.out.strip(), "4096")

    with t.case("不支持的命令和越界的地址以 sense 报告") as c:
        unmap = g.run("scsicmd /dev/sda 0 42 0 0 0 0 0 0 0 0 0")
        range_ = g.run("scsicmd /dev/sda 512 28 0 0 2 0 0 0 0 1 0")
        c.eq("UNMAP result", unmap.out.strip(), "status 2 sense 5/20/00 len 0")
        c.eq("out-of-range read result", range_.out.strip(), "status 2 sense 5/21/00 len 0")

    with t.case("LOGICAL UNIT RESET 到达设备，下一条命令得到 unit attention，再下一条成功") as c:
        reset = g.run("scsicmd /dev/sda reset")
        tur1 = g.run("scsicmd /dev/sda 0 0 0 0 0 0 0")
        tur2 = g.run("scsicmd /dev/sda 0 0 0 0 0 0 0")
        g.run("scsicmd /dev/sda reset >/dev/null")
        after = g.run("dd if=/dev/sda bs=4k count=2 iflag=direct 2>/dev/null | wc -c")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.has(g.log, "virtio-scsi-pci: task management function 5 for target 0 lun 0")
        c.eq("reset result", reset.out.strip(), "reset done")
        c.eq("test unit ready after reset", tur1.out.strip(), "status 2 sense 6/29/03 len 0")
        c.eq("test unit ready again", tur2.out.strip(), "status 0 sense 0/00/00 len 0")
        c.eq("read after reset", after.out.strip(), "8192")
        c.lacks(g.log, "needs reset")


# rdinit 指向不存在的路径，内核转去挂 root=。
def root_tests(t: Suite) -> None:
    t.head("从 /dev/sda 启动，整机复位")

    root = root_image(t, "minivmm-scsi-root")

    g = t.vmm("root", "--device", "virtio-scsi-pci", "--drive", f"id=r0,file={root}",
              "--device", "scsi-hd,drive=r0",
              append="root=/dev/sda rootwait rdinit=/nonexistent init=/init",
              smp=2, mem="512M")
    with t.case("root=/dev/sda：从 SCSI 盘挂根；reboot -f 之后重新探测，写过的内容还在") as c:
        disk_root = g.run("cat /disk-root")
        g.run("echo first > /mark && sync")
        with g.reboot():
            g.start("reboot -f")
        again = g.run("cat /mark /disk-root")
        mounts = g.run("grep -a ' / ' /proc/mounts")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.match(g.console, r"VFS: Mounted root \(ext2 filesystem\) on device 8:0\.")
        c.eq("marker on the disk", disk_root.out.strip(), "minivmm-scsi-root")
        c.eq("contents after reboot", again.out.splitlines(), ["first", "minivmm-scsi-root"])
        c.match(mounts.out, r"^/dev/root / ext2 rw")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "needs reset")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    cmdline_cases(t)
    if not setup:
        return
    combined_case(t)
    topology_tests(t)
    fs_tests(t)
    error_tests(t)
    root_tests(t)


def manual_guide() -> None:
    vmtest.guide(
        "看一次扫描发出的全部命令",
        "./build/vmm --mode linux --mem 512M --device virtio-scsi-pci "
        "--drive id=d0,file=disk.img --device scsi-hd,drive=d0 "
        "--append 'trace_event=scsi:scsi_dispatch_cmd_start' "
        "--initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
        "    在 guest 里：mount -t tracefs t /sys/kernel/tracing; "
        "grep cmnd= /sys/kernel/tracing/trace",
        "对每个 target 一条 INQUIRY，只有 target 0 继续 REPORT LUNS、READ CAPACITY、MODE SENSE")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
