#!/usr/bin/env python3
# tests/e2e/virtio-pmem.py — 持久内存：-o dax 的 store 直接到 host 文件，fsync 等落盘并报错，别的设备做 DMA，从 /dev/pmem0 启动
#
#   没改过的 Linux virtio_pmem、nd_pmem 驱动和 ext4 的 DAX：
#     以 -o dax 挂载后，对文件映射的一次 store 立刻出现在 host 的镜像文件里，host 改
#     镜像也立刻被 guest 看到；同一个镜像接在 virtio-blk 上作对照，要 fsync 才出现
#     fsync 到达设备，host 的 fdatasync 没有返回之前它也不返回，失败时它报错
#     别的设备（本进程的、另一个进程里的）可以对这段内存做 DMA
#     PCI 与 MMIO、从 /dev/pmem0 启动、整机复位
#
# 判据的来源：host 直接读镜像文件里 /data 的字节；guest 的页缓存增量取自 /proc/meminfo
# 的 Cached；fsync 耗时用 guest 的单调时钟（/proc/timer_list）和 strace 注入的延迟比对；
# 后端统计取自 VMM 日志。请求的每个字段和畸形的请求由单元测试 virtio_pmem_test 验证，
# 内存布局由 mem_test 验证。
# host 怎样知道一个文件在镜像里的位置：文件由 mke2fs -d 放进镜像，数据块连续，块号由
# debugfs 读出。guest 只覆盖已有的内容，不会重新分配块。

import hashlib
import os
import shlex
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import mem_share
import vmtest
from disk_share import sha_file
from vmtest import Guest, Suite, host


# 建一个 ext4 镜像，里面有 mib MiB 的随机文件 /data
def make_fs(t: Suite, img: Path, mib: int) -> Path:
    tree = t.work / "tree"
    tree.mkdir(exist_ok=True)
    data = tree / "data"
    data.write_bytes(os.urandom(mib << 20))
    img.unlink(missing_ok=True)
    host("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-d", tree, img, "64M")
    return data


# 镜像里 /data 的第一个字节的偏移
def data_offset(img: Path) -> int:
    out = host("debugfs", "-R", "bmap /data 0", img)
    return int(out.strip()) * 4096


def head_bytes(img: Path, off: int, n: int = 11) -> bytes:
    with open(img, "rb") as f:
        f.seek(off)
        return f.read(n)


def mount_and_cache(g: Guest, dev: str, opts: str) -> tuple[int, int, str, int]:
    """Mount dev at /m, return mount rc, dax mount count, sha256 of /m/data, Cached growth."""
    mount = g.run(f"mkdir -p /m; mount -t ext4 -o {opts} {dev} /m", check=False)
    dax = int(g.out("grep 'ext4.*dax=always' /proc/mounts | wc -l"))
    lines = g.out("a=$(awk '/^Cached/{print $2}' /proc/meminfo); "
                  "sha256sum < /m/data | cut -c1-64; "
                  "b=$(awk '/^Cached/{print $2}' /proc/meminfo); echo $((b - a))").splitlines()
    return mount.rc, dax, lines[0], int(lines[1])


def share_tests(t: Suite) -> None:
    # 同一个镜像先后接成两种设备，guest 里做同样的事：读一遍文件，不 fsync 地改映射，
    # host 看镜像；然后 fsync，host 再看一次
    t.head("一次 store 直接到达 host 的文件，virtio-blk 作对照")
    img = t.work / "share.img"
    data = make_fs(t, img, 16)
    data_sha = sha_file(data)
    off = data_offset(img)
    g = t.vmm("pmem", "--drive", f"id=p0,file={img}", "--device", "virtio-pmem-pci,drive=p0",
              mem="512M", smp=2)
    with t.case("/dev/pmem0 以 -o dax 挂载，内容与 host 放进去的一致，不占 guest 的页缓存") as c:
        mount_rc, dax, sha_got, grew_kib = mount_and_cache(g, "/dev/pmem0", "dax")
        c.eq("mount exit code", mount_rc, 0)
        c.eq("ext4 dax mounts", dax, 1)
        c.eq("sha256 of the file", sha_got, data_sha)
        c.eq("page cache grew while reading", grew_kib >= 15000, False)
        c.match(g.log, r"virtio-pmem-pci: drive p0 at GPA 0x100000000, 64 MiB")

    with t.case("store 之后没有任何系统调用，host 的文件里已经是新内容；反过来 host 的写 guest 也看到") as c:
        store = g.run("mapfile store /m/data store-only-", check=False)
        host_store = head_bytes(img, off)
        sync = g.run("mapfile write /m/data after-fsync", check=False)
        host_sync = head_bytes(img, off)
        wait = g.start("mapfile wait /m/data from-host-! 20 nostat")
        wait.out.wait(r"^mapped after-fsync$")
        with open(img, "r+b") as f:
            f.seek(off)
            f.write(b"from-host-!")
        wait.wait()
        wait_lines = wait.out.text.splitlines()
        umount = g.run("umount /m", check=False)
        rc = g.poweroff()
        c.eq("umount exit code", umount.rc, 0)
        c.eq("exit code", rc, 0)
        c.eq("mapfile store exit code", store.rc, 0)
        c.eq("first bytes of the image after store", host_store, b"store-only-")
        c.eq("mapfile write exit code", sync.rc, 0)
        c.eq("first bytes of the image after fsync", host_sync, b"after-fsync")
        c.eq("mapping saw the host write", wait_lines,
             ["mapped after-fsync", "mapped from-host-!"])

    with t.case("数据不经过设备：后端没有读写，只有 flush") as c:
        c.match(g.log,
                r"drive p0: read 0 ops 0 bytes, write 0 ops 0 bytes, [1-9][0-9]* flushes, 0 errors")
        c.lacks(g.log, "needs reset")

    with t.case("host 上 e2fsck 无错") as c:
        r = subprocess.run(["e2fsck", "-fn", str(img)], capture_output=True, text=True)
        c.true(f"e2fsck exit code {r.returncode}:\n{r.stdout}{r.stderr}", r.returncode == 0)

    img2 = t.work / "blk.img"
    data = make_fs(t, img2, 16)
    data_sha = sha_file(data)
    off = data_offset(img2)
    g = t.vmm("blk", "--drive", f"id=p0,file={img2}", "--device", "virtio-blk-pci,drive=p0",
              mem="512M", smp=2)
    with t.case("对照：virtio-blk 上同样的 store 停在 guest 的页缓存里，fsync 之后才到 host") as c:
        mount_rc, dax, sha_got, grew_kib = mount_and_cache(g, "/dev/vda", "defaults")
        c.eq("mount exit code", mount_rc, 0)
        c.eq("ext4 dax mounts", dax, 0)
        c.eq("sha256 of the file", sha_got, data_sha)
        c.eq("page cache grew while reading", grew_kib >= 15000, True)
        store = g.run("mapfile store /m/data store-only-", check=False)
        c.eq("mapfile store exit code", store.rc, 0)
        c.eq("original bytes on the host before fsync", head_bytes(img2, off), head_bytes(data, 0))
        sync = g.run("mapfile write /m/data after-fsync", check=False)
        c.eq("mapfile write exit code", sync.rc, 0)
        c.eq("first bytes of the image after fsync", head_bytes(img2, off), b"after-fsync")
        umount = g.run("umount /m", check=False)
        c.eq("umount exit code", umount.rc, 0)
        c.eq("exit code", g.poweroff(), 0)


def flush_tests(t: Suite) -> None:
    # VMM 在 strace 下运行，每次 fdatasync 推迟 0.5 秒。guest 用单调时钟量 fsync 的耗时
    t.head("fsync 等到 host 落盘")
    probe = subprocess.run(["strace", "-o", "/dev/null", "-f", "--seccomp-bpf", "-e",
                            "trace=fdatasync", "true"], capture_output=True)
    if probe.returncode:
        t.skip("推迟或弄坏 host 的 fdatasync", "strace with --seccomp-bpf is not usable here")
        return
    img = t.work / "flush.img"
    with open(img, "wb") as f:
        f.truncate(64 << 20)
    slow_log = t.work / "slow.txt"
    g = t.vmm("slow", "--drive", f"id=p0,file={img}", "--device", "virtio-pmem-pci,drive=p0",
              mem="512M",
              wrap=["strace", "-o", str(slow_log), "-f", "--seccomp-bpf", "-e", "trace=fdatasync",
                    "-e", "inject=fdatasync:delay_enter=500000"])
    with t.case("host 的 fdatasync 慢 0.5 秒，guest 的 fsync 也至少慢 0.5 秒") as c:
        g.run("dmesg -n 1")
        g.run("dd if=/dev/zero of=/dev/pmem0 bs=4k count=1 conv=fsync 2>/dev/null")
        # 两次读钟之间不能有 agent 往返，否则等 host 调度的时间也算进了 fsync。
        clock = "awk '/^now at/{print int($3 / 1000000)}' /proc/timer_list"
        a, b = map(int, g.out(f"set -e; {clock}; dd if=/dev/zero of=/dev/pmem0 "
                              f"bs=4k count=1 conv=fsync; {clock}").splitlines())
        c.true(f"fsync took {b - a} ms, want at least 500", b - a >= 500)
        c.eq("exit code", g.poweroff(), 0)

    fail_log = t.work / "fail.txt"
    g = t.vmm("fail", "--drive", f"id=p0,file={img}", "--device", "virtio-pmem-pci,drive=p0",
              mem="512M",
              wrap=["strace", "-o", str(fail_log), "-f", "--seccomp-bpf", "-e", "trace=fdatasync",
                    "-e", "inject=fdatasync:error=EIO"])
    with t.case("host 的 fdatasync 失败，guest 的 fsync 报告 I/O 错误") as c:
        g.run("dmesg -n 1")
        r = g.run("dd if=/dev/zero of=/dev/pmem0 bs=4k count=1 conv=fsync", check=False)
        c.eq("dd exit code", r.rc, 1)
        c.match(r.err, r"I/O error")
        c.eq("exit code", g.poweroff(), 0)
        c.has(g.log, "drive p0: fdatasync: Input/output error")


def dma_tests(t: Suite) -> None:
    # DAX 映射的页有 struct page，O_DIRECT 时磁盘直接对它们做 DMA。本进程里的 virtio-blk 经
    # gpa_to_hva 访问，vhost-user 后端是另一个进程，靠交给它的内存表映射同一个文件
    t.head("对持久内存做 DMA")
    img = t.work / "dma.img"
    data = make_fs(t, img, 4)
    disk_a, disk_b = t.work / "disk-a.img", t.work / "disk-b.img"
    orig_a, orig_b = t.work / "disk-a.orig", t.work / "disk-b.orig"
    for disk, orig in ((disk_a, orig_a), (disk_b, orig_b)):
        raw = os.urandom(4 << 20)
        disk.write_bytes(raw)
        orig.write_bytes(raw)
    sock = t.work / "blk.sock"
    back = t.start("blk", str(vmtest.ROOT / "build" / "vhost-user-blk"),
                   f"--socket-path={sock}", f"--blk-file={disk_b}")
    mem_share.wait_socket(back, sock)
    g = t.vmm("dma", "--mem-backend", "memfd",
              "--drive", f"id=p0,file={img}", "--device", "virtio-pmem-pci,drive=p0",
              "--drive", f"id=a,file={disk_a}", "--device", "virtio-blk-pci,drive=a",
              "--device", f"virtio-blk-pci,vhost-user={sock}", mem="512M", smp=2)
    sha_a = sha_file(orig_a)
    sha_b = sha_file(orig_b)
    with t.case("磁盘读进 DAX 映射、从 DAX 映射写到磁盘：进程内和 vhost-user 后端都对") as c:
        g.run("mkdir -p /m; mount -t ext4 -o dax /dev/pmem0 /m")
        c.has(g.out("grep ' /m ' /proc/mounts"), "dax=always")
        g.run("cp /m/data /tmp/data")
        for dev, want in (("vda", sha_a), ("vdb", sha_b)):
            r = g.run(f"mapfile fromdisk /m/data /dev/{dev}", check=False)
            c.eq(f"{dev} fromdisk exit code", r.rc, 0)
            c.eq(f"{dev} read into the mapping",
                 g.out("sha256sum < /m/data | cut -c1-64"), want)
        g.run("cat /tmp/data > /m/data")
        for dev in ("vda", "vdb"):
            r = g.run(f"mapfile todisk /m/data /dev/{dev}", check=False)
            c.eq(f"{dev} todisk exit code", r.rc, 0)
        umount = g.run("umount /m", check=False)
        c.eq("umount exit code", umount.rc, 0)
        c.eq("exit code", g.poweroff(), 0)
        c.eq("vhost-user-blk exit code", back.wait(), 0)
        c.lacks(g.log, "needs reset")
        for disk in (disk_a, disk_b):
            c.true(f"{disk.name} does not hold the file", disk.read_bytes() == data.read_bytes())


def root_tests(t: Suite) -> None:
    # 根文件系统经 MMIO，第二块经 PCI：virtio-mmio 总线先于 PCI 探测，pmem0 总是 MMIO 上的
    # 那块，与命令行的先后无关。reboot -f 不做 sync：没有 fsync 过的 store
    # 也留了下来，因为它们早就在 host 的文件里，整机复位不影响 host
    t.head("从 MMIO 上的 /dev/pmem0 启动，整机复位，第二个设备在 PCI 上")
    rootfs = t.work / "rootfs"
    rootfs.mkdir()
    cmd = f"zcat {shlex.quote(t.paths.initrd)} | cpio -idm --quiet -f './dev/console'"
    r = subprocess.run(["bash", "-c", cmd], cwd=rootfs, capture_output=True, text=True)
    if r.returncode:
        raise vmtest.Failed(f"extract initramfs: {r.stderr}")
    (rootfs / "disk-root").write_text("minivmm-pmem-root\n")
    (rootfs / "mark").write_text("untouched--\n")
    root_img, second = t.work / "root.img", t.work / "second.img"
    host("mke2fs", "-q", "-F", "-t", "ext4", "-b", "4096", "-d", rootfs, root_img, "64M")
    with open(second, "wb") as f:
        f.truncate(6 << 20)
    g = t.vmm("root", "--drive", f"id=r0,file={root_img}",
              "--device", "virtio-pmem-mmio,drive=r0",
              "--drive", f"id=s0,file={second}", "--device", "virtio-pmem-pci,drive=s0",
              mem="512M", smp=2,
              append="root=/dev/pmem0 rootfstype=ext4 rootflags=dax rw rdinit=/nonexistent init=/init")
    second_size = None
    second_sha = None
    with t.case("root=/dev/pmem0：根文件系统用 DAX；没有 fsync 过的 store 经过 reboot -f 还在") as c:
        c.eq("files in the root filesystem", (g.out("cat /disk-root"), g.out("cat /mark")),
             ("minivmm-pmem-root", "untouched--"))
        g.run("mapfile store /mark stored-only")
        w = g.run("dd if=/dev/urandom of=/dev/pmem1 bs=64k count=3 oflag=direct 2>/dev/null",
                  check=False)
        c.eq("write to the second device exit code", w.rc, 0)
        second_size = g.out("blockdev --getsize64 /dev/pmem1")
        second_sha = g.out("head -c 196608 /dev/pmem1 | sha256sum | cut -c1-64")
        with g.reboot():
            g.start("reboot -f")
        c.eq("files after reboot", (g.out("cat /mark"), g.out("cat /disk-root")),
             ("stored-only", "minivmm-pmem-root"))
        c.match(g.out("grep -a ' / ' /proc/mounts"), r"^/dev/root / ext4 rw.*dax=always")
        mmio = int(g.out("readlink -f /sys/block/pmem0 | grep LNRO0005 | wc -l"))
        c.eq("pmem0 is on virtio-mmio", mmio, 1)
        g.run("mount -o remount,ro /")
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "needs reset")
    with t.case("第二个设备在 PCI 上，GPA 不与第一个重叠，内容到达自己的镜像") as c:
        c.match(g.log, r"virtio-pmem-pci: drive s0 at GPA 0x140000000, 6 MiB")
        c.eq("size of the second device", second_size, "6291456")
        host_sha = hashlib.sha256(second.read_bytes()[:196608]).hexdigest()
        c.eq("first 192 KiB on the host", second_sha, host_sha)


def cmdline_cases(t: Suite, setup: object) -> None:
    t.head("命令行约束")
    with t.case("--device virtio-pmem-pci 没有 drive= 时在创建 VM 之前报错") as c:
        # c.refuses 不检查输出里有没有 KVM 初始化，这里要证明错误在创建 VM 之前
        stub = str(vmtest.ROOT / "Makefile")
        p = t.start("vmm", *t.vmm_argv(["--device", "virtio-pmem-pci"], kernel=stub, initrd=stub))
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "missing property 'drive'")
        c.lacks(p.err, "KVM API")
    if not setup:
        return
    ok, odd = t.work / "ok.img", t.work / "odd.img"
    with open(ok, "wb") as f:
        f.truncate(2 << 20)
    with open(odd, "wb") as f:
        f.truncate(3 << 20)
    with t.case("只读盘、大小不是 2 MiB 的整数倍、排在 vhost-user 设备后面时报错") as c:
        c.refuses("drive d is read-only, and virtio-pmem cannot tell the guest so",
                  "--mem-backend", "memfd", "--drive", f"id=d,file={ok},readonly=on",
                  "--device", "virtio-pmem-pci,drive=d")
        c.refuses("the size must be a multiple of 2 MiB, got 3145728 bytes",
                  "--mem-backend", "memfd", "--drive", f"id=d,file={odd}",
                  "--device", "virtio-pmem-mmio,drive=d")
        sock = t.work / "s"
        back = t.start("blk", str(vmtest.ROOT / "build" / "vhost-user-blk"),
                       f"--socket-path={sock}", f"--blk-file={odd}")
        mem_share.wait_socket(back, sock)
        c.refuses("virtio-blk-pci already got its copy of the guest memory layout",
                  "--mem-backend", "memfd", "--device", f"virtio-blk-pci,vhost-user={sock}",
                  "--drive", f"id=d,file={ok}", "--device", "virtio-pmem-pci,drive=d")
        c.eq("vhost-user-blk exit code", back.wait(), 0)


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    cmdline_cases(t, setup)
    if not setup:
        return
    share_tests(t)
    flush_tests(t)
    dma_tests(t)
    root_tests(t)


def manual_guide() -> None:
    vmtest.guide("看一次访问引起的 host 缺页，和同样的访问在 virtio-blk 上引起的 exit",
                 "truncate -s 1G pmem.img\n"
                 "    ./build/vmm --mode linux --mem 1G --exit-stats --drive id=p0,file=pmem.img "
                 "--device virtio-pmem-pci,drive=p0 --initrd build/initramfs.cpio.gz "
                 "guest-kernel/vmlinux\n"
                 "    在 guest 里：dd if=/dev/pmem0 of=/dev/null bs=1M; poweroff -f，看关机时打印的统计；"
                 "再换成 virtio-blk-pci 和 /dev/vda",
                 "virtio-pmem 没有数据面的 exit，EPT/NPT 缺页由 KVM 处理；"
                 "virtio-blk 每批请求一次通知和一次中断")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
