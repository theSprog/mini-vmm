#!/usr/bin/env python3
# tests/e2e/usernet-tcp-recovery.py — guest 和 --netdev user 之间的网线会丢包、重复、弄坏、打乱次序时，TCP 的内容仍然一个字节不差，速度和 Linux 自己的 TCP 相当
#
# 网线的毛病由 --netdev 的属性给出（loss、delay 等），对 user 和 tap 一样，所以可以把协议栈换成 host
# 内核的 TCP，在同一条线上比较。判据来自协议栈之外：内容的 sha256 由 tests/tcp_peer.py 计算，协议栈
# 的 SACK 有没有用、合不合理由 guest 内核的计数说明，速度和 host 内核比。每种恢复的步骤由单元测试
# usernet_tcp_recovery_test 逐段验证。
#
# 需要非特权 user namespace，缺了整个 suite SKIP；比较速度的那一组还需要能打开 /dev/net/tun。

import csv
import re
import statistics
import xml.etree.ElementTree as ET
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from usernet import GATEWAY, GUEST, parallel_downloads, wait_for
from tcp_peer import digest
from vmnet import counters, ready, sha256, tap, upload
from vmtest import ROOT, TESTS, Failed, Guest, Netns, Suite


# 每一种毛病都有，来回 10 毫秒。带宽足够，瓶颈是丢包。
BAD_LINK = "loss=3,duplicate=2,corrupt=1,reorder=3,delay=5"
SIZE = 2 << 20
SIZES = [30000 + i * 7001 for i in range(10)]
# 比较速度的线：没有带宽瓶颈，速度取决于 cwnd 从随机丢包里恢复得多快。
FAIR_LINK = "loss=1,delay=10"
FAIR = 6 << 20
TRACE = ROOT / "tools/tcp_plot.py"


def boot(t: Suite, who: str, ns: Netns, net: str, ip: str = "dhcp") -> Guest:
    ns.start("peer", "python3", TESTS / "tcp_peer.py", "7000=hash", "7002=bytes").out.wait("^ready")
    return t.vmm(who, "--netdev", net, "--device", "virtio-net-pci,netdev=n0", append=f"ip={ip}", wrap=ns.wrap)


def stats(text: str) -> Counter:
    # 协议栈只打印非零项。
    return Counter({k: int(v) for k, v in re.findall(r" ((?:tcp|ipv4)\.\w+) (\d+)", text)})


def bad_link(t: Suite, g: Guest) -> None:
    with t.case("guest 发出的内容完整：先到的段留着，等前面的补上（tcp.early）") as c:
        g.run(f"ping -c 1 -W 5 {GATEWAY}")
        want = upload(g, SIZE)
        c.eq("upload", g.out(f"nc {GATEWAY} 7000 < /tmp/up"), want)
        c.true("want early segments", stats(g.monitor("info usernet"))["tcp.early"] > 0)
    with t.case("发给 guest 的内容完整：丢了的重传（重传和 SACK 恢复次数都非零）") as c:
        c.eq("download", sha256(g, f"echo {SIZE} | nc {GATEWAY} 7002"), digest(SIZE))
        counts = stats(g.monitor("info usernet"))
        for k in ("tcp.retransmitted", "tcp.recovery"):
            c.true(k, counts[k] > 0)
    with t.case(f"{len(SIZES)} 条短的连接同时在这条线上，每一条的内容都对") as c:
        parallel_downloads(c, g, GATEWAY, 7002, SIZES)
    with t.case("guest 的程序不读，窗口关上：协议栈隔一阵问一次（tcp.probe 增加）；接着读，内容完整") as c:
        before = stats(g.monitor("info usernet"))["tcp.probe"]
        # 接收缓冲小一些，guest 的程序不读时窗口才关得上。
        g.run("echo 4096 32768 65536 > /proc/sys/net/ipv4/tcp_rmem && mkfifo /tmp/go")
        down = g.start(f"set -o pipefail; echo {SIZE + 1} | nc {GATEWAY} 7002 | {{ read x < /tmp/go; sha256sum; }}")
        # 不能看 guest 有一阵没收到东西就当作窗口关上了：等着重传时也很安静。时限兜底协议栈不问。
        wait_for(lambda: stats(g.monitor("info usernet"))["tcp.probe"] > before, 30, "a new window probe")
        g.run("echo > /tmp/go")
        c.eq("resumed", down.wait().out.strip(), f"{digest(SIZE + 1)}  -")
    with t.case("guest 的内核用协议栈报告的 SACK 找到了丢掉的段，没有一条是它认为不合理的") as c:
        ext = counters(g.out("cat /proc/net/netstat"), "TcpExt")
        c.true("TCPSackRecovery", ext["TCPSackRecovery"] > 0)
        c.eq("TCPSACKDiscard", ext["TCPSACKDiscard"], 0)
    with t.case("坏了的段两边都扔掉") as c:
        c.true("InErrs", counters(g.out("cat /proc/net/snmp"), "Tcp")["InErrs"] > 0)
        counts = stats(g.monitor("info usernet"))
        c.true("bad checksums", counts["tcp.bad_checksum"] + counts["ipv4.bad_checksum"] > 0)
    with t.case(f"网线真的有每一种毛病（{BAD_LINK}）") as c:
        c.eq("exit code", g.poweroff(), 0)
        # monitor 能定位是哪次传输触发了事件；退出日志也必须报告这些计数。
        final = stats(g.log.text)
        for key in ("tcp.early", "tcp.retransmitted", "tcp.recovery", "tcp.probe"):
            c.true(key, final[key] > 0)
        c.true("bad checksums", final["tcp.bad_checksum"] + final["ipv4.bad_checksum"] > 0)
        for direction in ("from", "to"):
            c.match(g.log, rf"link: {direction} the guest: \d+ frames, [1-9]\d* lost, [1-9]\d* duplicated, "
                           r"[1-9]\d* corrupted, [1-9]\d* reordered")


def measure(t: Suite, g: Guest, cubic=None):
    name = (f"拥塞控制 {g.name}：两个方向的内容完整" if g.name != "linux" else
            "同一条线换成 host 内核的 TCP：下载 / 上传时协议栈的 cubic 用时不到它的两倍")
    with t.case(name) as c:
        g.run(f"ping -c 1 -W 5 {GATEWAY}")
        down = g.run(f"time -p sh -c 'echo {FAIR} | nc {GATEWAY} 7002 | sha256sum'")
        c.eq("download", down.out.strip(), f"{digest(FAIR)}  -")
        want = upload(g, FAIR)
        up = g.run(f"time -p nc {GATEWAY} 7000 < /tmp/up")
        c.eq("upload", up.out.strip(), want)
        times = [float(re.findall(r"^real\s+(\S+)", r.err, re.M)[0]) for r in (down, up)]
        t.say(f"{g.name}: download {times[0]}s {times[1]}s")
        c.eq("exit code", g.poweroff(), 0)
        if cubic:
            for direction, a, b in zip(("down", "up"), cubic.result(), times):
                c.true(f"{direction}: cubic {a}s vs Linux {b}s", a < b * 2)
        return times


def traces(t: Suite, guests: list[Guest]) -> None:
    rows = {}
    with t.case("tcp-trace 记下的和计数一致，能画成图") as c:
        svg = t.work / "plot.svg"
        plot = t.start("plot", TRACE, *(f"{g.name}={t.work}/{g.name}.csv" for g in guests),
                       "--connection", ":7002", "-o", svg)
        c.eq("plot exit code", plot.wait(), 0)
        for g in guests:
            # SYN 和 FIN 也各占一个序号。计数包括所有连接，上传那条也会超时，因为回执可能丢。
            c.match(plot.out, rf"^{g.name}: .* acked {FAIR + 2} bytes .* recoveries [1-9]")
            with (t.work / f"{g.name}.csv").open() as f:
                rows[g.name] = list(csv.reader(f))
            events = Counter(row[2] for row in rows[g.name])
            counts = stats(g.log.text)
            c.eq(g.name, (events["recovery"], events["timeout"]), (counts["tcp.recovery"], counts["tcp.rto"]))
        ET.parse(svg)
    with t.case("丢一次包，cubic 把窗口减到七成，reno 减到一半") as c:
        for name, low, high in (("cubic", .65, .72), ("reno", .45, .52)):
            records = rows[name]
            ratios = [int(b[5]) / int(a[4]) for a, b in zip(records, records[1:]) if b[2] == "recovery"]
            c.true(f"{name}: too few recoveries", len(ratios) >= 3)
            median = statistics.median_high(ratios)
            c.true(f"{name}: median {median}", low < median < high)


def auto_tests(t: Suite) -> None:
    if not t.setup() or not ready(t, "usernet-tcp-recovery"):
        return
    bad = boot(t, "bad", Netns(t), f"user,id=n0,{BAD_LINK}")
    guests = [boot(t, who, Netns(t), f"user,id=n0,{FAIR_LINK},congestion={who},tcp-trace={t.work}/{who}.csv")
              for who in ("cubic", "reno")]
    try:
        ns = tap(t, GATEWAY)
    except Failed as e:
        t.skip("和 Linux 自己的 TCP 比较速度", str(e))
        linux = None
    else:
        ns.run("sysctl", "-qw", "net.ipv4.tcp_congestion_control=cubic")
        linux = boot(t, "linux", ns, f"tap,id=n0,ifname=tap0,{FAIR_LINK}",
                     f"{GUEST}::{GATEWAY}:255.255.255.0::eth0:off")
    # 几台 guest 大部分时间都在等网线，传输同时进行。
    with ThreadPoolExecutor() as pool:
        jobs = [pool.submit(measure, t, g) for g in guests]
        if linux:
            jobs.append(pool.submit(measure, t, linux, jobs[0]))
        bad_link(t, bad)
        for job in jobs:
            job.result()
    traces(t, guests)


def manual_guide() -> None:
    vmtest.guide("看拥塞窗口怎样变化",
                 "./build/vmm --mode linux --netdev user,id=n0,rate=10,delay=10,queue=40,tcp-trace=/tmp/t.csv "
                 "--device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd build/initramfs.cpio.gz "
                 "guest-kernel/vmlinux",
                 f"host 上先 python3 tests/tcp_peer.py 127.0.0.1:7002=bytes &，guest 里 echo 20000000 | nc {GATEWAY} 7002 "
                 f"| sha256sum，关机之后 {TRACE} /tmp/t.csv -o /tmp/t.svg，用浏览器打开")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
