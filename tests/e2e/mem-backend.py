#!/usr/bin/env python3
# tests/e2e/mem-backend.py — guest RAM 的承载内存：memfd 与 hugetlb 共享、大页占用等于 RAM、预分配、锁定与 RLIMIT_MEMLOCK
#
#   guest RAM 可以由匿名内存、memfd 或 hugetlb memfd 承载；memfd 的 fd 能交给别的进程
#   共享同一份 guest RAM；hugetlb 后端占用的大页数等于 guest RAM 的页数，大页不够时启动
#   报错；prealloc 启动时分配全部 RAM；lock 锁住全部 RAM
#
# 判据的来源：memfd 共享和大页占用从 /proc/PID/fd 与 /proc/meminfo 读出；RLIMIT_MEMLOCK
# 由 prlimit 设置；guest 里的页内容由 tests/mem_peer.py 改写并核对。
# 没设 VMLINUX 时只跑裸 payload 的用例。hugetlb 的 Linux 用例需要大页池里有足够的空闲页，
# 不够时 SKIP 并给出预留命令；池子在 host 重启后清空。大页计数是整台机器的，用机器级锁
# 避免同时跑的几份互相干扰。

import resource
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import mem_share
import vmtest
from vmtest import Case, Guest, Suite

SERIAL64 = str(vmtest.ROOT / "build" / "serial64.bin")
MEM_PEER = str(vmtest.TESTS / "mem_peer.py")
# Linux guest 的 RAM：内核加 initramfs 启动到 shell 只碰其中一部分，
# 不预分配时 RSS 明显低于它，这是 prealloc 用例的对照
LINUX_MEM_MIB = 256
# guest 写一个页对齐的标记：新建的 tmpfs 文件独占一页，页里只有标记和 0。
# 标记由算术展开生成，回显的命令行里没有它，host 只会找到文件那一页
MARK = "MB42000126Z"


def payload(t: Suite, args: list[object], memlock: int | None = None) -> vmtest.Proc:
    argv: list[object] = [t.paths.vmm, *args]
    if memlock is not None:
        argv = ["prlimit", f"--memlock={memlock}:", "--", *argv]
    return t.start("vmm", *argv)


def payload_case(t: Suite, name: str, args: list[object], *, memlock: int | None = None,
                 rc: int = 0, err_has: tuple[str, ...] = (), out_has: tuple[str, ...] = (),
                 out_lacks: tuple[str, ...] = ()) -> None:
    with t.case(name) as c:
        p = payload(t, args, memlock)
        c.eq("exit code", p.wait(), rc)
        for s in err_has:
            c.has(p.err, s)
        for s in out_has:
            c.has(p.out, s)
        for s in out_lacks:
            c.lacks(p.out, s)


# 占用 = 已分配出去的 + 已预留还没分配的 = Total - Free + Rsvd
# （Documentation/admin-guide/mm/hugetlbpage.rst）。不预分配时 guest 没碰过的
# 页处于预留状态，两部分合起来必须正好是 guest RAM 的页数
def huge_used() -> int:
    return (mem_share.meminfo("HugePages_Total") - mem_share.meminfo("HugePages_Free")
            + mem_share.meminfo("HugePages_Rsvd"))


def payload_tests(t: Suite) -> None:
    t.head("lock：RLIMIT_MEMLOCK 正好够和差一页（裸 payload）")
    # 判据不看 VMM 自己报的状态：软限制正好等于 RAM 时能启动、少一页就失败，
    # 说明锁住的恰好是整块 RAM。软限制只能在硬限制以内调
    hard = resource.getrlimit(resource.RLIMIT_MEMLOCK)[1]
    if hard != resource.RLIM_INFINITY and hard < 32 << 20:
        t.skip("lock", "RLIMIT_MEMLOCK hard limit is below 32 MiB")
    else:
        for b in ("anon", "memfd"):
            payload_case(t, f"{b},lock=on：软限制等于 32MiB RAM 时启动",
                         ["--mode", "long64", "--mem", "32M", "--mem-backend", f"{b},lock=on",
                          SERIAL64],
                         memlock=32 << 20, rc=0,
                         err_has=(f"guest RAM: 32 MiB, {b}, locked",),
                         out_has=("guest wrote port 0x10: 0x53",))
        payload_case(t, "anon,lock=on：软限制差一页时启动失败，报出限制值",
                     ["--mode", "long64", "--mem", "32M", "--mem-backend", "anon,lock=on",
                      SERIAL64],
                     memlock=(32 << 20) - 4096, rc=1,
                     err_has=("mlock guest RAM (32 MiB): Cannot allocate memory",
                              "RLIMIT_MEMLOCK soft limit: 32764 KiB"),
                     out_lacks=("guest wrote port",))

    t.head("hugetlb：大小不对齐、大页不够时启动报错（裸 payload）")
    if mem_share.meminfo("HugePages_Total") is None:
        t.skip("hugetlb", "host kernel has no hugetlbfs (CONFIG_HUGETLBFS)")
        return
    hpk = mem_share.meminfo("Hugepagesize")
    with vmtest.machine_lock("hugetlb"):
        payload_case(t, "--mem 不是大页的整数倍",
                     ["--mode", "long64", "--mem", f"{hpk + 4}K", "--mem-backend",
                      "memfd,hugetlb=on", SERIAL64],
                     rc=1, err_has=(f"--mem must be a multiple of the huge page size ({hpk} KiB)",))
        # 比池里可用的多要一页：必须在启动时报错，而不是 guest 碰到缺的那一页时
        # VMM 被 SIGBUS 杀掉（退出码 135）
        avail = mem_share.meminfo("HugePages_Free") - mem_share.meminfo("HugePages_Rsvd")
        payload_case(t, f"要的大页比池里可用的多一页（可用 {avail} 页）",
                     ["--mode", "long64", "--mem", f"{(avail + 1) * hpk}K", "--mem-backend",
                      "memfd,hugetlb=on", SERIAL64],
                     rc=1, err_has=("not enough free huge pages",), out_lacks=("guest wrote port",))


def linux_done(c: Case, g: Guest, rc: int) -> None:
    c.eq("exit code", rc, 0)
    c.has(g.log, "guest requested poweroff via ACPI S5")
    c.lacks(g.console, "Kernel panic")


def rewrite_marker(c: Case, g: Guest) -> None:
    """Write the marker in the guest, let mem_peer overwrite it, read it back."""
    # host 改写标记开头，guest 读回 PEER000126Z；命令行里只有 PEER，判据串只能
    # 来自 guest 读到的文件内容
    g.run("printf 'MB%dZ' $((6*7*1000003)) > /tmp/mark")
    peer = subprocess.run([sys.executable, "-I", MEM_PEER, str(g.proc.popen.pid), MARK, "PEER"],
                          capture_output=True, text=True)
    c.eq("mem_peer exit code", peer.returncode, 0)
    c.has(peer.stdout, "MEMPEER ok")
    c.eq("guest reads what the peer wrote", g.out("cat /tmp/mark"), "PEER000126Z")


def memfd_case(t: Suite) -> None:
    with t.case("memfd：host 进程经 /proc/PID/fd 映射 guest RAM 改写 guest 的文件") as c:
        g = t.vmm("memfd", "--mem-backend", "memfd", mem="256M")
        rewrite_marker(c, g)
        shmem = mem_share.status_kib(g.proc.popen.pid, "RssShmem")
        c.true(f"RssShmem {shmem} KiB is below {LINUX_MEM_MIB} MiB", shmem < LINUX_MEM_MIB * 1024)
        c.has(g.log, f"guest RAM: {LINUX_MEM_MIB} MiB, memfd")
        linux_done(c, g, g.poweroff())


def prealloc_case(t: Suite) -> None:
    with t.case("memfd,prealloc=on：启动时整个 guest RAM 已驻留") as c:
        g = t.vmm("prealloc", "--mem-backend", "memfd,prealloc=on", mem="256M")
        g.wait_boot()
        shmem = mem_share.status_kib(g.proc.popen.pid, "RssShmem")
        c.true(f"RssShmem {shmem} KiB is at least {LINUX_MEM_MIB} MiB", shmem >= LINUX_MEM_MIB * 1024)
        c.has(g.log, f"guest RAM: {LINUX_MEM_MIB} MiB, memfd, prealloc")
        linux_done(c, g, g.poweroff())


def hugetlb_case(t: Suite, need: int) -> None:
    name = f"memfd,hugetlb=on：占用 {need} 个大页，host 进程同样能改写 guest 的文件"
    with t.case(name) as c:
        used0 = huge_used()
        g = t.vmm("hugetlb", "--mem-backend", "memfd,hugetlb=on", mem="256M")
        rewrite_marker(c, g)
        c.has(g.log, f"guest RAM: {LINUX_MEM_MIB} MiB, memfd, hugetlb")
        c.eq("huge pages used", huge_used() - used0, need)
        linux_done(c, g, g.poweroff())


def linux_tests(t: Suite) -> None:
    # 对照：不预分配时 guest 只碰到一部分 RAM，RssShmem 明显低于整个 guest RAM
    t.head("memfd：host 进程共享 guest RAM，prealloc 前后的驻留量")
    memfd_case(t)
    prealloc_case(t)
    t.head("hugetlb：占用的大页数等于 guest RAM，fd 同样可以共享")
    hpk = mem_share.meminfo("Hugepagesize")
    if not hpk:
        t.skip("hugetlb guest", "host kernel has no hugetlbfs (CONFIG_HUGETLBFS)")
        return
    need = LINUX_MEM_MIB * 1024 // hpk
    with vmtest.machine_lock("hugetlb"):
        avail = mem_share.meminfo("HugePages_Free") - mem_share.meminfo("HugePages_Rsvd")
        if avail < need:
            total = mem_share.meminfo("HugePages_Total")
            t.skip("hugetlb guest",
                   f"needs {need} free huge pages, {avail} available: "
                   f"sudo sysctl vm.nr_hugepages={total + need - avail}")
            return
        hugetlb_case(t, need)


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    payload_tests(t)
    if not setup:
        return
    linux_tests(t)


def manual_guide() -> None:
    vmtest.guide("用 hugetlb 后端启动，在 host 上看大页的去向",
                 "grep -E 'HugePages_(Total|Free|Rsvd)' /proc/meminfo\n"
                 "./build/vmm --mode linux --mem 256M --mem-backend memfd,hugetlb=on \\\n"
                 "    --initrd build/initramfs.cpio.gz $VMLINUX\n"
                 "# 另一个终端\n"
                 "grep -E 'HugePages_(Total|Free|Rsvd)' /proc/meminfo",
                 "启动后 Free 减少的页数加上 Rsvd 增加的页数等于 128（256MiB / 2MiB）。\n"
                 "guest 里分配并写满一块内存后 Rsvd 下降、Free 同步下降，总和不变：\n"
                 "预留在 mmap 时一次做完，之后只是把预留的页兑现")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
