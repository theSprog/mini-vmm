#!/usr/bin/env python3
# tests/e2e/iothread-mq.py — 多个 I/O 线程：队列的读写落在分给它的线程上，多 CPU 同时写盘，整个设备搬到别的线程；忙时复位、插拔内存、改网卡队列对数
#
#   --iothread 多创建的线程处理设备分给它们的队列：
#     host 按线程统计写入的字节数，guest 从哪个队列写，字节就出现在哪个线程上
#     几个 CPU 同时写两块盘，host 核对镜像；整机复位时请求还在进行，复位后照常可用
#     写盘的同时插拔内存
#     只有一个组的设备（共享目录、SCSI、持久内存）整个搬到另一个线程上，几个设备同时忙时复位
#     网卡的每对收发队列在分给它的线程上读写 TAP；下载不断时反复改变队列对数
#
# 网卡用例不需要 root：在 user + net namespace 里建多队列 TAP（10.0.2.1）、
# 起对端 tests/net_peer.py。
#
# 判据的来源：暂停、复位、出错和正在处理的队列之间的次序由单元测试
# virtio_threads_test 在 ThreadSanitizer 下验证，锁的层级由 lock_test 验证。
# e2e 回答单测回答不了的问题：队列真的在指定的线程上处理。吞吐会随机器变化，
# 不能作判据，用内核按线程记的读写字节数，它与 guest 写下的字节恰好相等，而主
# 循环是 0。

import hashlib
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmnet
import vmtest
from disk_share import sha_file
from vmtest import Guest, Suite

MAKEFILE = str(vmtest.ROOT / "Makefile")


def io_counts(g: Guest) -> dict[str, tuple[int, int]]:
    """Per-thread rchar and wchar of the VMM, by thread name."""
    found = {}
    for task in Path(f"/proc/{g.proc.popen.pid}/task").iterdir():
        try:
            name = (task / "comm").read_text().strip()
            if name != "io" and not name.startswith("io-io"):
                continue
            values = dict(line.split(": ") for line in (task / "io").read_text().splitlines())
            found[name] = (int(values["rchar"]), int(values["wchar"]))
        except FileNotFoundError:
            # 线程可能在枚举后退出；用到的线程缺任何一次采样都得失败。
            continue
    return found


def moved(before: dict[str, tuple[int, int]], g: Guest, which: int) -> dict[str, int]:
    after = io_counts(g)
    return {name: after[name][which] - before[name][which] for name in before}


def refused(t: Suite, name: str, args: list[str], message: str) -> None:
    with t.case(name) as c:
        c.parse_error(message, *args, both_streams=True)


def option_tests(t: Suite) -> None:
    t.head("命令行约束")
    disk = ["--drive", "id=d0,file=x.img"]
    dev = "virtio-blk-pci,drive=d0"
    refused(t, "--iothread 只有 id 一个属性", ["--iothread", "name=a"],
            "unknown property 'name' (valid: id)")
    refused(t, "--iothread 的 id 重复", ["--iothread", "id=a", "--iothread", "id=a"],
            "duplicate id 'a'")
    refused(t, "iothreads= 引用不存在的线程",
            ["--iothread", "id=a", *disk, "--device", f"{dev},iothreads=a:b"],
            "no --iothread with id 'b'")
    refused(t, "iothreads= 里有空的一项",
            ["--iothread", "id=a", *disk, "--device", f"{dev},iothreads=a:"],
            "no --iothread with id ''")
    refused(t, "同一个线程列了两次",
            ["--iothread", "id=a", *disk, "--device", f"{dev},iothreads=a:a"],
            "iothread 'a' is listed twice")
    refused(t, "只在主循环上工作的设备不认识 iothreads=",
            ["--iothread", "id=a", "--device", "virtio-rng-pci,iothreads=a"],
            "unknown property 'iothreads'")
    refused(t, "队列由别的进程处理时不能指定线程",
            ["--iothread", "id=a", "--device", "virtio-blk-pci,vhost-user=/nonexistent,iothreads=a"],
            "iothreads= does not apply")
    refused(t, "共享目录由 virtiofsd 提供时不能指定线程",
            ["--iothread", "id=a", "--device",
             "virtio-fs-pci,tag=t,vhost-user=/nonexistent,iothreads=a"],
            "iothreads= does not apply")
    refused(t, "队列由 vDPA 设备处理时不能指定线程",
            ["--iothread", "id=a", "--device", "virtio-blk-pci,vdpa=/nonexistent,iothreads=a"],
            "iothreads= does not apply")
    with t.case("--iothread 只用于 --mode linux") as c:
        p = t.start("vmm", t.paths.vmm, "--mode", "long64", "--iothread", "id=a", MAKEFILE)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--iothread requires --mode linux")


# 哪个 CPU 用哪个队列由 guest 内核决定，从 mq/N/cpu_list 取。在那个 CPU 上写 4 MiB，
# 只有队列 N 所在的线程应该写镜像
def placement_tests(t: Suite, dev: str) -> None:
    t.head(f"队列分给线程（{dev}）")

    disk = t.disk(f"p-{dev}.img", 64 << 20)
    g = t.vmm(f"place-{dev}", "--iothread", "id=io0", "--iothread", "id=io1",
              "--drive", f"id=p0,file={disk}",
              "--device", f"{dev},drive=p0,iothreads=io0:io1", smp=4, mem="512M")
    for n in range(4):
        io0, io1 = (4, 0) if n % 2 == 0 else (0, 4)
        with t.case(f"队列 {n}：写入的 4 MiB 全部出自线程 io-io{n % 2}，主循环没有写") as c:
            if n == 0:
                g.run("dmesg -n 1")
            before = io_counts(g)
            g.run(f"cpu=$(cat /sys/block/vda/mq/{n}/cpu_list) && "
                  f"taskset $((1 << cpu)) dd if=/dev/zero of=/dev/vda bs=1M "
                  f"seek={n * 4} count=4 oflag=direct")
            # eventfd 的几个字节舍去。
            counts = moved(before, g, 1)
            c.eq("MiB written by io-io0/io-io1/io",
                 [counts[name] >> 20 for name in ("io-io0", "io-io1", "io")], [io0, io1, 0])
            if n == 3:
                c.eq("exit code", g.poweroff(), 0)


# 4 个 CPU 各写两块盘上自己的一段，两块盘共用两个线程。每段的内容都不同，写错位置、
# 丢掉或者互相覆盖都和 guest 自己算的摘要对不上
def parallel_tests(t: Suite) -> None:
    t.head("多个 CPU 同时读写")

    a = t.disk("a.img", 64 << 20)
    b = t.disk("b.img", 64 << 20)
    g = t.vmm("parallel", "--iothread", "id=io0", "--iothread", "id=io1",
              "--drive", f"id=a,file={a}",
              "--device", "virtio-blk-pci,drive=a,iothreads=io0:io1",
              "--drive", f"id=b,file={b}",
              "--device", "virtio-blk-pci,drive=b,iothreads=io1:io0,packed=on",
              smp=4, mem="512M")
    with t.case("8 个写入者读回自己写的内容，两块盘的镜像都和 guest 的数据一致") as c:
        g.run("set -e; for c in 0 1 2 3; do dd if=/dev/urandom of=/tmp/s$c bs=1M count=8; done")
        g.run("set -o pipefail; job() { taskset $((1 << $1)) dd if=/tmp/s$1 of=/dev/$2 "
              "bs=16k seek=$(($1 * 512)) oflag=direct && taskset $((1 << $1)) "
              "dd if=/dev/$2 bs=64k skip=$(($1 * 128)) count=128 iflag=direct | "
              "cmp - /tmp/s$1 && echo SAME; }; (for c in 0 1 2 3; do for d in vda vdb; do "
              "job $c $d & done; done; wait) > /tmp/out")
        c.eq("read back count", g.out("grep -cx SAME /tmp/out"), "8")
        g.run("sync")
        shas = [g.sha_file(f"/tmp/s{idx}") for idx in range(4)]
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.log, "needs reset")
        for idx, guest_sha in enumerate(shas):
            for label, img in (("a", a), ("b", b)):
                with open(img, "rb") as f:
                    f.seek(idx * (8 << 20))
                    host_sha = hashlib.sha256(f.read(8 << 20)).hexdigest()
                c.eq(f"{label}.img slice {idx} sha", guest_sha, host_sha)


# reboot -f 不等正在进行的写：内核复位设备时，两个线程都在处理队列。之后的几次启动要能
# 重新探测并读写
def reset_tests(t: Suite) -> None:
    t.head("请求进行中复位整机")

    img = t.disk("r.img", 64 << 20)
    g = t.vmm("reset", "--iothread", "id=io0", "--iothread", "id=io1",
              "--drive", f"id=r0,file={img}",
              "--device", "virtio-blk-pci,drive=r0,iothreads=io0:io1",
              smp=4, mem="512M")
    with t.case("4 个 CPU 写盘时 reboot -f 三次，之后磁盘照常读写") as c:
        for _ in range(3):
            for cpu in range(4):
                g.start(f"while taskset -c {cpu} dd if=/dev/zero of=/dev/vda bs=64k "
                        f"seek={cpu * 128} count=128 oflag=direct 2>/dev/null; "
                        f"do touch /tmp/ready{cpu}; done")
            g.run("until [ $(ls /tmp/ready? | wc -l) -eq 4 ] && "
                  "[ $(awk '{print $5}' /sys/block/vda/stat) -ge 200 ]; do sleep 0.1; done")
            with g.reboot():
                g.start("reboot -f")
        g.run("echo data-after-reset > /tmp/m && dd if=/tmp/m of=/dev/vda "
              "bs=512 seek=100000 conv=sync oflag=direct")
        got = g.out("set -o pipefail; dd if=/dev/vda bs=512 skip=100000 count=1 "
                    "iflag=direct | head -c 16")
        c.eq("exit code", g.poweroff(), 0)
        c.eq("data after reset", got, "data-after-reset")
        c.lacks(g.log, "needs reset")
        c.lacks(g.console, "Kernel panic")


def wait_plugged(g: Guest, size: int, timeout: float = 30.0) -> bool:
    deadline = time.monotonic() + timeout
    while True:
        reply = g.monitor("info virtio-mem")
        m = re.search(r"plugged (\d+) MiB", reply)
        if m:
            plugged = int(m.group(1))
            if (size == 256 and plugged == 256) or (size == 0 and plugged < 256):
                return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.1)


# 写盘的 buffer 用 online_movable 的内存，插拔时内核要把正在用的页迁走，VMM 在别的线程上
# 归还这些内存
def plug_tests(t: Suite) -> None:
    t.head("请求进行中插拔内存")

    img = t.disk("m.img", 64 << 20)
    g = t.vmm("plug", "--iothread", "id=io0", "--iothread", "id=io1",
              "--device", "virtio-mem-pci,id=m,size=256M",
              "--drive", f"id=m0,file={img}",
              "--device", "virtio-blk-pci,drive=m0,iothreads=io0:io1",
              append="memhp_default_state=online_movable", smp=2, mem="256M")
    with t.case("两个 CPU 不停写盘，内存插上、拔出各三次，写请求没有出错，镜像内容正确") as c:
        g.run("head -c 33554432 /dev/urandom > /tmp/s")
        writers = [g.start(f"while [ ! -e /tmp/stop ]; do taskset -c {cpu} dd if=/tmp/s "
                           f"of=/dev/vda bs=64k skip={cpu * 256} seek={cpu * 256} count=256 "
                           f"oflag=direct 2>/dev/null || exit 1; touch /tmp/ready{cpu}; done")
                   for cpu in range(2)]
        g.run("until [ -e /tmp/ready0 ] && [ -e /tmp/ready1 ]; do sleep 0.1; done")
        # 拔出时只等到开始归还：正在做 I/O 的页迁不走，驱动会隔一段越来越长的时间再试，
        # 全部拔完要多久取决于运气。
        for size in (256, 0, 256, 0, 256, 0):
            g.monitor(f"virtio-mem m {size}")
            c.true(f"plugged size did not follow {size} MiB", wait_plugged(g, size))
        g.run("touch /tmp/stop")
        for writer in writers:
            writer.wait()
        sha = g.sha_file("/tmp/s")
        g.run("sync")
        c.eq("exit code", g.poweroff(), 0)
        c.eq("image sha", sha, sha_file(img, 32 << 20))
        c.lacks(g.log, "needs reset")


# 队列共用状态的设备只有一个组，各交给一个线程
def other_args(t: Suite) -> list[str]:
    fs = t.work / "fs"
    p9 = t.work / "9p"
    fs.mkdir(exist_ok=True)
    p9.mkdir(exist_ok=True)
    s = t.disk("s.img", 64 << 20)
    n = t.disk("n.img", 128 << 20)
    return [
        "--iothread", "id=io0", "--iothread", "id=io1", "--iothread", "id=io2",
        "--iothread", "id=io3",
        "--device", f"virtio-fs-pci,tag=f,shared-dir={fs},iothreads=io0",
        "--device", f"virtio-9p-pci,tag=p,shared-dir={p9},iothreads=io1",
        "--drive", f"id=s0,file={s}", "--drive", f"id=n0,file={n}",
        "--device", "virtio-scsi-pci,id=hba,iothreads=io2",
        "--device", "scsi-hd,drive=s0,bus=hba.0",
        "--device", "virtio-pmem-pci,drive=n0,iothreads=io3",
    ]


def device_tests(t: Suite) -> None:
    t.head("整个设备交给一个线程")

    args = other_args(t)
    mounts = ("dmesg -n 1; mkdir -p /f /p; mount -t virtiofs f /f && "
              "mount -t 9p -o trans=virtio,version=9p2000.L p /p")
    g = t.vmm("devices", *args, smp=2, mem="512M")
    names = ("共享目录（virtio-fs）", "共享目录（virtio-9p）", "SCSI 磁盘")
    threads = ("io", "io-io0", "io-io1", "io-io2", "io-io3")
    targets = (("/f/a", "conv=fsync"), ("/p/a", "conv=fsync"), ("/dev/sda", "oflag=direct"))
    for n, (target, opts) in enumerate(targets):
        with t.case(f"{names[n]}：写入的 4 MiB 全部出自线程 io-io{n}") as c:
            if n == 0:
                g.run(mounts)
                g.run("dd if=/dev/urandom of=/tmp/s bs=1M count=4")
            before = io_counts(g)
            g.run(f"dd if=/tmp/s of={target} bs=64k {opts}")
            counts = moved(before, g, 1)
            c.eq("MiB written per thread", [counts[name] >> 20 for name in threads],
                 [4 if name == f"io-io{n}" else 0 for name in threads])
            if n == 2:
                c.eq("io-io3 bytes read during SCSI write", moved(before, g, 0)["io-io3"], 0)

    with t.case("持久内存：flush 请求由线程 io-io3 处理，四个设备写下的内容都正确") as c:
        guest = g.sha_file("/tmp/s")
        before = io_counts(g)
        g.run("dd if=/tmp/s of=/dev/pmem0 bs=64k conv=fsync")
        # 数据不经过 VMM，线程读到的只有 kick 的 eventfd。
        c.true("io-io3 did not wake up for the flush", moved(before, g, 0)["io-io3"] > 0)
        c.eq("exit code", g.poweroff(), 0)
        for path in (t.work / "fs" / "a", t.work / "9p" / "a",
                     t.work / "s.img", t.work / "n.img"):
            c.eq(f"{path.name} sha", guest, sha_file(path, 4 << 20))

    g2 = t.vmm("devices-reset", *args, smp=4, mem="512M")
    with t.case("四个设备都忙时 reboot -f 两次，之后都照常读写") as c:
        for _ in range(2):
            g2.run(mounts)
            # 复位不清空共享目录，不能拿上轮写出的非空文件证明这次写成功。
            for n, (path, opt) in enumerate((("/f/b", "conv=notrunc"), ("/p/b", "conv=notrunc"),
                                             ("/dev/sda", "oflag=direct"), ("/dev/pmem0", "conv=fsync"))):
                g2.start(f"while dd if=/dev/zero of={path} bs=64k count=64 {opt} 2>/dev/null; "
                         f"do touch /tmp/ready{n}; done")
            g2.run("until [ -s /f/b ] && [ -s /p/b ] && [ $(ls /tmp/ready? | wc -l) -eq 4 ] "
                   "&& [ $(awk '{print $5}' /sys/block/sda/stat) -ge 100 ]; do sleep 0.1; done")
            with g2.reboot():
                g2.start("reboot -f")
        g2.run(mounts)
        g2.run("set -e; for f in /f/c /p/c /dev/sda /dev/pmem0; do echo again > $f; done; "
               "sync; echo 3 > /proc/sys/vm/drop_caches")
        for path in ("/f/c", "/p/c", "/dev/sda", "/dev/pmem0"):
            c.eq(path, g2.out(f"head -c 5 {path}"), "again")
        c.eq("exit code", g2.poweroff(), 0)
        c.lacks(g2.log, "needs reset")
        c.lacks(g2.console, "Kernel panic")


def net_tests(t: Suite) -> None:
    t.head("网卡的收发队列分给线程")

    if not vmnet.ready(t, "网卡用例"):
        return
    ns = vmnet.tap(t, "10.0.2.1", multi_queue=True)
    peer = vmnet.NetPeer(ns, "10.0.2.1", 16)
    blob = peer.blob_sha256
    g = t.vmm("net", "--iothread", "id=io0", "--iothread", "id=io1",
              "--netdev", "tap,id=n0,ifname=tap0,queues=4",
              "--device", "virtio-net-pci,netdev=n0,iothreads=io0:io1",
              smp=4, mem="512M", wrap=ns.wrap)
    get = "wget -q -O - http://10.0.2.1:8080/blob | sha256sum | cut -c1-64"
    # 绑在 CPU k 上的下载用第 k 对队列：驱动按 CPU 选发送队列，TAP 把回包送回同号的队列。确认可能
    # 在别的 CPU 上发出，之后的一小段回包就换了队列，所以只要求绝大部分
    for k in range(4):
        with t.case(f"绑在 CPU {k} 的下载：16 MiB 里的绝大部分由线程 "
                    f"io-io{k % 2} 从 TAP 读出") as c:
            if k == 0:
                g.run("set -e; ip link set eth0 up; ip addr add 10.0.2.15/24 dev eth0; "
                      'until [ "$(cat /sys/class/net/eth0/carrier)" = 1 ]; do sleep 0.1; done')
            before = io_counts(g)
            data = g.out(f"set -o pipefail; taskset -c {k} {get}", timeout=120)
            c.eq(f"download from CPU {k}", data, blob)
            counts = moved(before, g, 0)
            m0, m1, mm = (counts[name] >> 20 for name in ("io-io0", "io-io1", "io"))
            pair, other = (m0, m1) if k % 2 == 0 else (m1, m0)
            c.true(f"MiB read by the pair's thread {pair}, the other {other}, "
                   f"the main loop {mm}", pair >= 12 and other < 4 and mm < 4)

    with t.case("4 个下载不断时改变队列对数 32 次，每次下载的内容都正确") as c:
        downloads = [g.start(f"set -eo pipefail; while [ ! -e /tmp/stop ]; do "
                             f"taskset -c {k} {get}; done") for k in range(4)]
        # 每种队列数下给正在传输的连接留一段运行时间。
        changes = g.out("set -e; for i in $(seq 8); do for n in 1 3 2 4; do "
                        "ethchan eth0 $n > /dev/null; echo $n; sleep 0.1; done; done", timeout=120)
        c.eq("queue changes", changes.split(), ["1", "3", "2", "4"] * 8)
        g.run("touch /tmp/stop")
        for k, download in enumerate(downloads):
            sums = download.wait(timeout=120).out.splitlines()
            c.eq(f"download hashes on CPU {k}", set(sums), {blob})
        c.eq("exit code", g.poweroff(), 0)
        c.lacks(g.log, "needs reset")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    option_tests(t)
    if not setup:
        return
    placement_tests(t, "virtio-blk-pci")
    placement_tests(t, "virtio-blk-mmio")
    parallel_tests(t)
    reset_tests(t)
    plug_tests(t)
    device_tests(t)
    net_tests(t)


def manual_guide() -> None:
    vmtest.guide(
        "磁盘：四个队列放在主循环、一个和两个 I/O 线程上（Arch guest，fio）",
        "python3 tests/blk_fio.py --devices virtio-blk-pci --rw randread --depths 32 "
        "--jobs 4 --bs 128 \\\n"
        "    --iothreads 2 --dev-props '' --dev-props iothreads=io0 "
        "--dev-props iothreads=io0:io1",
        "每组一行：吞吐、每次 I/O 的 exit、整个 VMM 和 I/O 线程各用了多少 CPU")
    vmtest.guide(
        "网卡：四对队列放在主循环、一个和两个 I/O 线程上，以及 vhost-net（Arch guest，"
        "iperf3 -P 4）",
        "python3 tests/net_iperf.py --devices virtio-net-pci --smp 4 --parallel 4 "
        "--netdev-props queues=4 \\\n"
        "    --iothreads 2 --dev-props '' --dev-props iothreads=io0 "
        "--dev-props iothreads=io0:io1\n"
        "python3 tests/net_iperf.py --devices virtio-net-pci --smp 4 --parallel 4 "
        "--netdev-props queues=4,vhost=on",
        "每组一行：两个方向的吞吐、整个 VMM 和 I/O 线程（vhost 时是它的内核线程）"
        "各用了多少 CPU")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
