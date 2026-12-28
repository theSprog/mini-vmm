#!/usr/bin/env python3
# tests/e2e/event-loop.py — epoll I/O 线程：线程布局、串口输入、stdin EOF 与不可 poll
#
#   后端 fd 由一个 epoll I/O 线程负责，串口输入经它进入 guest；
#   vCPU 线程只跑 KVM_RUN，进程里没有别的阻塞读线程
#
# I/O 线程本身的派发与停机契约在 tests/unit/event_loop_test.c 里测。

import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Suite

MEM = "512M"
# KVM 的 vhost_task（例如 NX 大页恢复线程 kvm-nx-lpage-recovery，第一次
# KVM_RUN 时创建）挂在 VMM 的线程组里，带 PF_USER_WORKER（include/linux/sched.h），
# 不是 VMM 创建的线程，判断 VMM 自己的线程时按这一位排除
PF_USER_WORKER = 0x4000


def threads_of(pid: int) -> list[tuple[str, str, int]]:
    found = []
    for task in Path(f"/proc/{pid}/task").iterdir():
        comm = (task / "comm").read_text().strip()
        wchan = (task / "wchan").read_text().strip()
        stat = (task / "stat").read_text()
        fields = stat.rsplit(")", 1)[1].split()
        flags = int(fields[6])
        found.append((comm, wchan, flags))
    return found


def threads_case(t: Suite, g: vmtest.Guest) -> None:
    t.head("I/O 线程")

    # guest 停在 shell 提示符时看线程：主线程在 join，I/O 线程在 epoll_wait，
    # 每个 vCPU 一个线程，除此之外 VMM 没有创建别的线程（KVM 的 vhost_task
    # 不算）。输入经 I/O 线程送进串口，命令能执行（EVL-42 是 guest 里算出来
    # 的，回显的命令行里只有 $((6*7))），Ctrl-A x 也由 I/O 线程识别。
    # wchan 是内核函数名：6.x 上 epoll_wait 睡在 do_epoll_wait，ep_poll 没被
    # 内联的内核上显示 ep_poll，两种都接受。
    with t.case("threads at the shell prompt: vmm, io, one per vCPU; input and Ctrl-A x via io") as c:
        g.wait_shell()
        g.type("echo EVL-$((6*7))\n")
        g.console.wait("^EVL-42$")
        found = threads_of(g.proc.popen.pid)
        ours = [(comm, wchan) for comm, wchan, flags in found if not flags & PF_USER_WORKER]
        c.eq("thread names", sorted(comm for comm, _ in ours), ["io", "vcpu0", "vcpu1", "vmm"])
        io_wchans = [wchan for comm, wchan in ours if comm == "io"]
        c.true(f"io thread sleeps in epoll ({io_wchans})",
               len(io_wchans) == 1 and io_wchans[0] in ("do_epoll_wait", "ep_poll"))
        g.type("\x01x")
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, "Ctrl-A x, terminating")
        c.has(g.log, "left guest (ok)")


def devnull_case(t: Suite, g: vmtest.Guest) -> None:
    t.head("stdin 不能提供输入时 guest 照常运行")

    # 默认 stdin 是 /dev/null，epoll 不能监听它（EPERM）。要明确说出输入被
    # 关掉了，而不是悄悄没有输入。rdinit=/nonexistent 让内核 panic，
    # panic=-1 立即经 i8042 请求复位，--no-reboot 让 VMM 退出，整个过程不需要输入。
    with t.case("stdin is /dev/null: input disabled with a reason, guest still boots") as c:
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, "console: stdin cannot be polled (regular file or /dev/null), "
                     "guest input is disabled")
        c.has(g.log, "guest requested reset via i8042")


def eof_case(t: Suite, g: vmtest.Guest) -> None:
    with t.case("stdin EOF: handler removes stdin once, io thread stops cleanly") as c:
        c.eq("exit code", g.wait_exit(), 0)
        c.eq("stdin EOF logged once", g.log.text.count("chardev stdio: stdin EOF"), 1)
        c.has(g.log, "io thread: stopped")
        c.has(g.log, "guest requested reset via i8042")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    if not setup:
        return
    threads = t.vmm("threads", smp=2, mem=MEM, stdin=subprocess.PIPE)
    devnull = t.vmm("devnull", "--no-reboot", append="rdinit=/nonexistent", mem=MEM)
    eof = t.vmm("eof", "--no-reboot", "-v", append="rdinit=/nonexistent",
                mem=MEM, stdin=subprocess.PIPE)
    # 管道写端一开始就关掉：I/O 线程读到 EOF 后必须摘掉 stdin，否则水平触发
    # 会让它一直报可读、一直读到 0，I/O 线程空转。EOF 日志恰好一条就是判据。
    eof.proc.popen.stdin.close()
    threads_case(t, threads)
    devnull_case(t, devnull)
    eof_case(t, eof)


def manual_guide() -> None:
    vmtest.guide(
        "终端里交互：raw 模式、Ctrl-C 送给 guest、Ctrl-A x 退出",
        "./build/vmm --mode linux --mem 512M --initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
        "# 在 guest shell 里：sleep 100 然后按 Ctrl-C；最后按 Ctrl-A x",
        "sleep 被 Ctrl-C 打断，回到提示符，VMM 没有退出；\n"
        "Ctrl-A x 后打印 '[vmm] Ctrl-A x, terminating'，终端恢复正常回显")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
