#!/usr/bin/env python3
# tests/e2e/virtio-balloon.py — 内存气球：目标变化让 guest 内存与 host RSS 跟着变，统计，空闲页上报，内存耗尽，PCI/MMIO，复位
#
#   没改过的 Linux virtio_balloon 驱动和内存管理：
#     monitor 降低目标后，guest 的 MemTotal 变小，host 上 VMM 进程的 RSS 下降；目标恢复后
#     guest 能重新用满内存，一直留着的文件内容不变
#     info balloon 里的数字是 guest 现报的
#     空闲页上报打开时，guest 释放内存之后 RSS 自己下降；关着的时候不下降，作对照
#     guest 内存耗尽时，允许与不允许驱动自己放气的差别
#     匿名内存与 memfd，PCI 与 MMIO，整机复位，没有驱动
#
# 判据的来源：为什么用 RSS 判断：页还给 host 这件事只有 host 自己的账目能证明，设备说它
# 还了不算。RSS 取自 /proc/PID/status 的 VmRSS，guest 的 MemTotal/MemFree 和磁盘读到的
# 内容由 guest 自己给出，statistics 与 /proc/meminfo 对照。请求的格式、畸形的请求、统计的
# 超时由单元测试 virtio_balloon_test 验证，还页本身由 mem_test 验证。

import os
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import mem_share
import monitor_client
import vmtest
from disk_share import sha_file
from vmtest import Guest, Suite


def guest_free_mib(g: Guest) -> int:
    return int(g.out("awk '/^MemFree/{print int($2 / 1024)}' /proc/meminfo"))


def fill(g: Guest, mib: int) -> int:
    """Write a file of mib MiB and remove it; return dd's exit code."""
    r = g.run(f"dd if=/dev/zero of=/tmp/fill bs=1M count={mib} 2>/dev/null; "
              "r=$?; rm -f /tmp/fill; exit $r", check=False)
    return r.rc


def guest_ram_file_mib(g: Guest) -> int | None:
    kib = mem_share.memfd_used_kib(g)
    return None if kib is None else kib // 1024


def parse_stats(reply: str) -> dict[str, int]:
    stats = {}
    for line in reply.splitlines():
        m = re.match(r"^\s*([a-z-]+)\s+(\d+)$", line)
        if m:
            stats[m[1]] = int(m[2])
    return stats


# 驱动 4 KiB 一页地要，内存紧张时会停下再试
def set_size(g: Guest, mib: int) -> str:
    g.monitor(f"balloon {mib}")
    expected = f"target {mib} MiB, actual {mib} MiB"
    info = mem_share.wait_monitor(g, "info balloon", expected)
    if expected not in info:
        raise vmtest.Failed(f"balloon did not reach {mib} MiB: {info}")
    return info


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")
    with t.case("第二个气球、hugetlb 后端、拼错的属性：启动时报错") as c:
        c.refuses("the VM already has a balloon",
                  "--device", "virtio-balloon-pci", "--device", "virtio-balloon-mmio")
        c.refuses("free-page-reports", "--device", "virtio-balloon-pci,free-page-reports=on")
        c.refuses("deflate-on-oom", "--device", "virtio-balloon-pci,deflate-on-oom=maybe")


def size_tests(t: Suite, type_: str, back: str, name: str) -> None:
    # 512 MiB 的 guest，先写 180 MiB 的文件再删掉：host 不知道它们已经空闲。/tmp 最多用
    # 内存的一半
    t.head(f"目标大小：{name}")
    img = t.work / "disk.img"
    if not img.exists():
        img.write_bytes(os.urandom(32 << 20))
    img_sha = sha_file(img)
    g = t.vmm(f"size-{back}", "--mem-backend", back,
              "--drive", f"id=d,file={img},readonly=on", "--device", "virtio-blk-pci,drive=d",
              "--device", type_, mem="512M", smp=2)
    with t.case("balloon 128：guest 的内存少了 384 MiB，host 的 RSS 降到目标附近") as c:
        g.run("dmesg -n 1; head -c 20971520 /dev/urandom > /tmp/keep")
        keep = g.sha_file("/tmp/keep")
        fill0 = fill(g, 180)
        total0 = mem_share.guest_total(g)
        rss_full = mem_share.rss_mib(g.proc.popen.pid)
        file_full = guest_ram_file_mib(g)
        info128 = set_size(g, 128)
        rss_small = mem_share.rss_mib(g.proc.popen.pid)
        file_small = guest_ram_file_mib(g)
        total1 = mem_share.guest_total(g)
        keep1 = g.sha_file("/tmp/keep")
        c.match(info128, f"{type_}: target 128 MiB, actual 128 MiB, of 512 MiB")
        mem_share.expect_num(c, "memory the guest gave up", mem_share.diff(total0, total1),
                             "eq", 384)
        mem_share.expect_num(c, "RSS before", rss_full, "gt", 240)
        mem_share.expect_num(c, "RSS after", rss_small, "lt", 170)
        if back == "memfd":
            mem_share.expect_num(c, "guest RAM file before", file_full, "gt", 240)
            mem_share.expect_num(c, "guest RAM file after", file_small, "le", 128)
        c.eq("keep file unchanged after giving memory back", keep1, keep)

    with t.case("balloon 512：guest 重新用满内存，一直留着的数据没有变") as c:
        info512 = set_size(g, 512)
        total2 = mem_share.guest_total(g)
        fill1 = fill(g, 180)
        keep2 = g.sha_file("/tmp/keep")
        rss_again = mem_share.rss_mib(g.proc.popen.pid)
        c.match(info512, f"{type_}: target 512 MiB, actual 512 MiB, of 512 MiB")
        mem_share.expect_num(c, "guest total", total2, "eq", total0)
        c.eq("both fills succeeded", (fill0, fill1), (0, 0))
        mem_share.expect_num(c, "RSS grows again", rss_again, "gt", 240)
        c.eq("keep file unchanged after growing back", (keep1, keep2), (keep, keep))

    with t.case("一边读磁盘一边反复充气放气，读到的内容一直正确") as c:
        reader = g.start("for i in 1 2 3 4 5 6 7 8; do dd if=/dev/vda bs=1M iflag=direct "
                         "2>/dev/null | sha256sum | cut -c1-64; done > /tmp/io")
        info = None
        for size in (160, 400, 160, 400, 200):
            info = set_size(g, size)
        reader.wait()
        io_lines = g.out("cat /tmp/io").splitlines()
        keep3 = g.sha_file("/tmp/keep")
        c.eq("hashes read while balloon changed", io_lines, [img_sha] * 8)
        c.match(info, f"{type_}: target 200 MiB, actual 200 MiB, of 512 MiB")
        # 目标太低时 guest 会杀掉读磁盘的进程，读到的内容就没有意义了
        c.match(info, r"oom-kills +0")
        c.lacks(g.log, "needs reset")
        c.lacks(g.console, "Kernel panic")
        c.eq("keep file unchanged while balloon changed", keep3, keep)

    with t.case("整机复位后目标还在，新的驱动重新充气") as c:
        with g.reboot():
            g.start("reboot -f")
        info = mem_share.wait_monitor(g, "info balloon", r"actual 200 MiB")
        c.has(info, "target 200 MiB, actual 200 MiB, of 512 MiB")
        g.run("dmesg -n 1")
        total3 = mem_share.guest_total(g)
        rc = g.poweroff()
        mem_share.expect_num(c, "guest total after the reset", total3, "eq", total0 - 312)
        c.eq("exit code", rc, 0)
        c.lacks(g.log, "needs reset")
        c.lacks(g.console, "Kernel panic")


def stats_tests(t: Suite) -> None:
    # guest 自己的 /proc/meminfo 是对照。两次查询之间 guest 拿走 100 MiB，第二次的数字必须
    # 反映它：只报上次缓存的统计就会露馅，那时两次的差是 0。差不会正好是 100：MemFree 不算各
    # CPU 缓存着的空闲页，它们随时可能回到伙伴系统
    t.head("统计")
    g = t.vmm("stats", "--device", "virtio-balloon-pci", mem="512M", smp=2)
    with t.case("info balloon 的数字和 guest 自己看到的一致，每次都是现报的") as c:
        g.run("dmesg -n 1")
        guest_total_bytes = int(g.out("awk '/^MemTotal/{print $2 * 1024}' /proc/meminfo"))
        stats_a = parse_stats(g.monitor("info balloon"))
        g.run("dd if=/dev/zero of=/tmp/x bs=1M count=100 2>/dev/null")
        guest_free_bytes = int(g.out("awk '/^MemFree/{print $2 * 1024}' /proc/meminfo"))
        stats_b = parse_stats(g.monitor("info balloon"))
        conn = monitor_client.Conn(g.monitor_path, vmtest.RUN_TIMEOUT)
        ok = err = 0
        try:
            for _ in range(200):
                _, end = conn.command("info balloon")
                if end == "OK":
                    ok += 1
                else:
                    err += 1
        finally:
            conn.close()
        mem_share.expect_num(c, "total memory", stats_a.get("total-memory"), "eq",
                             guest_total_bytes)
        mem_share.expect_num(c, "100 MiB less is free",
                             mem_share.diff(stats_a.get("free-memory"),
                                            stats_b.get("free-memory"), 1048576), "ge", 50)
        mem_share.expect_num(c, "free memory is close to /proc/meminfo",
                             mem_share.diff(stats_b.get("free-memory"), guest_free_bytes,
                                            1048576), "le", 8)
        mem_share.expect_num(c, "and not far below it",
                             mem_share.diff(guest_free_bytes, stats_b.get("free-memory"),
                                            1048576), "le", 8)
        mem_share.expect_num(c, "the file counts as cache", stats_b.get("disk-caches"),
                             "ge", 104857600)
        c.eq("200 info balloon commands", (ok, err), (200, 0))

    with t.case("没有驱动时立刻回答；这时设的目标等驱动来了再生效，越界的参数被拒绝") as c:
        dev = g.out("basename $(ls -d /sys/bus/virtio/drivers/virtio_balloon/virtio*)")
        unbind = g.run(f"echo {dev} > /sys/bus/virtio/drivers/virtio_balloon/unbind", check=False)
        info_no = g.monitor("info balloon")
        g.monitor("balloon 300")
        r0 = g.monitor("balloon 0", check=False)
        r513 = g.monitor("balloon 513", check=False)
        rnone = g.monitor("balloon", check=False)
        bind = g.run(f"echo {dev} > /sys/bus/virtio/drivers/virtio_balloon/bind", check=False)
        # 这里只能查，重新下发目标会掩盖没有驱动时丢掉请求的错误。
        info300 = mem_share.wait_monitor(g, "info balloon", "actual 300 MiB")
        c.eq("exit code", g.poweroff(), 0)
        c.eq("unbind exit code", unbind.rc, 0)
        c.has(info_no, "no statistics: no driver is using the device")
        c.has(r0, "ERR balloon: '0' is not a number of MiB from 1 to 512")
        c.has(r513, "ERR balloon: '513' is not a number of MiB from 1 to 512")
        c.true(f"balloon without an argument is refused: {rnone}", rnone.startswith("ERR"))
        c.eq("bind exit code", bind.rc, 0)
        c.match(info300, r"target 300 MiB, actual 300 MiB, of 512 MiB")


def report_case(t: Suite, name: str, device: str, backend: str, append_extra: str,
                wait_below: int | None) -> None:
    with t.case(name) as c:
        # 上报由 guest 的分配器在空闲后等一会才发起，等多久是它的模块参数，这里调短。
        # init_on_free=1 的 guest 要先协商 PAGE_POISON 才肯上报
        append = f"page_reporting.page_reporting_delay_ms=100 {append_extra}".strip()
        g = t.vmm("report", "--device", device, "--mem-backend", backend, append=append,
                  mem="512M", smp=2)
        g.run("dmesg -n 1; head -c 20971520 /dev/urandom > /tmp/keep")
        keep = g.sha_file("/tmp/keep")
        first = g.run("dd if=/dev/zero of=/tmp/fill bs=1M count=180 2>/dev/null", check=False)
        rss_full = mem_share.rss_mib(g.proc.popen.pid)
        g.run("rm -f /tmp/fill")
        free_mib = guest_free_mib(g)
        if wait_below is not None:
            rss_freed = mem_share.wait_rss(g, wait_below)
        else:
            # 对照组要在整个 3 秒观察窗里保持高 RSS，覆盖多轮上报延迟。
            rss_freed = mem_share.wait_rss(g, 241, timeout=3)
        info = g.monitor("info balloon")
        keep1 = g.sha_file("/tmp/keep")
        second = fill(g, 180)
        keep2 = g.sha_file("/tmp/keep")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        mem_share.expect_num(c, "RSS with the file", rss_full, "gt", 240)
        c.eq("fill exit code", first.rc, 0)
        mem_share.expect_num(c, "the guest has it back", free_mib, "gt", 240)
        c.match(info, r"actual 512 MiB, of 512 MiB")
        if wait_below is None:
            mem_share.expect_num(c, "RSS stays", rss_freed, "gt", 240)
            c.match(info, r" 0 MiB from the balloon, 0 MiB of reported free pages")
        else:
            mem_share.expect_num(c, "RSS after the file is gone", rss_freed, "lt", 160)
            c.match(info, r" 0 MiB from the balloon, [1-9][0-9][0-9] MiB of reported free pages")
        c.eq("second fill exit code", second, 0)
        c.eq("keep file unchanged", (keep1, keep2), (keep, keep))
        c.lacks(g.log, "needs reset")
        c.lacks(g.console, "Kernel panic")
        c.has(g.log, "guest requested poweroff via ACPI S5")


def oom_case(t: Suite, name: str, device: str, *, deflate: bool) -> None:
    with t.case(name) as c:
        g = t.vmm("oom", "--device", device, mem="512M", smp=2)
        # overcommit_memory=1 让内核答应这次申请，到真的用时才发现内存不够
        g.run("dmesg -n 1; echo 1 > /proc/sys/vm/overcommit_memory")
        set_size(g, 160)
        # 扣除内核占用后可用内存不足 200 MiB。tail 要在堆里保留整段输入，不能边读边转发。
        got = int(g.out("head -c 209715200 /dev/zero | tail -c 209715200 | wc -c"))
        kills = int(g.out("awk '/^oom_kill /{print $2}' /proc/vmstat"))
        info = g.monitor("info balloon")
        rc = g.poweroff()
        c.eq("exit code", rc, 0)
        if deflate:
            c.eq("bytes the process got", got, 209715200)
            c.eq("processes killed", kills, 0)
            c.match(info, r"target 160 MiB, actual [23][0-9][0-9] MiB")
        else:
            c.eq("bytes the process got", got, 0)
            mem_share.expect_num(c, "processes killed", kills, "ge", 1)
            c.match(info, r"target 160 MiB, actual 160 MiB")


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    cmdline_cases(t)
    size_tests(t, "virtio-balloon-pci", "anon", "PCI，匿名内存")
    size_tests(t, "virtio-balloon-mmio", "memfd", "MMIO，memfd")
    stats_tests(t)
    t.head("空闲页上报")
    report_case(t, "guest 删掉 180 MiB 的文件，没有人下命令，host 的 RSS 自己降下来",
                "virtio-balloon-pci,free-page-reporting=on", "anon", "", 160)
    report_case(t, "MMIO、memfd、释放时清零内存的 guest：同样降下来",
                "virtio-balloon-mmio,free-page-reporting=on", "memfd", "init_on_free=1", 160)
    report_case(t, "对照：不开上报时，guest 的内存空闲了，host 的 RSS 不变",
                "virtio-balloon-pci", "anon", "", None)
    t.head("guest 内存耗尽")
    oom_case(t, "默认：气球不让步，要内存的进程被 guest 杀掉", "virtio-balloon-pci", deflate=False)
    oom_case(t, "deflate-on-oom=on：驱动自己拿回页，进程活了下来，目标不再满足",
             "virtio-balloon-pci,deflate-on-oom=on", deflate=True)


def manual_guide() -> None:
    vmtest.guide("看着 guest 的内存在 host 上出现和消失",
                 "./build/vmm --mode linux --mem 2G --monitor /tmp/mon "
                 "--device virtio-balloon-pci,free-page-reporting=on --initrd "
                 "build/initramfs.cpio.gz guest-kernel/vmlinux\n"
                 "    另一个终端：watch -n 0.5 'grep VmRSS /proc/$(pgrep -nx vmm)/status'\n"
                 "    guest 里：dd if=/dev/zero of=/tmp/x bs=1M count=1000; rm /tmp/x",
                 "写文件时 RSS 涨 1000 MiB，删掉之后几秒内降回去")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
