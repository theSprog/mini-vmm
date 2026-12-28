"""VMM counters from procfs, PCI monitor output and exit statistics.

command() is the host command that takes one snapshot; run it with
guest_shell.py --host, which sets $VMM_PID. parse() finds the snapshots in the
output, delta() turns two of them into the columns named in COLUMNS.
"""

# 退出次数和中断数取自 monitor 的 info exit-stats，除以负载的单位数；CPU 时间取自
# /proc/PID/task/*/schedstat（调度器记的纳秒数，不是 tick），除以两次快照隔开的时间。
# vhost 的内核线程也是 VMM 进程的线程，名字以 vhost- 开头，它替代的是 I/O 线程，所以
# 算在同一列里。

from __future__ import annotations

import os
import re
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from vmtest import Guest

COLUMNS = ["dev_exits", "user_exits", "kvm_exits", "irqs", "vmm_cpu%", "io_cpu%"]
HELP = """    dev_exits is user-space exits on the device's registers, user_exits all
    user-space exits, kvm_exits every exit, irqs the interrupts KVM injected.
    vmm_cpu% is the host CPU time of the whole VMM while the load ran, io_cpu%
    the part of its I/O threads and vhost workers; 100 is one CPU."""

ROOT = Path(__file__).resolve().parent.parent
TOTALS = {"user_exits": "total", "kvm_exits": "exits", "irqs": "irq_injections"}


def row(text: str, first: str) -> list[str]:
    """The fields of the first report row whose first column is first."""
    for line in text.splitlines():
        fields = line.split()
        if fields and fields[0] == first:
            return fields
    return []


def stat_col(path: Path, name: str, col: int) -> int | None:
    fields = row(path.read_text(), name)
    return int(fields[col - 1]) if fields else None


def msix_messages(g: Guest, device: str) -> int:
    # 同类型的设备必须只有一个，否则分不清是哪一个发的中断。
    pattern = rf"^[0-9a-f:.]+ {re.escape(device)}: MSI-X .*messages sent (\d+)"
    sent, = re.findall(pattern, g.monitor("info pci"), re.M)
    return int(sent)


def count_fds(g: Guest) -> int:
    return len(os.listdir(f"/proc/{g.proc.popen.pid}/fd"))


def voluntary(task: Path) -> int:
    # 线程主动睡下的次数，用来估计它被唤醒处理事件的次数。
    count, = re.findall(r"^voluntary_ctxt_switches:\s*(\d+)", (task / "status").read_text(), re.M)
    return int(count)


def io_wakeups(g: Guest) -> int:
    tasks = Path(f"/proc/{g.proc.popen.pid}/task")
    io, = [p for p in tasks.iterdir() if (p / "comm").read_text().strip() == "io"]
    return voluntary(io)


@dataclass
class Snapshot:
    counts: dict[str, int]
    at: int             # 纳秒
    cpu: int
    io_cpu: int


def command(sock: Path) -> str:
    return (f"python3 {ROOT}/tests/monitor_client.py --timeout 10 {sock} 'info exit-stats'; "
            'for t in /proc/$VMM_PID/task/*; do echo "CPU;$(cat $t/comm);$(cut -d" " -f1 $t/schedstat)"; done; '
            'echo "AT;$(date +%s%N)"')


def parse(out: str, prefix: str) -> list[Snapshot]:
    """Every snapshot in out, in order. prefix starts the device's name in the exit statistics."""
    res = []
    for body, cpu, at in re.findall(r"^mon> info exit-stats\n(.*?)^OK\n(.*?)^AT;(\d+)$", out, re.M | re.S):
        # total 行只出现在第一段，设备行是 "名字 空间 读 写"，KVM 行第一列是合计
        counts = {"dev_exits": sum(int(r) + int(w) for n, r, w in
                                   re.findall(r"^\s+(\S+)\s+(?:PIO|MMIO)\s+(\d+)\s+(\d+)\s*$", body, re.M)
                                   if n.startswith(prefix))}
        for key, name in TOTALS.items():
            m = re.search(rf"^\s+{name}\s+(\d+)", body, re.M)
            if not m:
                raise ValueError(f"no '{name}' line in the exit statistics")
            counts[key] = int(m.group(1))
        threads = [(name, int(ns)) for name, ns in re.findall(r"^CPU;(.*);(\d+)$", cpu, re.M)]
        res.append(Snapshot(counts, int(at), sum(ns for _, ns in threads),
                            sum(ns for name, ns in threads if re.match(r"io$|io-|vhost-", name))))
    return res


def delta(a: Snapshot, b: Snapshot, units: float) -> list[str]:
    """The values of COLUMNS for a load of that many units between two snapshots."""
    span = b.at - a.at
    return ([f"{(b.counts[k] - a.counts[k]) / units:.2f}" for k in a.counts] +
            [f"{100 * (b.cpu - a.cpu) / span:.0f}", f"{100 * (b.io_cpu - a.io_cpu) / span:.0f}"])
