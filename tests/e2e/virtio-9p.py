#!/usr/bin/env python3
# tests/e2e/virtio-9p.py — 9P2000.L 共享目录：与 virtio-fs 相同的一组文件操作两侧一致，多个实例各自导出，碰不到共享目录之外的东西，卸载或重启后不留下打开的 host 文件
#
#   --device virtio-9p-pci,shared-dir=PATH,tag=NAME 让 guest 用 9P2000.L 挂载一个 host 目
#   录。文件操作的结果和错误码与 host 一致；共享目录之外的东西碰不到；几个共享目录互不
#   影响；卸载或重启后不留下打开的 host 文件
#
# 判据的来源：
#   文件操作、资源和边界的步骤与判据是共享目录共用的一组，见 tests/fs_share.py，
#     virtio-fs 通过的也是这一组。
#   tag：Linux 的驱动把配置空间里的名字放在 sysfs 的 mount_tag 里。
#   缓存：9P 没有让 guest 的缓存作废的办法。cache=mmap 的挂载在每次打开时重新取得文
#     件，所以 host 的改动在下一次打开时看到；guest 正在映射着的页不会跟着变，这是协议
#     的限制，也是和 virtio-fs 不同的地方，所以不要求。
#
# 名字里的 .. 和 /、伪造的 fid 和长度要由不守规矩的客户端发出，Linux 的驱动做不到，由单
# 元测试 p9_server_test 和 virtio_9p_test 验证。

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import fs_share as fs
import vmtest
from vmtest import Suite

MOUNT_9P = "mount -t 9p -o trans=virtio,version=9p2000.L"


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")
    with t.case("没有 tag=、tag 太长、共享的不是目录时报错") as c:
        none = t.work / "none"
        file = t.work / "file"
        file.touch()
        c.refuses("missing property 'tag'", "--device", "virtio-9p-pci,shared-dir=/tmp")
        c.refuses("virtio-9p-pci: tag= must be 1 to 255 bytes, got 256",
                  "--device", f"virtio-9p-pci,shared-dir=/tmp,tag={'0' * 256}")
        c.refuses(f"virtio-9p-pci: cannot share {none}: No such file or directory",
                  "--device", f"virtio-9p-pci,shared-dir={none},tag=t")
        c.refuses(f"virtio-9p-pci: cannot share {file}: Not a directory",
                  "--device", f"virtio-9p-pci,shared-dir={file},tag=t")


def share_boot(t: Suite, type_: str, tag: str, bus_path: str, opts: str, *,
               extra_map: bool = False) -> None:
    share = t.work / "share"
    fs.fresh_share(share)
    name = f"{type_}（{opts}）：两侧的改动互相可见，重启后重新挂载"
    with t.case(name) as c:
        g = t.vmm(type_, "--device", f"{type_},shared-dir={share},tag={tag}", mem="512M", smp=2)

        def extra(c, g):
            mount_tag = g.out('cat /sys/bus/virtio/drivers/9pnet_virtio/virtio0/mount_tag '
                              '| tr -d "\\0"')
            c.eq("9p mount tag", mount_tag, tag)
            r = g.run("cd /mnt && flock hello2 echo ok", check=False)
            c.eq("flock exit code", r.rc, 0)
            c.eq("flock output", r.out.strip(), "ok")
            r = g.run("cd /mnt && dd if=/dev/zero of=synced bs=4k count=3 conv=fsync 2>/dev/null",
                      check=False)
            c.eq("fsync write exit code", r.rc, 0)
            c.eq("size of the synced file", g.out("stat -c %s /mnt/synced"), "12288")
            c.eq("filesystem magic", g.out("stat -f -c %t /mnt"), "1021997")
            df_lines = [line for line in g.out("df /mnt").splitlines() if "/mnt" in line]
            c.eq("df lines for /mnt", len(df_lines), 1)
            if extra_map:
                fs.map_guest_writes(c, g, share)

        fs.share_case(c, g, share, f"{MOUNT_9P},{opts} {tag} /mnt", bus_path, extra)
        c.has(g.log, f'{type_}: sharing {share} as "{tag}"')
        c.has(g.log, f"{type_}: mounted by the guest, 9P2000.L")


def instance_tests(t: Suite) -> None:
    t.head("多个实例")
    share = t.work / "share"
    fs.fresh_share(share)
    second = t.work / "second"
    second.mkdir()
    (second / "name").write_text("second\n")
    g = t.vmm("instances", "--device", f"virtio-9p-pci,shared-dir={share},tag=one",
              "--device", f"virtio-9p-pci,shared-dir={second},tag=two", mem="256M", smp=2)
    with t.case("两个设备各自导出一个目录，同一个设备可以再次挂载") as c:
        g.run(f"dmesg -n 1; mkdir -p /mnt /mnt2; {MOUNT_9P} one /mnt; {MOUNT_9P} two /mnt2")
        c.eq("files in the two mounts", (g.out("cat /mnt/hello"), g.out("cat /mnt2/name")),
             ("from the host", "second"))
        r = g.run(f"{MOUNT_9P} other /mnt2", check=False)
        c.true(f"mounting an unknown tag fails, exit code {r.rc}", r.rc != 0)
        c.has(r.err, "mount: mounting other on /mnt2 failed: No such file or directory")
        g.run("cp /mnt/sub/random /mnt2/copy")
        g.run("cmp /mnt/sub/random /mnt2/copy")
        g.run("mv /mnt/hello /mnt2/hello")
        entries = g.out("ls /mnt").splitlines()
        c.true("the first mount still lists files", "mapped" in entries)
        c.true("hello gone from the first mount", "hello" not in entries)
        c.eq("hello moved to the second mount", g.out("cat /mnt2/hello"), "from the host")
        g.run("umount /mnt")
        c.eq("second mount still readable", g.out("cat /mnt2/hello"), "from the host")
        g.run(f"{MOUNT_9P} one /mnt")
        c.eq("entries after remount", sorted(g.out("ls /mnt").splitlines()), ["link", "mapped", "sub"])
        original = (share / "sub" / "random").read_bytes()
        c.eq("original file size", len(original), 3000000)
        c.true("copy on the host matches the original", (second / "copy").read_bytes() == original)
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.lacks(g.console, "Kernel panic")


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    if not fs.BUSYBOX:
        t.skip("共享目录用例", "install busybox or set BUSYBOX=/path/to/busybox")
        return
    cmdline_cases(t)
    t.head("共享目录")
    share_boot(t, "virtio-9p-pci", "share", r"pci0000:00/0000:00:[0-9a-f.]+/virtio0",
               "cache=mmap,msize=500000", extra_map=True)
    share_boot(t, "virtio-9p-mmio", "a-long-tag-" + "0" * 244,
               r".*LNRO0005:[0-9]+/virtio0", "cache=none")
    instance_tests(t)
    t.head("并发与资源")
    # 客户端丢掉目录项就收回 fid，不像 FUSE 那样留着，只剩打开的文件占着 fd
    fs.resource_case(
        t, "virtio-9p-pci", f"{MOUNT_9P},cache=mmap", 2,
        "virtio-9p-pci：多个进程同时读写；卸载、开着文件重启之后 VMM 的 fd 都回到挂载前的数量")
    t.head("边界")
    fs.bounds_case(t, "virtio-9p", MOUNT_9P)
    fs.owner_case(
        t, "virtio-9p", f"{MOUNT_9P},cache=mmap",
        "virtio-9p：owner=1000 时 guest 的 1000 号用户能新建、改写、改名，别的普通用户不能")


def manual_guide() -> None:
    vmtest.guide("同一组文件操作，9P 和 FUSE 各要多少次请求、多久",
                 "mkdir -p build/tmp/share && cp tests/guest_fs_bench.sh build/tmp/share/\n"
                 "measure() {\n"
                 "  python3 tests/guest_shell.py --timeout 100 \\\n"
                 "    --cmd \"mkdir -p /mnt; mount -t $2 t /mnt; cd /mnt\" "
                 "--cmd 'sh guest_fs_bench.sh' \\\n"
                 "    --stop 'poweroff -f' -- build/vmm --mode linux --smp 2 --mem 1G \\\n"
                 "    --device $1,tag=t,shared-dir=build/tmp/share "
                 "--initrd build/initramfs.cpio.gz \\\n"
                 "    guest-kernel/vmlinux | grep ^BENCH\n"
                 "}\n"
                 "P='9p -o trans=virtio,version=9p2000.L,msize=500000'\n"
                 "measure virtio-fs-pci virtiofs\n"
                 "measure virtio-9p-pci \"$P,cache=mmap\"\n"
                 "measure virtio-9p-pci \"$P,cache=loose\"\n"
                 "measure virtio-9p-pci \"$P,cache=none\"",
                 "小文件：9P 每次操作的请求数是 virtio-fs 的几倍，时间也跟着多。stat-again 一行差别最大，\n"
                 "virtio-fs 在属性的有效期内不用问，9P 每次都问；cache=loose 也不问，代价是看不到 host 的改动。\n"
                 "大块读写：cache=mmap 和 virtio-fs 都是每 1 MiB 一两个请求。cache=none 的请求数取决于 guest "
                 "内核，有的版本每个请求只带一页，这时每 1 MiB 是 256 个")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
