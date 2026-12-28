#!/usr/bin/env python3
"""tests/fs_share.py — 共享目录的 e2e 共用步骤：同一组文件操作，换一种设备或后端再跑一遍

virtio-fs-server、virtio-9p、virtio-fs 共用。判据的来源：
  两侧一致：同一条命令（manifest）分别在 guest 的挂载点和 host 的目录里执行，两边都用
    BusyBox，输出逐行相同。它列出每个文件的类型和权限、大小、硬链接数、符号链接的目标和
    内容摘要。只比较两边不够：两边可能都没有变，所以每一步另外核对一个具体的结果。
  资源：/proc/VMM_PID/fd 的条数。挂载前是基线，两次比较之间 guest 全部归还。
  属主：VMM 以普通用户运行，只能新建属于自己的文件，它在 guest 里就是 root；别人的文件
    显示为 65534，权限由 host 内核检查。
  等 1.5 秒：guest 可以把目录项和属性缓存 1 秒，host 改了文件之后，guest 到期重新核对才
    保证看到。
  出错方式由 host 的文件系统决定，guest 里的 BusyBox 把错误码翻译成文字。
"""

import difflib
import os
import pwd
import shlex
import shutil
import subprocess
import time
from pathlib import Path
from typing import Callable

from vmm_counters import count_fds
from vmtest import Case, Failed, Guest, Suite

BUSYBOX = os.environ.get("BUSYBOX") or shutil.which("busybox")

# guest 里的改动，每一类操作至少一个
GUEST_CHANGES = (
    "echo new > created; head -c 2000000 /dev/urandom > big; echo more >> hello; "
    "truncate -s 100 sub/random; mkdir -p d1/d2; mv big d1/d2/renamed; "
    "echo old > victim; echo winner > w; mv w victim; ln created hard; "
    "ln -s d1/d2 dirlink; chmod 4711 created; rm link; rmdir sub/deep; mv d1/d2 moved"
)
# 每个进程各写各读一批文件，几条请求同时在途。校验和不对、少一个文件或残留都会改变输出
PARALLEL = (
    'work() { mkdir p$1; for i in $(seq 60); do head -c $((i * 3000)) /dev/urandom > p$1/$i; '
    'sha256sum p$1/$i >> /tmp/sums$1; mv p$1/$i p$1/m$i; done; '
    'sed -i "s# p$1/# p$1/m#" /tmp/sums$1; sha256sum -c /tmp/sums$1 | grep -c OK; }'
)


def host_busybox(*argv: object) -> str:
    assert BUSYBOX is not None
    r = subprocess.run([BUSYBOX, *map(str, argv)], capture_output=True, text=True)
    if r.returncode:
        raise Failed(f"busybox {shlex.join(map(str, argv))}: {r.stderr}")
    return r.stdout


def manifest(path: str) -> str:
    return ("cd " + shlex.quote(path) + " && find . | sort | while read -r f; do "
            "echo \"$f $(stat -c '%f %h' \"$f\") $(readlink \"$f\") "
            "$([ -f \"$f\" ] && echo $(stat -c %s \"$f\") $(sha256sum < \"$f\"))\"; done")


def guest_manifest(g: Guest, path: str) -> str:
    return g.out(manifest(path))


def host_manifest(share: Path) -> str:
    return host_busybox("sh", "-c", manifest(str(share))).rstrip("\n")


def fresh_share(share: Path) -> None:
    shutil.rmtree(share, ignore_errors=True)
    (share / "sub" / "deep").mkdir(parents=True)
    (share / "hello").write_text("from the host\n")
    (share / "sub" / "random").write_bytes(os.urandom(3000000))
    os.chmod(share / "sub" / "random", 0o640)
    (share / "link").symlink_to("sub/random")
    (share / "mapped").write_bytes(b"AAAAAAAA" + b"0" * 8192)


def same_tree(c: Case, what: str, guest: str, host: str) -> None:
    if guest and guest == host:
        return
    diff = list(difflib.unified_diff(host.splitlines(), guest.splitlines(), "host", "guest",
                                     lineterm=""))[:20]
    c.fail(f"{what}: the guest and the host see the same tree\n" + "\n".join(diff))


def guest_errors(c: Case, g: Guest) -> None:
    r = g.run("cd /mnt && cat nothing", check=False)
    c.eq("cat missing file exit code", r.rc, 1)
    c.has(r.err, "cat: can't open 'nothing': No such file or directory")
    r = g.run("cd /mnt && mkdir sub", check=False)
    c.eq("mkdir existing directory exit code", r.rc, 1)
    c.has(r.err, "mkdir: can't create directory 'sub': File exists")
    r = g.run("cd /mnt && rmdir sub", check=False)
    c.eq("rmdir non-empty directory exit code", r.rc, 1)
    c.has(r.err, "rmdir: 'sub': Directory not empty")
    r = g.run("cd /mnt && echo x > sub", check=False)
    c.true(f"writing a file over a directory fails, exit code {r.rc}", r.rc != 0)
    g.run("cd /mnt && chmod 600 victim")
    r = g.run("cd /mnt && chpst -u 5:5 cat victim", check=False)
    c.eq("cat as another user exit code", r.rc, 1)
    c.has(r.err, "cat: can't open 'victim': Permission denied")


def host_changes(share: Path) -> None:
    (share / "from-host").write_text("host\n")
    (share / "hello").unlink()
    (share / "victim").rename(share / "victim2")
    with open(share / "created", "a") as f:
        f.write("tail\n")
    os.chmod(share / "moved", 0o700)
    (share / "hd").mkdir()
    (share / "moved").rename(share / "hd" / "moved")


# share_case 的附加步骤：guest 通过共享映射写的内容 host 能看到；host 改了文件之后，guest
# 里已经存在的映射也跟着变。后一条要求协议能让 guest 的缓存作废，不是每种都有
def map_guest_writes(c: Case, g: Guest, share: Path) -> None:
    r = g.run("cd /mnt && mapfile write mapped BBBBBBBB", check=False)
    c.eq("mapfile write exit code", r.rc, 0)
    c.eq("first 8 bytes on the host", (share / "mapped").read_bytes()[:8], b"BBBBBBBB")


def map_host_writes(c: Case, g: Guest, share: Path) -> None:
    wait = g.start("cd /mnt && mapfile wait mapped CCCCCCCC 20")
    wait.out.wait(r"^mapped BBBBBBBB$")
    with open(share / "mapped", "r+b") as f:
        f.write(b"CCCCCCCC")
    wait.wait()
    c.eq("mapping in the guest follows the host", wait.out.text.splitlines(),
         ["mapped BBBBBBBB", "mapped CCCCCCCC"])


def irq_counts(g: Guest, *names: str, timeout: float = 5.0) -> dict[str, int]:
    """让内核丢掉缓存，被丢掉的文件会引出 FORGET，等到第一个队列有了中断（最多 5 秒），
    再返回各参数命名的队列的中断数。"""
    # agent 每次新开 shell，不继承挂载时的工作目录。必须遍历共享目录才能让驱动归还它的目录项。
    g.run("echo 3 > /proc/sys/vm/drop_caches && ls -lR /mnt > /dev/null && "
          "echo 3 > /proc/sys/vm/drop_caches")
    deadline = time.monotonic() + timeout
    while True:
        counts = {name: 0 for name in names}
        lines = g.out("cat /proc/interrupts").splitlines()
        cpus = len(lines[0].split())
        for line in lines[1:]:
            parts = line.split()
            if len(parts) < 3:
                continue
            for name in names:
                if parts[-1].endswith("-" + name):
                    counts[name] += sum(map(int, parts[1:1 + cpus]))
        if counts[names[0]] or time.monotonic() >= deadline:
            return counts
        time.sleep(0.02)


def share_case(c: Case, g: Guest, share: Path, mount: str, expect_bus: str,
               extra: Callable[[Case, Guest], None] | None = None) -> None:
    """mount 是在 guest 里把共享目录挂到 /mnt 的命令。附加的步骤在第一次启动的末尾执行，
    随后 guest 在写文件的途中重启，重新挂载，再正常卸载。"""
    g.run(f"mkdir -p /mnt; {mount}")
    c.eq("hello after mount", g.out("cat /mnt/hello"), "from the host")
    bus = g.out("readlink -f /sys/bus/virtio/devices/virtio0")
    c.match(bus, f"^/sys/devices/{expect_bus}")
    same_tree(c, "G1", guest_manifest(g, "/mnt"), host_manifest(share))
    g.run("set -e; cd /mnt; " + GUEST_CHANGES)
    g2 = guest_manifest(g, "/mnt")
    same_tree(c, "G2", g2, host_manifest(share))
    c.has(g2, "./created 89c9 2  4")
    c.has(g2, "./dirlink a1ff 1 d1/d2")
    c.match(g2, r"^\./sub/random 81a0 1  100")
    c.match(g2, r"^\./moved/renamed 81a4 1  2000000")
    c.lacks(g2, "./link ")
    c.lacks(g2, "./sub/deep")
    guest_errors(c, g)
    host_changes(share)
    # guest 可以把目录项和属性缓存 1 秒，host 改了文件之后，guest 到期重新核对才保证看到
    g.run("sleep 1.5")
    g3 = guest_manifest(g, "/mnt")
    same_tree(c, "G3", g3, host_manifest(share))
    c.has(g3, "./from-host")
    c.has(g3, "./hd/moved/renamed")
    c.has(g3, "./victim2")
    c.lacks(g3, "./hello")
    if extra:
        extra(c, g)
    with g.reboot():
        g.start("cd /mnt; dd if=/dev/zero of=inflight bs=1M count=200 2>/dev/null & "
                "exec 3<created; rm created; reboot -f")
    g.run(f"mkdir -p /mnt; {mount}")
    g.run("cd /mnt && rm -f inflight")
    c.eq("file written on the host after the reboot", g.out("cat /mnt/from-host"), "host")
    same_tree(c, "G4", guest_manifest(g, "/mnt"), host_manifest(share))
    umount = g.run("cd / && umount /mnt", check=False)
    c.eq("umount exit code", umount.rc, 0)
    rc = g.poweroff()
    c.eq("exit code", rc, 0)
    c.has(g.log, "guest requested reset via i8042")
    c.has(g.log, "guest requested poweroff via ACPI S5")
    c.lacks(g.console, "Kernel panic")
    c.lacks(g.log, "needs reset")


def resource_case(t: Suite, type_: str, mount_tmpl: str, held: int, name: str) -> None:
    """给由 VMM 自己执行请求的后端。type_ 是 --device 的类型；mount_tmpl 是挂载命令的前半段；
    held 是列过一个 700 个文件的目录、并开着一个文件时，VMM 至少多出的 fd 数。"""
    share = t.work / "share"
    fresh_share(share)
    many = share / "many"
    many.mkdir()
    for i in range(1, 701):
        (many / str(i)).touch()
    g = t.vmm("resource", "--device", f"{type_},shared-dir={share},tag=t", mem="512M", smp=2)
    mount = f"mkdir -p /mnt; {mount_tmpl} t /mnt"
    with t.case(name) as c:
        g.wait_boot()
        before = count_fds(g)
        g.run(mount)
        c.eq("entries in many", g.out("cd /mnt && ls -l many | grep -c '^-'"), "700")
        holder = g.start("set -e; cd /mnt; exec 3<mapped; echo OPEN; "
                         "while [ ! -e /tmp/close-fd ]; do sleep 0.05; done")
        holder.out.wait("^OPEN$")
        mounted = count_fds(g)
        g.run("touch /tmp/close-fd")
        holder.wait()
        g.run("rm -f /tmp/close-fd")
        r = g.run(f"cd /mnt && {PARALLEL}; for p in 1 2 3 4; do work $p > /tmp/ok$p & done; "
                  "wait", check=False)
        c.eq("parallel work exit code", r.rc, 0)
        c.eq("each worker verified its files", [g.out(f"cat /tmp/ok{p}") for p in (1, 2, 3, 4)],
             ["60"] * 4)
        same_tree(c, "G1", guest_manifest(g, "/mnt"), host_manifest(share))
        line = g.out("set -e; cd /mnt; exec 3<hello; rm -r p? hello; read -r l <&3; echo \"$l\"; "
                     "exec 3<&-; cd /; umount /mnt")
        c.eq("read through the open fd after unlink", line, "from the host")
        unmounted = count_fds(g)
        g.run(mount)
        g.out("ls -l /mnt/many > /dev/null")
        # 管道没有写端，打开会一直阻塞，让 fd 3 保持到复位。
        holder = g.start("set -e; cd /mnt; exec 3<mapped; mkfifo /tmp/hold; echo OPEN; cat /tmp/hold")
        holder.out.wait("^OPEN$")
        mounted2 = count_fds(g)
        with g.reboot():
            g.start("reboot -f")
        g.run("true")
        after = count_fds(g)
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.true(f"fds mounted ({mounted}) at least {held} above baseline ({before})",
               mounted >= before + held)
        c.eq("fds after unmount", unmounted, before)
        c.true(f"fds mounted again ({mounted2}) at least {held} above baseline ({before})",
               mounted2 >= before + held)
        c.eq("fds after a reboot", after, before)
        c.lacks(g.console, "Kernel panic")


def bounds_case(t: Suite, name: str, mount_tmpl: str) -> None:
    """给由 VMM 自己执行请求的后端。设备类型是 name-pci 和 name-mmio。"""
    if os.geteuid() == 0:
        t.skip("属主与共享目录之外的文件", "run as an ordinary user")
        return
    share = t.work / "share"
    fresh_share(share)
    secret = t.work / "secret"
    secret.write_text("secret\n")
    (share / "abs").symlink_to(secret)
    (share / "rel").symlink_to("../secret")
    os.mkfifo(share / "pipe")
    g = t.vmm("bounds", "--device", f"{name}-pci,shared-dir={share},tag=t",
              "--device", f"{name}-mmio,shared-dir=/etc,tag=etc", mem="256M")
    with t.case(f"{name}：两个共享目录，属主的映射，符号链接和 .. 走不出去") as c:
        g.run(f"mkdir -p /mnt /etc2; {mount_tmpl} t /mnt && {mount_tmpl} etc /etc2")
        c.eq("owners of the shared files",
             g.out("cd /mnt && stat -c '%n %u:%g' hello /etc2/passwd").splitlines(),
             ["hello 0:0", "/etc2/passwd 65534:65534"])
        r = g.run("cd /mnt && cat rel", check=False)
        c.eq("cat a broken relative link exit code", r.rc, 1)
        c.has(r.err, "cat: can't open 'rel': No such file or directory")
        c.eq("where the absolute symlink points", g.out("readlink /mnt/abs"), str(secret))
        parent = g.out("ls /mnt/..")
        c.true("the guest listed its root", "mnt" in parent.splitlines())
        c.lacks(parent, "secret")
        r = g.run("touch /etc2/x", check=False)
        c.eq("touch in the read-only share exit code", r.rc, 1)
        c.has(r.err, "touch: /etc2/x: Permission denied")
        r = g.run("cat /etc2/shadow", check=False)
        c.eq("cat shadow exit code", r.rc, 1)
        c.has(r.err, "cat: can't open '/etc2/shadow': Permission denied")
        r = g.run("cd /mnt && chown 5:6 hello", check=False)
        c.eq("chown exit code", r.rc, 1)
        c.has(r.err, "chown: hello: Operation not permitted")
        g.run("cd /mnt && chmod 777 .")
        r = g.run("cd /mnt && chpst -u 7:8 touch mine", check=False)
        c.eq("touch as another user exit code", r.rc, 1)
        c.has(r.err, "touch: mine: Operation not permitted")
        r = g.run("cd /mnt && mknod disk b 254 0", check=False)
        c.eq("mknod exit code", r.rc, 1)
        c.has(r.err, "mknod: disk: Operation not permitted")
        c.eq("through the fifo",
             g.out("cd /mnt && { cat pipe & echo through > pipe; wait; }"), "through")
        out = host_busybox("ls", share)
        c.eq("host share entries", " ".join(out.split()), "abs hello link mapped pipe rel sub")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.lacks(g.console, "Kernel panic")


def owner_case(t: Suite, name: str, mount_tmpl: str, case_name: str) -> None:
    """guest 里的普通用户在共享目录里干活。"""
    share = t.work / "share"
    fresh_share(share)
    g = t.vmm("owner", "--device", f"{name}-pci,shared-dir={share},tag=t,owner=1000",
              mem="256M")
    with t.case(case_name) as c:
        g.run("dmesg -n 1; mkdir -p /mnt; " + f"{mount_tmpl} t /mnt")
        c.eq("owners in the mounted directory",
             g.out("cd /mnt && stat -c '%n %u:%g' . hello").splitlines(),
             [". 1000:1000", "hello 1000:1000"])
        g.run("cd /mnt && chpst -u 1000:1000 sh -c 'umask 022; mkdir out && echo one > out/a && "
              "echo two >> out/a && chmod 600 out/a && mv out/a out/b'")
        c.eq("new file by the owner", g.out("cd /mnt && stat -c '%n %a %u:%g' out/b"),
             "out/b 600 1000:1000")
        r = g.run("cd /mnt && chpst -u 7:8 touch other", check=False)
        c.true("another user cannot create a file", r.rc != 0)
        c.has(r.err, "touch: other: ")
        g.run("cd /mnt && echo three > byroot")
        c.eq("file created by root", g.out("cd /mnt && stat -c '%n %u:%g' byroot"),
             "byroot 1000:1000")
        g.run("cd /mnt && chpst -u 1000:1000 sh -c 'echo four >> byroot'")
        c.eq("append by the owner", (share / "byroot").read_text(), "three\nfour\n")
        st = os.stat(share / "byroot")
        c.eq("owner of byroot on the host", pwd.getpwuid(st.st_uid).pw_name,
             pwd.getpwuid(os.getuid()).pw_name)
        c.eq("contents written by the owner", (share / "out" / "b").read_text(), "one\ntwo\n")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        c.lacks(g.console, "Kernel panic")
