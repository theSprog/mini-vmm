#!/usr/bin/env python3
"""Run test suites, several at a time, and stop the ones that hang."""

# `make test [suite...]` 的入口。一个 suite 一个脚本，自成一体，也可以单独跑；这里只负责
# 选 suite、排顺序、看住卡死、汇总。suite 的一切属性都在下面的 SUITES 表里，加一个 suite
# 只加一行。

import argparse
import concurrent.futures
import dataclasses
import json
import os
import re
import signal
import sys
import threading
import time
from pathlib import Path

import watch
from machine_lock import machine_lock

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
LOGS = ROOT / "build" / "test-logs"
DURATIONS = LOGS / "durations.json"

ANSI = re.compile(r"\x1b\[[0-9;]*m")
SUMMARY = re.compile(r"^  PASS (\d+)  FAIL (\d+)  SKIP (\d+)$", re.M)
SKIPPED = re.compile(r"^->(.+)\n   SKIP (.*)$", re.M)
FAILED = re.compile(r"^->(.+)\n(?:(?!->).*\n)*?   FAIL (.*)$", re.M)

HELP_EPILOG = """\
EXAMPLE
  tests/run.py                       the default set: everything except fuzz
  tests/run.py unit virtio-blk       only these
  tests/run.py offline               one group: offline, e2e, or all (fuzz included)
  tests/run.py --manual linux-boot   print the manual checks of a suite, run nothing
  IRQCHIP=split tests/run.py e2e     every Linux guest on the split irqchip

NOTE
  This script builds nothing: `make test SUITE...` builds what is out of date, then runs it.

  Suites run in parallel, except those that load all CPUs or judge by time; these run
  alone at the end. With one suite its output goes to the terminal, with several there is
  one line per suite. build/test-logs/SUITE.log always has the whole output.

  A suite that prints nothing for its limit (see --hang-after) counts as hung. The state of
  its processes and their stacks go to build/test-logs/SUITE.hang, then it is stopped and
  counts as failed.

  Runs on the same machine wait for each other: with one e2e suite the lock is shared,
  with several, or with one that judges by time, it is exclusive.

ENVIRONMENT
  VMLINUX, BZIMAGE   guest kernel, default from guest-kernel/ (tools/build_guest_kernel.sh);
                     cases that need one are skipped without it
  FUZZ_TIME          seconds for each target of the fuzz suite, default 300
  IRQCHIP            on or split: the --kernel-irqchip of every Linux guest

EXIT CODE
  0 all suites passed, 1 a suite failed or hung, 2 wrong usage
"""


@dataclasses.dataclass(frozen=True)
class Suite:
    name: str
    desc: str
    script: str = ""        # 缺省是 e2e/<name>.sh
    alone: bool = False     # 不和别的 suite 同时跑：占满所有 CPU，或者按时间判定
    default: bool = True

    @property
    def e2e(self):
        return not self.script

    @property
    def path(self):
        return TESTS / (self.script or f"e2e/{self.name}.sh")


# e2e suite 以 MILESTONES.md 里的里程碑 ID 命名
SUITES = [
    Suite("unit", "C 单元测试：内存模型、IO 总线、固件表字段、事件循环、网络后端（ASan+UBSan）", script="offline/unit.sh"),
    Suite("negctl", "negative control：接口层和源码层（tests/mutate.py）的每个 mutant 都必须让单元测试变红", script="offline/negctl.sh", alone=True),
    Suite("tables", "ACPI 表交给 iasl 反汇编（外部 oracle）", script="offline/boot_tables.sh"),
    Suite("gshell", "e2e 驱动脚本 guest_shell.py 自测（假 guest）", script="offline/guest_shell.sh"),
    Suite("milestones", "MILESTONES.md 依赖关系与层级表一致", script="offline/milestones.sh"),
    Suite("kbump", "换内核时核对文档引用的 tools/kernel_bump.py 自测（假内核树）", script="offline/kernel_bump.sh"),
    Suite("runner", "测试入口自测：卡死的 suite 被停下并留下现场，不误报；机器锁；汇总", script="offline/runner.sh"),
    Suite("fuzz", "内核加载器与 virtqueue 的 libFuzzer 跑批（按时间计费）", script="offline/fuzz.sh", default=False),
    Suite("kvm-basics", "实模式、长模式页表、错误路径诊断"),
    Suite("linux-boot", "8250 UART、vmlinux/bzImage 直启、initramfs shell"),
    Suite("smp", "SMP：多 vCPU 启动、CPUID 拓扑、停机"),
    Suite("legacy-devices", "传统设备探测、PIO trace 结构、退出路径"),
    Suite("guest-memory", "3GiB 以上 RAM：memslot 拆分、E820、MMIO hole"),
    Suite("event-loop", "epoll I/O 线程：线程布局、串口输入、stdin EOF 与不可 poll"),
    Suite("exit-stats", "按 exit_reason、按设备的 exit 计数，KVM 二进制统计"),
    Suite("pci-bus", "conf1 配置空间、BAR 探测与路由、PCI0 窗口、INTx 路由"),
    Suite("emu-net", "--netdev tap 后端的命令行约束"),
    Suite("emu-blk", "--drive 磁盘后端，AHCI 控制器的探测与端口枚举"),
    Suite("pci-msi", "AHCI 的 MSI：PCI-MSI、运行中回退 INTx、非法消息的诊断"),
    Suite("gdbstub", "真实 gdb 调试 guest 内核：断点、单步、寄存器与内存、整机暂停"),
    Suite("system-reset", "整机复位：连续 reboot、sysrq-b 时 AP 全部重新上线，设备回到上电值，--no-reboot"),
    Suite("monitor", "unix socket 上的 HMP 风格命令：状态、vCPU、寄存器、实时 exit 统计、quit，错误输入不影响 guest"),
    Suite("split-irqchip", "split irqchip：用户态 PIC/IOAPIC/PIT、level EOI 退出、XT-PIC、PIT 补发策略与内核态对照", alone=True),
    Suite("acpi-events", "ACPI 固定电源按钮：monitor 按键 → SCI → KEY_POWER，W1C 后 SCI 只触发一次，logind 经 S5 关机"),
    Suite("pvpanic", "pvpanic：DSDT 描述的 QEMU0001 被驱动绑定，guest panic 时 VMM 以退出码 3 退出，对照组走复位路径"),
    Suite("edu-dev", "edu 教学设备：Arch guest 里编译自己的驱动，DMA 与 INTx/MSI 闭环，加载卸载 100 次资源配平（无镜像时 SKIP）"),
    Suite("pci-msix", "MSI-X：edu 的 4 个向量各自计数，单项屏蔽、Function Mask 与 PBA 补发在真实 guest 驱动里可观察（无镜像时 SKIP）"),
    Suite("virtio-pci", "virtio-pci 与 virtio-rng：Linux 经 MSI-X 或 INTx 读 /dev/hwrng，裸 payload 扮演犯错的驱动，ASan/UBSan 构建的 VMM 上跑 guest 侧 fuzz"),
    Suite("virtio-blk", "virtio-blk：多队列各自中断，读写、fstrim、write zeroes 由 host 核对镜像，后端出错后恢复，从 /dev/vda 启动，整机复位"),
    Suite("virtio-net", "virtio-net：协商、双向 ping 和 TCP（GSO、校验和）、接收过滤、改 MAC、环满暂停恢复、关 rx-gro-hw、整机复位"),
    Suite("virtio-net-mq", "virtio-net 多队列：协商 MQ、绑定 CPU 的流回到同号接收队列、多条流分到各队列、改对数与设备复位时 TAP 队列挂上摘下、queues=1 设备不变"),
    Suite("ioeventfd-irqfd", "ioeventfd 与 irqfd：virtio 队列通知不进用户态、MSI-X 经 GSI 路由注入，改目标 CPU 时路由跟上，与关闭快路的对照组比较 exit"),
    Suite("mem-backend", "guest RAM 承载内存：memfd 与 hugetlb memfd 由 host 进程共享、大页占用等于 RAM、大页不够时启动报错、预分配、锁定与 RLIMIT_MEMLOCK"),
    Suite("vhost-vdpa", "vhost-vdpa 后端的 virtio-net/blk：feature 与配置取自 vDPA 设备、数据环回与读写校验、kick 与中断不经用户态、重启后重新协商"),
    Suite("vhost-net", "vhost-net 后端的 virtio-net：feature 与用户态后端相同、每对队列一个内核线程、收发不唤醒 I/O 线程、控制命令改 TAP、收包时复位、MMIO transport"),
    Suite("vhost-vsock", "收发队列交给 host 内核的 virtio-vsock：同样的 guest 命令、host 一侧换成 AF_VSOCK、传输不唤醒 I/O 线程、SEQPACKET 边界、CID 冲突、连着时复位后对端看到断开、MMIO transport"),
    Suite("vhost-user-blk", "另一个进程提供的 virtio-blk：自己的后端、qemu-storage-daemon、QEMU 交叉对照，数据路径不经过 VMM，带着在途请求重启，后端崩溃时指名报错"),
    Suite("virtio-fs", "virtiofsd 导出的 host 目录：创建、删除、重命名、权限、链接、mmap 在 guest 和 host 两侧一致，重启后重新挂载，virtiofsd 崩溃时指名报错"),
    Suite("virtio-fs-server", "VMM 自己执行 guest 的文件请求：同一组文件操作不经 virtiofsd 也两侧一致，碰不到共享目录之外的东西，卸载或重启后不留下打开的 host 文件"),
    Suite("virtio-9p", "9P2000.L 共享目录：与 virtio-fs 相同的一组文件操作两侧一致，多个实例各自导出，碰不到共享目录之外的东西，卸载或重启后不留下打开的 host 文件"),
    Suite("virtio-scsi", "SCSI 控制器：多个 target 和 LUN 与命令行一致，读写由 host 核对，出错时 guest 收到 sense，复位后报告 unit attention，PCI 与 MMIO，从 /dev/sda 启动"),
    Suite("virtio-pmem", "持久内存：-o dax 下一次 store 直接到 host 的文件，virtio-blk 作对照，fsync 等 host 落盘并报告失败，别的设备对它做 DMA，PCI 与 MMIO，从 /dev/pmem0 启动"),
    Suite("virtio-balloon", "内存气球：monitor 降低目标后 guest 内存变小、host 的 RSS 下降，恢复后 guest 重新用满；guest 现报的统计；空闲页上报；guest 内存耗尽时放不放气；匿名内存与 memfd，PCI 与 MMIO，整机复位"),
    Suite("virtio-mem", "内存热插拔：monitor 改目标后 guest 的 MemTotal 恰好跟着变，拔出的内存 host 收回；腾不出时只拔一部分；VMM 自己、vhost-user、vhost、vDPA 四种后端在插上、拔出、再插上之后都读写正确；匿名内存与 memfd，PCI 与 MMIO，整机复位"),
    Suite("virtio-vsock", "AF_VSOCK：guest 与 host 互相发起连接、双向传输，一个连接停住不影响别的，几百个连接、进程被杀、连着时复位之后不剩连接和 fd，PCI 与 MMIO"),
    Suite("virtio-mmio", "virtio-blk/net/rng 挂到 MMIO transport：经 DSDT 或内核命令行发现、读写校验、电平与边沿中断、ioeventfd、split irqchip、重启"),
    Suite("virtqueue-packed", "packed=on 的 virtio-blk/net/rng 在 PCI 和 MMIO 上协商 packed ring：读写校验、环绕、split irqchip、重启后重新协商、网卡双向传输"),
    Suite("virtio-console", "virtio-serial 上的 virtconsole 和命名端口：hvc0 控制台与终端尺寸、unix socket 双向传输和断开、monitor 热插拔、Arch 的 getty 与 udev 链接"),
    Suite("iothread-mq", "多个 I/O 线程：每个队列的读写出自分给它的线程（按线程统计的字节数），多个 CPU 同时写两块盘，共享目录、SCSI、持久内存整个搬到别的线程；都忙时整机复位、插拔内存、改变网卡队列对数"),
    Suite("arch-distro", "Arch Linux：systemd running、本地仓库 pacman、reboot/poweroff 后文件系统干净（无镜像时 SKIP）"),
]
BY_NAME = {s.name: s for s in SUITES}
GROUPS = {
    "all": SUITES,
    "offline": [s for s in SUITES if not s.e2e],
    "e2e": [s for s in SUITES if s.e2e],
}


class Result:
    def __init__(self, status, seconds=0.0, text="", note=""):
        self.status, self.seconds, self.text, self.note = status, seconds, text, note

    @property
    def ok(self):
        return self.status in ("PASS", "SKIP")


class Printer:
    """Whole lines from several threads, in colour on a terminal."""

    COLORS = {"PASS": 32, "FAIL": 31, "HUNG": 31, "SKIP": 33}

    def __init__(self):
        self.lock = threading.Lock()
        self.tty = sys.stdout.isatty()

    def __call__(self, text=""):
        with self.lock:
            print(text, flush=True)

    def status(self, word):
        return f"\x1b[{self.COLORS[word]}m{word}\x1b[0m" if self.tty else word


say = Printer()


def kvm_usable():
    return os.access("/dev/kvm", os.R_OK | os.W_OK)


def run_suite(s, hang_after, live):
    """Run one suite; live: its output goes to the terminal as well."""
    log = LOGS / f"{s.name}.log"
    hang = LOGS / f"{s.name}.hang"
    hang.unlink(missing_ok=True)
    text = bytearray()

    with open(log, "wb") as f:
        def on_output(data):
            text.extend(data)
            f.write(data)
            f.flush()
            if live:
                sys.stdout.buffer.write(data)
                sys.stdout.flush()

        def on_note(seconds):
            say(f"  {s.name}: no output for {seconds:.0f} s, last line: {last_line(text)}")

        start = time.monotonic()
        env = dict(os.environ, TEST_COLOR="1" if live and say.tty else "0")
        rc, hung = watch.run(["bash", str(s.path), "-a"], env, hang_after, str(hang),
                             on_output, note_every=120, on_note=on_note)
    seconds = time.monotonic() - start
    out = ANSI.sub("", text.decode(errors="replace"))
    if hung:
        return Result("HUNG", seconds, out, f"no output for {hang_after} s, see {hang.relative_to(ROOT)}")
    if rc:
        return Result("FAIL", seconds, out, f"exit code {rc}, see {log.relative_to(ROOT)}")
    return Result("PASS", seconds, out)


def last_line(text):
    lines = ANSI.sub("", bytes(text[-2000:]).decode(errors="replace")).strip().splitlines()
    return lines[-1].strip()[:120] if lines else "(none)"


def report_line(s, r):
    m = SUMMARY.findall(r.text)
    cases = "{} passed, {} failed, {} skipped".format(*m[-1]) if m else ""
    line = f"  {s.name:<17} {say.status(r.status)}  {r.seconds:4.0f}s  {cases}"
    if r.note:
        line += f"  {r.note}"
    if not r.ok:
        line += "".join(f"\n      {name.strip()}: {why}" for name, why in FAILED.findall(r.text))
    return line


def load_durations():
    try:
        return json.loads(DURATIONS.read_text())
    except (OSError, ValueError):
        return {}


def run_all(suites, jobs, hang_after):
    """The parallel ones first, the longest first, then the others one by one."""
    known = load_durations()
    live = len(suites) == 1
    results = {}

    def one(s):
        r = run_suite(s, hang_after, live)
        results[s.name] = r
        if not live:
            say(report_line(s, r))

    together = sorted((s for s in suites if not s.alone), key=lambda s: -known.get(s.name, 60))
    pool = concurrent.futures.ThreadPoolExecutor(jobs)
    try:
        for f in [pool.submit(one, s) for s in together]:
            f.result()
    finally:
        pool.shutdown(cancel_futures=True)
    for s in suites:
        if s.alone:
            one(s)
    known.update({n: round(r.seconds, 1) for n, r in results.items() if r.status == "PASS"})
    DURATIONS.write_text(json.dumps(known, indent=1, sort_keys=True) + "\n")
    return results


def summarize(suites, results, seconds):
    say()
    for s in suites:
        for name, why in SKIPPED.findall(results[s.name].text):
            say(f"  skipped in {s.name}: {name.strip()}: {why}")
    bad = [s for s in suites if not results[s.name].ok]
    for s in bad:
        say(report_line(s, results[s.name]))
    passed = sum(r.status == "PASS" for r in results.values())
    skipped = sum(r.status == "SKIP" for r in results.values())
    say(f"{len(suites)} suites in {seconds:.0f} s: {passed} passed, {len(bad)} failed, {skipped} skipped")
    return 1 if bad else 0


def list_suites():
    for s in SUITES:
        flags = "".join(f" [{w}]" for w, on in (("alone", s.alone), ("not in the default set", not s.default)) if on)
        print(f"  {s.name:<17} {s.desc}{flags}")


def available_gib():
    """一个 suite 的 guest 和它用到的页缓存按 1 GiB 估。内存不够时并行只会换来换出，guest 反而超时"""
    with open("/proc/meminfo") as f:
        kib = next(int(line.split()[1]) for line in f if line.startswith("MemAvailable:"))
    return kib >> 20


def parse_args(argv):
    p = argparse.ArgumentParser(prog="tests/run.py", description=__doc__, epilog=HELP_EPILOG,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("suites", nargs="*", metavar="SUITE",
                   help="suite or group (all, offline, e2e); default: all but fuzz")
    p.add_argument("-j", "--jobs", type=int, metavar="N",
                   help="suites at the same time, default 4, fewer with few CPUs or little free memory")
    p.add_argument("--hang-after", type=int, default=450, metavar="SEC",
                   help="stop a suite after so many seconds without output, default %(default)s")
    p.add_argument("-l", "--list", action="store_true", help="list the suites")
    p.add_argument("-m", "--manual", action="store_true",
                   help="print the manual checks of the given suites instead of running them")
    # Makefile 用它认出 `make test X` 里哪些 goal 是 suite 名
    p.add_argument("--names", action="store_true", help=argparse.SUPPRESS)
    a = p.parse_args(argv)
    unknown = [n for n in a.suites if n not in BY_NAME and n not in GROUPS]
    if unknown:
        p.error(f"no such suite: {' '.join(unknown)} (tests/run.py --list shows them)")
    chosen = {s for n in a.suites for s in GROUPS.get(n, [BY_NAME.get(n)])}
    a.suites = [s for s in SUITES if (s in chosen if a.suites else s.default)]
    if a.jobs is None:
        a.jobs = max(1, min(4, (os.cpu_count() or 1) // 2, available_gib()))
    if a.jobs < 1:
        p.error("--jobs must be at least 1")
    return a


def main(argv):
    a = parse_args(argv)
    if a.names:
        print(*GROUPS, *BY_NAME)
        return 0
    if a.list:
        list_suites()
        return 0
    if a.manual:
        return max(os.waitstatus_to_exitcode(os.system(f"bash '{s.path}' -m")) for s in a.suites)

    # 被终止时也要经过 watch.run 的清理，否则 guest 会留下来
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    LOGS.mkdir(parents=True, exist_ok=True)
    runnable = a.suites
    results = {}
    if not kvm_usable():
        runnable = [s for s in a.suites if not s.e2e]
        results = {s.name: Result("SKIP") for s in a.suites if s.e2e}
        if results:
            say(f"/dev/kvm is not usable (module loaded? in group kvm?), skipped: {' '.join(results)}")
    exclusive = any(s.alone for s in runnable) or sum(s.e2e for s in runnable) > 1
    with machine_lock("exclusive" if exclusive else "shared"):
        start = time.monotonic()
        results |= run_all(runnable, a.jobs, a.hang_after)
        return summarize(a.suites, results, time.monotonic() - start)


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except KeyboardInterrupt:
        sys.exit(130)
