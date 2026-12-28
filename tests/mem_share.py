#!/usr/bin/env python3
"""内存测试共用的 guest 和 host 占用量、monitor 等待与数值判据。"""

import operator
import os
import re
import time
from pathlib import Path

from vmtest import Case, Failed, Guest

OPS = {"eq": operator.eq, "ne": operator.ne, "lt": operator.lt, "le": operator.le,
       "gt": operator.gt, "ge": operator.ge}


def guest_total(g: Guest) -> int:
    return int(g.out("awk '/^MemTotal/{print int($2 / 1024)}' /proc/meminfo"))


def memfd_used_kib(g: Guest, size_mib: int | None = None) -> int | None:
    """Allocated KiB of the guest RAM file, optionally selected by its length in MiB."""
    found = None
    directory = f"/proc/{g.proc.popen.pid}/fd"
    for name in os.listdir(directory):
        path = f"{directory}/{name}"
        try:
            if os.readlink(path).startswith("/memfd:guest-ram"):
                st = os.stat(path)
                if size_mib is None or st.st_size == size_mib << 20:
                    found = st.st_blocks // 2
        except OSError:
            continue  # 遍历时 VMM 可能已经关了这个 fd。
    return found


def wait_socket(p, path: Path, timeout: float = 5.0) -> None:
    """Wait until a unix socket exists or the process that should create it exits.
    上限兜的是它起不来。"""
    deadline = time.monotonic() + timeout
    while not path.exists():
        if p.popen.poll() is not None:
            raise Failed(f"{p.name} exited with code {p.popen.returncode} before {path}: {p.err.text}")
        if time.monotonic() >= deadline:
            raise Failed(f"{p.name}: {path} did not appear in {timeout:g} s: {p.err.text}")
        time.sleep(0.05)


def meminfo(key: str) -> int | None:
    """A field of /proc/meminfo in KiB, None when the kernel has no such field."""
    for line in Path("/proc/meminfo").read_text().splitlines():
        if line.startswith(key + ":"):
            return int(line.split()[1])
    return None


def status_kib(pid: int, field: str) -> int:
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith(field + ":"):
            return int(line.split()[1])
    raise Failed(f"missing {field} in /proc/{pid}/status")


# VMM 此刻占用的物理内存，MiB
def rss_mib(pid: int) -> int:
    return status_kib(pid, "VmRSS") // 1024


def wait_rss(g: Guest, below: int, timeout: float = 15.0) -> int:
    """Wait until the VMM's RSS drops below below MiB; return the last RSS seen.
    没有降到时照样返回，由断言判断；上限兜的是它不会发生。"""
    deadline = time.monotonic() + timeout
    while True:
        rss = rss_mib(g.proc.popen.pid)
        if rss < below or time.monotonic() >= deadline:
            return rss
        time.sleep(0.1)


def wait_monitor(g: Guest, command: str, pattern: str, timeout: float = 20.0) -> str:
    """Repeat a monitor command until its reply matches pattern; return the last reply."""
    deadline = time.monotonic() + timeout
    while True:
        reply = g.monitor(command)
        if re.search(pattern, reply) or time.monotonic() >= deadline:
            return reply
        time.sleep(0.1)


def expect_num(c: Case, what: str, got: int | None, op: str, want: int | None) -> None:
    ok = got is not None and want is not None and OPS[op](got, want)
    c.true(f"{what}: {got} {op} {want} does not hold", ok)


def diff(a: int | None, b: int | None, div: int = 1) -> int | None:
    if a is None or b is None:
        return None
    return int((a - b) / div)
