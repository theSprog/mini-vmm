#!/usr/bin/env python3
# tests/e2e/virtio-fs-server.py — VMM 自己执行 guest 的文件请求：同一组文件操作不经 virtiofsd 也两侧一致，碰不到共享目录之外的东西，卸载或重启后不留下打开的 host 文件
#
#   --device virtio-fs-pci,shared-dir=PATH 由 VMM 自己执行 guest 的 FUSE 请求，不需要
#   virtiofsd，也不需要共享的 guest 内存。guest 看到的文件系统和 virtiofsd 提供的一
#   样；共享目录之外的东西碰不到；卸载或重启后不留下打开的 host 文件
#
# 判据的来源：
#   文件操作、资源和边界的步骤与判据是共享目录共用的一组，见 tests/fs_share.py，外部的
#     virtiofsd 通过的也是同一组文件操作。
#   队列：每个 vCPU 一个请求队列，每个队列上都有中断，说明 guest 真的分开用了。
# 伪造的节点编号、名字里的 .. 和 / 要由不守规矩的客户端发出，Linux 的驱动做不到，由
# 单元测试 fuse_server_test 和 hostdir_test 验证。

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import fs_share as fs
import vmtest
from vmtest import Suite


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")
    with t.case("shared-dir= 和 vhost-user= 同时给出时报错") as c:
        c.refuses("virtio-fs-pci: needs either shared-dir= or vhost-user=", "--device",
                  "virtio-fs-pci,shared-dir=/tmp,vhost-user=/x,tag=t")
    with t.case("owner= 只用于 shared-dir=") as c:
        c.refuses("virtio-fs-pci: owner= goes with shared-dir=", "--device",
                  "virtio-fs-pci,vhost-user=/x,tag=t,owner=1000")
    with t.case("共享的不是目录时报错") as c:
        none = t.work / "none"
        file = t.work / "file"
        file.touch()
        c.refuses(f"virtio-fs-mmio: cannot share {none}: No such file or directory",
                  "--device", f"virtio-fs-mmio,shared-dir={none},tag=t")
        c.refuses(f"virtio-fs-mmio: cannot share {file}: Not a directory",
                  "--device", f"virtio-fs-mmio,shared-dir={file},tag=t")


def share_boot(t: Suite, type_: str, tag: str, bus_path: str, *, check_queues: bool = False) -> None:
    share = t.work / "share"
    fs.fresh_share(share)
    name = f"{type_}：两侧的改动互相可见，重启后重新挂载"
    with t.case(name) as c:
        g = t.vmm(type_, "--device", f"{type_},shared-dir={share},tag={tag}", mem="512M", smp=2)

        def extra(c, g):
            c.eq("virtiofs tag", g.out("cat /sys/fs/virtiofs/*/tag"), tag)
            fs.map_guest_writes(c, g, share)
            fs.map_host_writes(c, g, share)
            if check_queues:
                for cpu in (0, 1):
                    g.run(f"taskset {1 << cpu} ls -lR /mnt > /dev/null")
                counts = fs.irq_counts(g, "hiprio", "requests.0", "requests.1")
                c.true(f"FORGET went through the hiprio queue, requests through one queue per "
                       f"CPU: {counts}", all(n > 0 for n in counts.values()))

        fs.share_case(c, g, share, f"mount -t virtiofs {tag} /mnt", bus_path, extra)
        c.has(g.log, f"{type_}: sharing {share}")
        c.has(g.log, f'{type_}: file system "{tag}", 2 request queues')


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    if not fs.BUSYBOX:
        t.skip("共享目录用例", "install busybox or set BUSYBOX=/path/to/busybox")
        return
    cmdline_cases(t)
    t.head("共享目录")
    share_boot(t, "virtio-fs-pci", "share", r"pci0000:00/0000:00:[0-9a-f.]+/virtio0",
               check_queues=True)
    # tag 占满 36 字节时没有结尾的 0
    share_boot(t, "virtio-fs-mmio", "a-tag-that-fills-the-whole-36-bytes.",
               r".*LNRO0005:[0-9]+/virtio0")
    t.head("并发与资源")
    # FUSE 客户端把看过的文件留在缓存里，每个占一个 fd，直到它归还
    fs.resource_case(
        t, "virtio-fs-pci", "mount -t virtiofs", 700,
        "virtio-fs-pci：多个进程同时读写；卸载、开着文件重启之后 VMM 的 fd 都回到挂载前的数量")
    t.head("边界")
    fs.bounds_case(t, "virtio-fs", "mount -t virtiofs")
    fs.owner_case(
        t, "virtio-fs", "mount -t virtiofs",
        "virtio-fs：owner=1000 时 guest 的 1000 号用户能新建、改写、改名，别的普通用户不能")


def manual_guide() -> None:
    vmtest.guide("同一件事由 VMM 自己做和交给 virtiofsd 做，各要多久",
                 "mkdir -p build/tmp/share && rm -f build/tmp/fs.sock\n"
                 "measure() {\n"
                 "  python3 tests/guest_shell.py --timeout 60 \\\n"
                 "    --cmd 'mkdir -p /mnt; mount -t virtiofs t /mnt; cd /mnt; for i in 1 2 3 4; "
                 "do dd if=/dev/zero of=f bs=1M count=256 conv=notrunc; done; dd if=f of=/dev/null "
                 "bs=4k count=20000 iflag=direct; rm f' \\\n"
                 "    --stop 'poweroff -f' -- build/vmm --mode linux --smp 2 --mem 1G "
                 "--mem-backend memfd \\\n"
                 "    --device virtio-fs-pci,tag=t,$1 --initrd build/initramfs.cpio.gz "
                 "guest-kernel/vmlinux | grep copied\n"
                 "}\n"
                 "measure shared-dir=build/tmp/share\n"
                 "/usr/lib/virtiofsd --socket-path build/tmp/fs.sock --shared-dir build/tmp/share &\n"
                 "until [ -S build/tmp/fs.sock ]; do sleep 0.1; done\n"
                 "measure vhost-user=build/tmp/fs.sock",
                 "两边的第一次写都明显比后三次慢：guest 的页缓存第一次用到这些内存，每页都要 host 现分配。\n"
                 "后三次和最后的小块读才是后端的差别，内置的不慢于 virtiofsd")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
