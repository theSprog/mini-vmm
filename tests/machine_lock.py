#!/usr/bin/env python3
"""One lock per user and machine for test runs, whatever checkout they start from.

exclusive  a run whose cases look at time, or a measurement: another VM or a build
           next to it changes the result
shared     anything that starts a VM or loads several CPUs, and bears company
"""

# 几个 worktree 里的测试、内核编译和变异测试共用一台机器。各自并行都没有问题，合在一起就
# 会让 guest 的启动超时，看上去像偶发的 bug，所以锁按机器一把，不按目录。

import argparse
import contextlib
import fcntl
import os
import subprocess
import sys
import tempfile

LOCK = os.path.join(tempfile.gettempdir(), f"mini-vmm-{os.getuid()}.lock")
# 持有锁的进程把它传给子进程。没有它，suite 里再启动的 mutate.py 会等自己的祖先放锁
HELD = "MINI_VMM_LOCK_HELD"


def open_lock(path):
    return os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)


def holders():
    """Command lines of the processes that have the lock file open, except this one."""
    found = []
    for pid in filter(str.isdigit, os.listdir("/proc")):
        if int(pid) == os.getpid():
            continue
        try:
            fds = [os.readlink(f"/proc/{pid}/fd/{n}") for n in os.listdir(f"/proc/{pid}/fd")]
            if LOCK in fds:
                with open(f"/proc/{pid}/cmdline", "rb") as f:
                    cmd = f.read().replace(b"\0", b" ").decode(errors="replace").strip()
                found.append(f"{pid} {cmd[:100]}")
        except OSError:
            continue    # 进程已经退出，或者是别的用户的
    return found


@contextlib.contextmanager
def machine_lock(mode):
    """Hold the lock; children must be started with os.environ, which says it is held."""
    if os.environ.get(HELD):
        yield
        return
    # flock 允许新的共享者越过正在等待的独占者，共享的任务首尾相接时独占者永远等不到。
    # 所以先过一道门：独占者等锁时一直占着门，后来的都排在它后面
    gate, fd = open_lock(LOCK + ".gate"), open_lock(LOCK)
    try:
        want = fcntl.LOCK_EX if mode == "exclusive" else fcntl.LOCK_SH
        try:
            fcntl.flock(gate, fcntl.LOCK_EX | fcntl.LOCK_NB)
            fcntl.flock(fd, want | fcntl.LOCK_NB)
        except BlockingIOError:
            print(f"waiting for the machine lock ({mode}), in use by:", *holders(),
                  sep="\n  ", file=sys.stderr, flush=True)
            fcntl.flock(gate, fcntl.LOCK_EX)
            fcntl.flock(fd, want)
        fcntl.flock(gate, fcntl.LOCK_UN)
        os.environ[HELD] = mode
        yield
    finally:
        os.environ.pop(HELD, None)
        os.close(fd)
        os.close(gate)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
                                epilog="EXAMPLE\n  tests/machine_lock.py shared make -C linux -j8")
    p.add_argument("mode", choices=["shared", "exclusive"])
    p.add_argument("command", nargs=argparse.REMAINDER, help="command to run while holding the lock")
    a = p.parse_args()
    if not a.command:
        p.error("no command given")
    with machine_lock(a.mode):
        try:
            rc = subprocess.run(a.command).returncode
        except OSError as e:
            print(f"machine_lock.py: cannot run {a.command[0]}: {e}", file=sys.stderr)
            return 127
    return 128 - rc if rc < 0 else rc


if __name__ == "__main__":
    sys.exit(main())
