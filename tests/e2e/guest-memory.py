#!/usr/bin/env python3
# tests/e2e/guest-memory.py — 3GiB 以上 RAM：memslot 拆分、E820、MMIO hole
#
#   guest RAM 超过 3GiB：低段 [0, 3GiB) + 高段 [4GiB, ...) 两个 memslot，
#   [3GiB, 4GiB) 留给 MMIO，E820 与 memslot 一一对应，guest 能用上全部 RAM
#
# 没设 VMLINUX 时只跑不需要 guest 内核的布局用例。
# 5GiB 的 guest 只按需占用 host 内存（MAP_NORESERVE），启动到 shell 实际
# 碰到的页在百 MiB 量级。

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Suite

SERIAL64 = str(vmtest.ROOT / "build" / "serial64.bin")
MEM = "5G"


def layout_cases(t: Suite) -> None:
    t.head("memslot 布局（裸 payload，不需要 guest 内核）")

    # 长模式 payload 只用低端几 MiB，这里看的是 mem_init() 的切分本身
    with t.case("--mem 3G 正好填满低段，只有一个 memslot") as c:
        p = t.start("3g", t.paths.vmm, "--mode", "long64", "--mem", "3G", SERIAL64)
        c.eq("exit code", p.wait(), 0)
        c.has(p.err, "memslot 0: GPA [0x0, 0xc0000000)")
        c.lacks(p.err, "memslot 1:")

    with t.case("--mem 5G 拆成低段和 4GiB 以上的高段") as c:
        p = t.start("5g", t.paths.vmm, "--mode", "long64", "--mem", MEM, SERIAL64)
        c.eq("exit code", p.wait(), 0)
        c.has(p.err, "memslot 0: GPA [0x0, 0xc0000000)")
        c.has(p.err, "memslot 1: GPA [0x100000000, 0x180000000)")
        c.has(p.out, "guest wrote port 0x10: 0x53")


def guest_case(t: Suite) -> None:
    t.head("Linux guest 使用 3GiB 以上的 RAM")

    # 判据分三层：
    #   VMM 交给内核的 E820 和 memslot 一致（VMM 日志）；
    #   内核原样收下了这张表，并把 hole 交给 PCI（dmesg）；
    #   高段 RAM 真的进了伙伴系统：zone Normal 从 pfn 0x100000（4GiB）开始，
    #   present 正好是高段的 2GiB = 524288 页，MemTotal 超过 4GiB。
    with t.case("5G guest：E820、PCI gap、zone Normal、MemTotal") as c:
        g = t.vmm("fiveg", mem=MEM)
        zone = g.out('grep -A12 "zone   Normal" /proc/zoneinfo | grep -E "spanned|present|managed"')
        start_pfn = g.out("grep start_pfn /proc/zoneinfo")
        memtotal = g.out('echo $(( $(sed -n "s/^MemTotal: *\\([0-9]*\\) kB/\\1/p" /proc/meminfo) / 1048576 ))')
        c.eq("exit code", g.poweroff(), 0)
        c.has(g.log, "e820: [0x000000100000, 0x0000c0000000) RAM")
        c.has(g.log, "e820: [0x000100000000, 0x000180000000) RAM")
        c.has(g.console, "BIOS-e820: [mem 0x0000000000100000-0x00000000bfffffff]  System RAM")
        c.has(g.console, "BIOS-e820: [mem 0x0000000100000000-0x000000017fffffff]  System RAM")
        c.has(g.console, "[gap 0xc0000000-0xffffffff] available for PCI devices")
        c.match(zone, r"^\s*present +524288$")
        c.match(start_pfn, r"^\s*start_pfn: +1048576$")
        c.eq("MemTotal in GiB", memtotal, "4")
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "stopped with error")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    layout_cases(t)
    if setup:
        guest_case(t)


def manual_guide() -> None:
    vmtest.guide(
        "看 guest 把哪些早期结构放进了高段",
        "./build/vmm --mode linux --no-reboot --mem 5G --initrd build/initramfs.cpio.gz \\\n"
        "    --append rdinit=/nonexistent guest-kernel/vmlinux 2>&1 | grep -a NODE_DATA",
        "NODE_DATA(0) allocated [mem 0x17ffc1000-0x17fffffff] 之类：memblock 自顶向下分配，\n"
        "最早的分配就落在高段末尾，说明内核启动时已经在读写 4GiB 以上的 memslot")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
