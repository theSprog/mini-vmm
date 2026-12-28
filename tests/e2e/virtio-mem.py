#!/usr/bin/env python3
# tests/e2e/virtio-mem.py — 内存热插拔：目标变化让 guest 内存和 host 占用跟着变，四种后端访问插上的内存，PCI/MMIO，复位
#
#   没改过的 Linux virtio_mem 驱动和内存热插拔：
#     monitor 提高目标后，guest 的 MemTotal 恰好变大那么多，用得满；降低目标后变回去，host
#     上这段内存一个字节都不占，guest 一直留着的文件被迁走、内容不变
#     guest 腾不出内存时只拔出一部分，正在用的内存不受影响，腾出来之后再要求就全部拔出
#     各种后端都能访问插上的内存：VMM 自己、vhost-user（另一个进程）、vhost（内核，按内存
#     表翻译）、vDPA 设备（按 IOTLB 翻译）；拔出再插回来之后仍然能
#     匿名内存与 memfd，PCI 与 MMIO，两个设备，整机复位
#
# 判据的来源：guest 的 MemTotal 取自 /proc/meminfo，内存块在线数取自
# /sys/devices/system/memory/memory*/state；host 的 RSS 取自 /proc/PID/status，memfd 的
# 占用取自 /proc/PID/fd 的 stat；后端读回的内容用 sha256 核对。请求的格式和每一种拒绝由
# 单元测试 virtio_mem_test 验证，块的状态、监听者的次序和还页由 mem_plug_test 验证，内存
# 表和 IOTLB 的内容由各个后端自己的单元测试验证。
#
# guest 的内核参数 memhp_default_state 决定驱动加进来的内存怎样用。online_movable 只放能迁
# 移的页，保证拔得出来；online_kernel 让内核自己的数据也用它，socket 的 buffer、块设备的请求
# 才会落在插上的内存里。256 MiB 的 guest 没有 4 GiB 以上的内存，插上的内存全在那里，内核又
# 优先从高处分配，所以两种用法下新的分配都先用插上的内存。

import os
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import mem_share
import vmtest
import vmvdpa
from disk_share import sha_file
from vmtest import Guest, Suite

BLK_BACKEND = str(vmtest.ROOT / "build" / "vhost-user-blk")
PEER = str(vmtest.TESTS / "vsock_peer.py")
# CID 整台 host 共用，按进程号取
CID = 2000000 + os.getpid()


def online_blocks(g: Guest) -> int:
    return int(g.out("grep -lx online /sys/devices/system/memory/memory*/state | wc -l"))


# 等到整个 guest 恰好有 want 个内存块在线，每块 128 MiB。驱动先向设备申请、再把内存交给内核
# 上线，所以设备说插好了的时候 MemTotal 可能还差最后一块。上限兜的是上线失败
def wait_online(g: Guest, want: int, timeout: float = 20.0) -> None:
    deadline = time.monotonic() + timeout
    while True:
        got = online_blocks(g)
        if got == want:
            return
        if time.monotonic() >= deadline:
            raise vmtest.Failed(f"{g.name}: {got} memory blocks online, want {want}")
        time.sleep(0.1)


# 等 monitor 的设备 dev 插上的恰好是 mib MiB，返回最后的状态。上限兜的是驱动做不到
def wait_plugged(g: Guest, dev: str, mib: int, timeout: float = 20.0) -> str:
    pattern = rf"{re.escape(dev)}: .*plugged {mib} MiB"
    info = mem_share.wait_monitor(g, "info virtio-mem", pattern, timeout)
    if plugged_mib(info, dev) != mib:
        raise vmtest.Failed(f"{dev}: expected {mib} MiB plugged: {info}")
    return info


def set_size(g: Guest, dev: str, mib: int) -> str:
    g.monitor(f"virtio-mem {dev} {mib}")
    return wait_plugged(g, dev, mib)


def plugged_mib(reply: str, dev: str) -> int | None:
    m = re.search(rf"{re.escape(dev)}: requested \d+ MiB, plugged (\d+) MiB", reply)
    return int(m[1]) if m else None


def cmdline_cases(t: Suite) -> None:
    t.head("命令行约束")
    with t.case("缺属性、大小不对、排在 vhost 设备后面：启动时报错") as c:
        c.refuses("missing property 'id'", "--device", "virtio-mem-pci,size=128M")
        c.refuses("missing property 'size'", "--device", "virtio-mem-pci,id=m")
        c.refuses("block-size must be a power of two and at least 2 MiB",
                  "--device", "virtio-mem-mmio,id=m,size=128M,block-size=3M")
        c.refuses("requested-size is larger than size",
                  "--device", "virtio-mem-pci,id=m,size=128M,requested-size=256M")
        c.refuses("unknown property 'blocksize'",
                  "--device", "virtio-mem-pci,id=m,size=128M,blocksize=2M")
        if os.access("/dev/vhost-vsock", os.R_OK | os.W_OK):
            c.refuses("devices that add memory must come before it",
                      "--device", f"virtio-vsock-pci,vhost=on,guest-cid={CID + 1}",
                      "--device", "virtio-mem-pci,id=m,size=128M")
        else:
            t.say("   after another device: skipped (no access to /dev/vhost-vsock)")


def size_tests(t: Suite, type_: str, back: str, name: str, extra: tuple[object, ...] = ()) -> None:
    # 256 MiB 的 guest，最多再插 512 MiB。文件系统 /m 能用到九成内存，keep 一直留着，
    # fill 用来把插上的内存写满
    t.head(f"改变大小：{name}")
    blocks = 3 if any("id=n," in str(a) for a in extra) else 2
    g = t.vmm(f"size-{back}", "--mem-backend", back,
              "--device", f"{type_},id=m,size=512M,requested-size=128M", *extra,
              append="memhp_default_state=online_movable", mem="256M", smp=2)
    total2 = None
    keep = file_full = None
    total1 = rss_full = None
    with t.case("128 → 512 MiB：guest 多出 384 MiB，写得满") as c:
        wait_plugged(g, "m", 128)
        g.run("dmesg -n 1")
        wait_online(g, blocks + 1)
        total0 = mem_share.guest_total(g)
        info512 = set_size(g, "m", 512)
        wait_online(g, blocks + 4)
        total1 = mem_share.guest_total(g)
        g.run("set -e; mkdir /m; mount -t tmpfs -o size=600m none /m; "
              "head -c 41943040 /dev/urandom > /m/keep")
        keep = g.sha_file("/m/keep")
        fill = g.run("dd if=/dev/zero of=/m/fill bs=1M count=440 2>/dev/null", check=False)
        rss_full = mem_share.rss_mib(g.proc.popen.pid)
        file_full = mem_share.memfd_used_kib(g, 512)
        c.match(info512, r"m: requested 512 MiB, plugged 512 MiB, of 512 MiB in blocks of 2 MiB")
        mem_share.expect_num(c, "memory the guest got", mem_share.diff(total1, total0), "eq", 384)
        c.eq("fill exit code", fill.rc, 0)
        mem_share.expect_num(c, "RSS with the memory in use", rss_full, "gt", 480)

    with t.case("512 → 0 MiB：guest 少了 512 MiB，host 收回内存，留着的文件内容不变") as c:
        g.run("rm /m/fill")
        info0 = set_size(g, "m", 0)
        rss_small = mem_share.rss_mib(g.proc.popen.pid)
        file_small = mem_share.memfd_used_kib(g, 512)
        total2 = mem_share.guest_total(g)
        keep1 = g.sha_file("/m/keep")
        iomem = g.out("cat /proc/iomem")
        c.match(info0, r"m: requested 0 MiB, plugged 0 MiB")
        mem_share.expect_num(c, "memory the guest gave up", mem_share.diff(total1, total2),
                             "eq", 512)
        mem_share.expect_num(c, "RSS went down by", mem_share.diff(rss_full, rss_small),
                             "gt", 300)
        if back == "memfd":
            mem_share.expect_num(c, "file of the region before, KiB", file_full, "gt", 307200)
            mem_share.expect_num(c, "file of the region after, KiB", file_small, "eq", 0)
            c.match(info0, r"n: requested 128 MiB, plugged 128 MiB")
        else:
            c.has(iomem, "System RAM")
            c.lacks(iomem, "System RAM (virtio_mem)")
        c.eq("keep file unchanged after unplug", keep1, keep)

    with t.case("0 → 256 MiB：拔出过的块可以再插；整机复位后新的驱动从头插上") as c:
        set_size(g, "m", 256)
        wait_online(g, blocks + 2)
        total3 = mem_share.guest_total(g)
        keep2 = g.sha_file("/m/keep")
        with g.reboot():
            g.start("reboot -f")
        wait_plugged(g, "m", 256)
        g.run("dmesg -n 1")
        wait_online(g, blocks + 2)
        total4 = mem_share.guest_total(g)
        rc = g.poweroff()
        mem_share.expect_num(c, "plugged again", mem_share.diff(total3, total2), "eq", 256)
        c.eq("keep file unchanged after replug", keep2, keep)
        mem_share.expect_num(c, "the same after the reset", total4, "eq", total3)
        c.lacks(g.log, "needs reset")
        c.lacks(g.console, "Kernel panic")
        c.eq("exit code", rc, 0)


# guest 用着 350 MiB，只靠自己的 256 MiB 放不下，所以插上的 512 MiB 不可能全部拔出
def busy_tests(t: Suite) -> None:
    t.head("guest 腾不出内存")
    g = t.vmm("busy", "--device", "virtio-mem-pci,id=m,size=512M,requested-size=512M",
              append="memhp_default_state=online_movable", mem="256M", smp=2)
    with t.case("目标是 0：能拔的拔掉，用着的留下，文件不受影响，没有进程被杀") as c:
        wait_plugged(g, "m", 512)
        g.run("set -e; dmesg -n 1; mkdir /m; mount -t tmpfs -o size=600m none /m; "
              "head -c 367001600 /dev/urandom > /m/f")
        file_sha = g.sha_file("/m/f")
        g.monitor("virtio-mem m 0")
        deadline = time.monotonic() + 20.0
        while True:
            info = g.monitor("info virtio-mem")
            left = plugged_mib(info, "m")
            if left != 512 or time.monotonic() >= deadline:
                break
            time.sleep(0.1)
        file1 = g.sha_file("/m/f")
        oom = int(g.out("awk '/^oom_kill /{print $2}' /proc/vmstat"))
        left = plugged_mib(g.monitor("info virtio-mem"), "m")
        mem_share.expect_num(c, "some of it is gone", left, "lt", 512)
        mem_share.expect_num(c, "but not what is in use", left, "ge", 100)
        c.eq("file unchanged while unplugging", file1, file_sha)
        c.eq("processes killed", oom, 0)
    with t.case("删掉文件再要求一次：全部拔出") as c:
        g.run("rm /m/f")
        info0 = set_size(g, "m", 0)
        rc = g.poweroff()
        c.match(info0, r"m: requested 0 MiB, plugged 0 MiB")
        c.eq("exit code", rc, 0)


# 三轮：插上之后，拔出之后，再插上之后。每一轮对每块盘写 32 MiB 新的随机数据再读回来，都是
# direct I/O；vsock 两个方向各传 16 MiB
def backend_round(t: Suite, g: Guest, r: int, n: int, vsock: bool, down: Path) -> dict:
    out: dict = {"disks": {}}
    for i in range(1, n + 1):
        dev = f"/dev/vd{'abc'[i - 1]}"
        r_dd = g.run("set -e; trap 'rm -f /m/a /m/b' EXIT; "
                     "dd if=/dev/urandom of=/m/a bs=1M count=32; "
                     "test $(stat -c %s /m/a) = 33554432; "
                     f"dd if=/m/a of={dev} bs=1M oflag=direct; "
                     f"dd if={dev} of=/m/b bs=1M count=32 iflag=direct; "
                     "cmp /m/a /m/b", check=False)
        out["disks"][i] = r_dd.rc
    if not vsock:
        return out
    g.run("head -c 16777216 /dev/urandom > /m/up")
    out["up_guest"] = g.sha_file("/m/up")
    listen = g.start(f"vsock listen 500{r} < /m/up > /m/down")
    peer = t.start("connect", PEER, "connect", f"cid:{CID}", 5000 + r, "--send", down,
                   "--recv", t.work / f"up{r}")
    out["peer_rc"] = peer.wait()
    listen.wait()
    out["down_guest"] = g.sha_file("/m/down")
    out["up_host"] = sha_file(t.work / f"up{r}")
    g.run("rm -f /m/up /m/down")
    return out


def backend_tests(t: Suite, node: str | None) -> None:
    t.head("后端访问插上的内存")
    # 各后端必须共享三轮热插拔，任何一轮失败都不能拿残缺的结果判断其余用例。
    with t.case("插上、拔出、再插上之后：各后端完成三轮 I/O") as c:
        a_img, b_img = t.disk("a.img", 64 << 20), t.disk("b.img", 64 << 20)
        down = t.work / "down"
        down.write_bytes(os.urandom(16 << 20))
        vu = t.work / "vu.sock"
        blk = t.start("blk", BLK_BACKEND, f"--socket-path={vu}", f"--blk-file={b_img}")
        mem_share.wait_socket(blk, vu)
        n = 2
        devices: list[object] = []
        if node:
            n = 3
            devices += ["--device", f"virtio-blk-pci,vdpa={node}"]
        vsock = os.access("/dev/vhost-vsock", os.R_OK | os.W_OK)
        if vsock:
            devices += ["--device", f"virtio-vsock-pci,vhost=on,guest-cid={CID}"]
        g = t.vmm("backend", "--mem-backend", "memfd",
                  "--drive", f"id=d,file={a_img}",
                  "--device", "virtio-mem-pci,id=m,size=512M,requested-size=512M",
                  "--device", "virtio-blk-pci,drive=d",
                  "--device", f"virtio-blk-pci,vhost-user={vu}", *devices,
                  append="memhp_default_state=online_kernel", mem="256M", smp=2)
        rounds: list[dict] = []
        left = None
        wait_plugged(g, "m", 512)
        g.run("set -e; dmesg -n 1; mkdir /m; mount -t tmpfs -o size=100m none /m")
        for r in range(1, 4):
            rounds.append(backend_round(t, g, r, n, vsock, down))
            if r == 1:
                g.monitor("virtio-mem m 0")
                deadline = time.monotonic() + 10.0
                while True:
                    info = g.monitor("info virtio-mem")
                    left = plugged_mib(info, "m")
                    if (left is not None and left < 384) or time.monotonic() >= deadline:
                        break
                    time.sleep(0.1)
            if r == 2:
                set_size(g, "m", 512)
        dmesg = g.out("dmesg")
        c.true("empty guest log", dmesg)
        errors = re.findall(r"i/o error|virtio.*(?:error|broken)", dmesg, re.I)
        rc = g.poweroff()
        blk_rc = blk.wait()
        c.lacks(g.log, "needs reset")
    if c.bad:
        return

    titles = ((1, "virtio-blk，VMM 自己访问"), (2, "vhost-user-blk，另一个进程访问"),
              (3, "vDPA 磁盘，设备访问"))
    for i, title in titles:
        if i > n:
            t.skip(title, vmvdpa.SETUP)
            continue
        with t.case(f"{title}：插上、拔出、再插上之后，写进去的都读得回来") as c:
            c.eq("exit code", rc, 0)
            for r in range(3):
                c.eq(f"disk {i} round {r + 1} same", rounds[r]["disks"][i], 0)
            mem_share.expect_num(c, "memory left after the unplug", left, "lt", 384)
            c.eq("errors in the guest log", errors, [])
            if i == 2:
                c.eq("vhost-user-blk exit code", blk_rc, 0)
    if not vsock:
        t.skip("vhost-vsock，内核访问", "needs read-write access to /dev/vhost-vsock")
        return
    with t.case("vhost-vsock，内核访问：每一次两个方向的数据都完整") as c:
        c.eq("exit code", rc, 0)
        for r, item in enumerate(rounds, 1):
            c.eq(f"round {r} peer exit code", item["peer_rc"], 0)
            c.eq(f"round {r} upload", item["up_guest"], item["up_host"])
            c.eq(f"round {r} download", item["down_guest"], sha_file(t.work / "down"))


def auto_tests(t: Suite) -> None:
    if not t.setup():
        return
    cmdline_cases(t)
    size_tests(t, "virtio-mem-pci", "anon", "PCI，匿名内存")
    size_tests(t, "virtio-mem-mmio", "memfd", "MMIO，memfd，旁边还有一个设备",
               ("--device", "virtio-mem-pci,id=n,size=128M,requested-size=128M"))
    busy_tests(t)
    backend_tests(t, vmvdpa.acquire(t, "vdpa-blk0"))


def manual_guide() -> None:
    vmtest.guide("看着 guest 的内存变多变少",
                 "./build/vmm --mode linux --mem 1G --monitor /tmp/mon "
                 "--device virtio-mem-pci,id=m,size=4G --append memhp_default_state=online_movable "
                 "--initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
                 "    guest 里：while sleep 1; do free -m | sed -n 2p; done\n"
                 "    另一个终端：python3 tests/monitor_client.py /tmp/mon 'virtio-mem m 2048' "
                 "'info virtio-mem'\n"
                 "    然后：python3 tests/monitor_client.py /tmp/mon 'virtio-mem m 0'",
                 "total 先多 2048，再回到原来的值")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
