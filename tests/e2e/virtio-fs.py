#!/usr/bin/env python3
# tests/e2e/virtio-fs.py — virtiofsd 导出的 host 目录：创建、删除、重命名、权限、链接、mmap 在 guest 和 host 两侧一致，重启后重新挂载，virtiofsd 崩溃时指名报错
#
#   virtio-fs-pci / virtio-fs-mmio 把 virtiofsd 导出的 host 目录交给 guest，guest
#   用 mount -t virtiofs 挂载。创建、删除、重命名、权限、链接和 mmap 的结果在两侧
#   一致；guest 重启后能重新挂载；virtiofsd 死掉时 VMM 指名报错、VM 继续运行
#
# 判据的来源：
#   文件操作的步骤和判据是共享目录共用的一组，见 tests/fs_share.py。
#   hiprio：驱动只把 FORGET 放进 0 号队列，它有中断说明两边对队列编号的理解一致。
#   绕过 VMM：info pci 的 MSI-X 消息数只数 VMM 自己发的，irqfd 直达时是 0。
# 要求非 root 也能跑：virtiofsd 自己建 user namespace，把当前用户映射成 guest 的
# root。chown 到别的用户要占用 subuid，那一个用例单独检查条件。
# 队列数、配置空间的内容由单元测试 vhost_user_test 验证。

import os
import pwd
import re
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import fs_share as fs
import vmtest
from vmtest import Suite


def find_virtiofsd() -> str | None:
    # 发行版把它装在不同的位置，都不在 PATH 里
    candidates = [os.environ.get("VIRTIOFSD", ""), shutil.which("virtiofsd") or "",
                  "/usr/lib/virtiofsd", "/usr/libexec/virtiofsd", "/usr/lib/qemu/virtiofsd"]
    for path in candidates:
        if path and os.path.isfile(path) and os.access(path, os.X_OK):
            return path
    return None


def map_self() -> list[str]:
    # 当前用户在 guest 里是 root
    return ["--uid-map", f":0:{os.getuid()}:1:", "--gid-map", f":0:{os.getgid()}:1:"]


# 起 virtiofsd，参数是附加的选项。只服务一个连接，VMM 断开后自己退出。它开始监听
# 之后才打印 Waiting
def start_backend(t: Suite, vfsd: str, share: Path, sock: Path, *opts: str) -> vmtest.Proc:
    sock.unlink(missing_ok=True)
    p = t.start("virtiofsd", vfsd, "--socket-path", sock, "--shared-dir", share, *opts)
    try:
        p.err.wait("Waiting for vhost-user socket connection")
    except vmtest.Failed as e:
        raise vmtest.Failed(f"virtiofsd did not start: {e}: {p.err.text}") from None
    return p


def wait_backend(backend: vmtest.Proc) -> int:
    """virtiofsd 自己退出时的退出码。时限兜的是它没有退出。"""
    return backend.wait(timeout=30)


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")
    # 这一组的命令都在启动 guest 之前结束
    with t.case("缺 tag= 或 vhost-user= 时报错") as c:
        c.refuses("missing property 'tag'", "--device", "virtio-fs-pci,vhost-user=/x")
        c.refuses("virtio-fs-pci: needs either shared-dir= or vhost-user=", "--device",
                  "virtio-fs-pci,tag=t")
    with t.case("tag 超过 36 字节时报错") as c:
        c.refuses("virtio-fs-mmio: tag= must be 1 to 36 bytes, got 37", "--device",
                  f"virtio-fs-mmio,vhost-user=/x,tag={'x' * 37}")
    with t.case("不接受 packed=on") as c:
        c.refuses("virtio-fs-pci: packed= does not apply to a vhost-user= device", "--device",
                  "virtio-fs-pci,vhost-user=/x,tag=t,packed=on")
    with t.case("--device help 列出两种类型") as c:
        r = subprocess.run([t.paths.vmm, "--device", "help"], capture_output=True, text=True)
        c.eq("exit code", r.returncode, 0)
        c.match(r.stdout, r"virtio-fs-pci .*tag=NAME")
        c.match(r.stdout, r"virtio-fs-mmio .*tag=NAME")
    with t.case("virtiofsd 没有启动时报错") as c:
        none = t.work / "none"
        c.refuses(f"virtio-fs-pci: cannot connect to the vhost-user back end {none}: "
                  "No such file or directory",
                  "--mem-backend", "memfd", "--device", f"virtio-fs-pci,vhost-user={none},tag=t")


def share_boot(t: Suite, vfsd: str, type_: str, tag: str, bus_path: str, *,
               check_queues: bool = False) -> None:
    share = t.work / "share"
    fs.fresh_share(share)
    sock = t.work / "fs.sock"
    name = f"{type_}：两侧的改动互相可见，重启后重新挂载"
    with t.case(name) as c:
        backend = start_backend(t, vfsd, share, sock, *map_self())
        pid = backend.popen.pid
        try:
            g = t.vmm(type_, "--mem-backend", "memfd",
                      "--device", f"{type_},vhost-user={sock},tag={tag}", mem="512M", smp=2)

            def extra(c, g):
                c.eq("virtiofs tag", g.out("cat /sys/fs/virtiofs/*/tag"), tag)
                fs.map_guest_writes(c, g, share)
                fs.map_host_writes(c, g, share)
                counts = fs.irq_counts(g, "hiprio", "requests.0")
                pci_info = g.monitor("info pci")
                if check_queues:
                    c.true(f"FORGET went through the hiprio queue, requests through the other "
                           f"one: {counts}", all(n > 0 for n in counts.values()))
                    c.match(pci_info, r"virtio-fs-pci: MSI-X .*messages sent 0([^0-9]|$)")

            fs.share_case(c, g, share, f"mount -t virtiofs {tag} /mnt", bus_path, extra)
            c.has(g.log, f"{type_}: vhost-user back end {sock} (pid {pid})")
            c.has(g.log, f'{type_}: file system "{tag}", 1 request queues')
            c.lacks(g.log, "lost the vhost-user back end")
            c.eq("virtiofsd exits cleanly after the VMM", wait_backend(backend), 0)
        finally:
            backend.kill()


def owner_tests(t: Suite, vfsd: str) -> None:
    t.head("文件属主")
    user = pwd.getpwuid(os.getuid()).pw_name

    def range_start(path: str) -> int | None:
        try:
            text = Path(path).read_text()
        except OSError:
            return None
        m = re.search(rf"^{re.escape(user)}:(\d+):", text, re.M)
        return int(m[1]) if m else None

    uid, gid = range_start("/etc/subuid"), range_start("/etc/subgid")
    if not shutil.which("newuidmap") or uid is None or gid is None:
        t.skip("chown 到别的用户",
               f"needs newuidmap and a range for {user} in /etc/subuid and /etc/subgid")
        return
    share = t.work / "share"
    fs.fresh_share(share)
    sock = t.work / "fs.sock"
    opts = [*map_self(), "--uid-map", f":1:{uid}:1000:", "--gid-map", f":1:{gid}:1000:"]
    with t.case("chown 和别的用户新建的文件，在 host 上是映射后的属主") as c:
        backend = start_backend(t, vfsd, share, sock, *opts)
        try:
            g = t.vmm("owner", "--mem-backend", "memfd",
                      "--device", f"virtio-fs-pci,vhost-user={sock},tag=t", mem="256M")
            g.run("mkdir -p /mnt; mount -t virtiofs t /mnt")
            g.run("cd /mnt && chown 5:6 hello && chmod 777 . && chpst -u 7:8 touch mine")
            c.eq("guest owners",
                 g.out("cd /mnt && stat -c '%n %u:%g' hello mine").splitlines(),
                 ["hello 5:6", "mine 7:8"])
            hello, mine = os.stat(share / "hello"), os.stat(share / "mine")
            c.eq("host owner of hello", (hello.st_uid, hello.st_gid), (uid + 4, gid + 5))
            c.eq("host owner of mine", (mine.st_uid, mine.st_gid), (uid + 6, gid + 7))
            g.run("rm -f /mnt/hello /mnt/mine")
            c.eq("exit code", g.poweroff(), 0)
            c.eq("virtiofsd exits cleanly after the VMM", wait_backend(backend), 0)
        finally:
            backend.kill()


def crash_tests(t: Suite, vfsd: str) -> None:
    t.head("virtiofsd 崩溃")
    share = t.work / "share"
    fs.fresh_share(share)
    sock = t.work / "fs.sock"
    other = t.work / "other.img"
    with open(other, "wb") as f:
        f.truncate(1 << 20)
    with t.case("virtiofsd 被 kill -9：VMM 指名报错，VM 和别的设备继续工作，重启后没有这个设备") as c:
        backend = start_backend(t, vfsd, share, sock)
        pid = backend.popen.pid
        try:
            g = t.vmm("crash", "--mem-backend", "memfd",
                      "--device", f"virtio-fs-pci,vhost-user={sock},tag=t",
                      "--drive", f"id=o,file={other}", "--device", "virtio-blk-pci,drive=o",
                      mem="256M", smp=2)
            g.run("mkdir -p /mnt; mount -t virtiofs t /mnt")
            c.eq("hello before virtiofsd is killed", g.out("cat /mnt/hello"), "from the host")
            backend.kill()
            # Linux 的 virtiofs 驱动不处理 NEEDS_RESET，发给死掉的后端的请求永远等不到回复：访问
            # 挂载点的命令放在后台，重启用 -n 跳过 sync，因为 sync 会等每个文件系统
            g.start("cat /mnt/mapped > /dev/null 2>&1")
            w = g.run("dd if=/dev/urandom of=/dev/vda bs=4k count=8 oflag=direct 2>/dev/null",
                      check=False)
            c.eq("other device write exit code", w.rc, 0)
            with g.reboot():
                g.start("reboot -n -f")
            r = g.run("mkdir -p /mnt; mount -t virtiofs t /mnt", check=False)
            c.true(f"mount after reset fails, exit code {r.rc}", r.rc != 0)
            c.eq("exit code", g.poweroff(), 0)
            c.has(g.log, f"virtio-fs-pci: lost the vhost-user back end {sock} (pid {pid}): "
                         "it closed the connection")
            c.has(g.log, "device needs reset: the vhost-user back end is gone")
            c.has(g.log, f"FEATURES_OK refused: the vhost-user back end {sock} is gone")
            c.lacks(g.console, "Kernel panic")
        finally:
            backend.kill()


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    if not fs.BUSYBOX:
        t.skip("共享目录用例", "install busybox or set BUSYBOX=/path/to/busybox")
        return
    cmdline_cases(t)
    vfsd = find_virtiofsd()
    if not vfsd:
        t.skip("virtiofsd 用例", "install virtiofsd or set VIRTIOFSD=/path/to/virtiofsd")
        return
    t.head("共享目录")
    share_boot(t, vfsd, "virtio-fs-pci", "share", r"pci0000:00/0000:00:[0-9a-f.]+/virtio0",
               check_queues=True)
    # tag 占满 36 字节时没有结尾的 0
    share_boot(t, vfsd, "virtio-fs-mmio", "a-tag-that-fills-the-whole-36-bytes.",
               r".*LNRO0005:[0-9]+/virtio0")
    owner_tests(t, vfsd)
    crash_tests(t, vfsd)


def manual_guide() -> None:
    vmtest.guide("host 改了文件，guest 里只看映射的进程什么时候看到",
                 "mkdir -p build/tmp/share && echo AAAA > build/tmp/share/m && "
                 "rm -f build/tmp/fs.sock\n"
                 "/usr/lib/virtiofsd --socket-path build/tmp/fs.sock --shared-dir build/tmp/share &\n"
                 "until [ -S build/tmp/fs.sock ]; do sleep 0.1; done\n"
                 "python3 tests/guest_shell.py --timeout 60 \\\n"
                 "  --cmd 'mkdir -p /mnt; mount -t virtiofs t /mnt; cd /mnt' \\\n"
                 "  --cmd 'mapfile wait m BBBB 5 nostat > /tmp/o & "
                 "until [ -s /tmp/o ]; do usleep 10000; done' \\\n"
                 "  --host 'printf BBBB | dd of=build/tmp/share/m conv=notrunc 2>/dev/null' \\\n"
                 "  --cmd 'wait; cat /tmp/o; cat m' \\\n"
                 "  --stop 'poweroff -f' -- build/vmm --mode linux --mem 256M --mem-backend memfd \\\n"
                 "  --device virtio-fs-pci,vhost-user=build/tmp/fs.sock,tag=t \\\n"
                 "  --initrd build/initramfs.cpio.gz guest-kernel/vmlinux",
                 "映射那边先是 mapped AAAA，5 秒后是 stale AAAA，紧接着的 cat m 却是 BBBB。\n"
                 "映射好的页来自 guest 的页缓存，读它不产生任何请求；打开或 stat 文件时 guest 才向 "
                 "host 核对。\n去掉 nostat 再跑一次：1 秒左右就出现 mapped BBBB")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
