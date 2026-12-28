#!/usr/bin/env python3
"""Share the CPUs of this machine between all test runs, whatever checkout they start from.

The machine has one slot per CPU, fewer when it is short of memory. A command waits until
its slots are free and gives them back when it ends, also when it is killed.
"""

# 几个 worktree 里的测试、内核编译和变异测试各自并行都没有问题，合在一起就会让 guest 的启动
# 超时，看上去像偶发的 bug，所以名额按机器算，不按目录算。
#
# 名额由真正干活的一步（一个 suite、一次编译、一个单元测试）在开始前拿，不由整轮测试拿：
# 整轮拿着的话，别人要等的是最长的那一轮，而不是下一个空出来的 CPU。

import argparse
import fcntl
import os
import subprocess
import sys
import tempfile
import time

PATH = os.path.join(tempfile.gettempdir(), f"mini-vmm-{os.getuid()}.slot")
# 拿着名额的进程用它告诉子进程。没有它，里面再启动的一轮测试会等自己的祖先
HELD = "MINI_VMM_SLOTS_HELD"

# 一个 e2e suite 占的名额：guest 有几个 vCPU，还有对端程序，CPU 不够时 guest 里的超时会当成失败
SUITE = 4


def machine_size():
    """一个名额的任务大约用 256 MiB，按 384 MiB 总内存配一个，其余留给机器上别的程序：
    内存用完时，被杀掉的可能是不相干的那个"""
    memory = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
    return max(SUITE, min(os.cpu_count() or 1, memory // (384 << 20)))


ALL = machine_size()


def open_file(name):
    return os.open(f"{PATH}.{name}", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)


def try_lock(fd):
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return True
    except BlockingIOError:
        return False


def others():
    """Command lines of the other processes that have slots or wait for them."""
    found = []
    for pid in filter(str.isdigit, os.listdir("/proc")):
        if int(pid) == os.getpid():
            continue
        try:
            files = [os.readlink(f"/proc/{pid}/fd/{n}") for n in os.listdir(f"/proc/{pid}/fd")]
            if any(f.startswith(PATH + ".") for f in files):
                with open(f"/proc/{pid}/cmdline", "rb") as f:
                    cmd = f.read().replace(b"\0", b" ").decode(errors="replace").strip()
                found.append(f"{pid} {cmd[:100]}")
        except OSError:
            continue    # 进程已经退出，或者是别的用户的
    return found


class Slots:
    """n slots of the machine, from the constructor until release() or the end of the with block.

    Start the processes that use them with env; with n = 0 it lets them take their own.
    The kernel drops the locks with this process, so a killed run leaves nothing behind.
    """

    told = False    # 一个进程只说一次在等谁，它自己的任务互相等是平常事

    def __init__(self, n):
        self.env = os.environ | ({HELD: "1"} if n else {})
        self.files = []
        if n == 0 or HELD in os.environ:
            return
        # 一次只有一个在凑名额，后来的排在这道门外。要得多的因此总能凑齐，不会一直被要得少的
        # 抢先，两个各凑了一半的也不会互相等
        gate = open_file("gate")
        free = [open_file(i) for i in range(ALL)]
        try:
            if not try_lock(gate):
                self.tell(n)
                fcntl.flock(gate, fcntl.LOCK_EX)
            while True:
                for fd in list(free):
                    if len(self.files) < min(n, ALL) and try_lock(fd):
                        free.remove(fd)
                        self.files.append(fd)
                if len(self.files) == min(n, ALL):
                    return
                self.tell(n)
                # 内核没有“等其中任意一把锁”的调用，所以隔一会儿看一次锁本身。整台机器上只有
                # 门里的这一个在看
                time.sleep(0.05)
        except BaseException:
            self.release()
            raise
        finally:
            for fd in (gate, *free):
                os.close(fd)

    def tell(self, n):
        if not Slots.told and (them := others()):
            Slots.told = True
            print(f"waiting for {min(n, ALL)} of the {ALL} slots of this machine, in use by:", *them,
                  sep="\n  ", file=sys.stderr, flush=True)

    def release(self):
        while self.files:
            os.close(self.files.pop())

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.release()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
                                epilog="EXAMPLE\n  tests/machine_slots.py -n 8 make -C linux -j8\n"
                                       "  tests/machine_slots.py -n all ./benchmark")
    p.add_argument("-n", default=SUITE, metavar="N", type=lambda s: ALL if s == "all" else int(s),
                   help="how many CPUs the command loads; all: nothing else may run next to it, as for a "
                        "measurement (default: %(default)s)")
    p.add_argument("command", nargs=argparse.REMAINDER, help="command to run")
    a = p.parse_args()
    if not a.command:
        p.error("no command given")
    if a.n < 1:
        p.error("-n must be at least 1")
    with Slots(a.n) as slots:
        try:
            rc = subprocess.run(a.command, env=slots.env).returncode
        except OSError as e:
            print(f"machine_slots.py: cannot run {a.command[0]}: {e}", file=sys.stderr)
            return 127
    return 128 - rc if rc < 0 else rc


if __name__ == "__main__":
    sys.exit(main())
