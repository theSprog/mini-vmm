#!/usr/bin/env python3
"""virtio_fault.py — 让一个 virtio 设备在规范允许的范围内尽量难伺候，同时在 guest 里对它做日常的
管理操作，看驱动会不会出错。用法见 --help。

一格（cell）是一次管理操作加一组注入设置。许多格在同一个 guest 里依次执行；一格让内核崩溃
或卡死时，从下一格起重新启动。guest 一侧在 guest/，启动和判断内核报告由 tools/guest_run 做。
"""
import argparse
import collections
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable
from dataclasses import dataclass, field

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
RUNNER = os.path.join(ROOT, "tools", "guest_run", "guest_run.py")
sys.path[:0] = [HERE, os.path.dirname(RUNNER)]
import echo  # noqa: E402
import kernel  # noqa: E402
import verdict  # noqa: E402

DESCRIPTION = """\
Make a virtio device slow, out of order and noisy within the VirtIO spec while
the guest unbinds, unplugs, suspends and re-probes it. A cell is one operation
with one set of faults. It passes when the kernel printed no report, no data was
wrong, and the device works again once the faults stop."""

EPILOG = """\
CELLS:
  random   every operation with every profile below, once per --seed
  points   'rebind' and 'suspend' once for each register access the driver makes
           during them, a loop only for its first and last rounds: that access
           takes 20 ms and, once DRIVER_OK is set, comes with a notification
           (do=irq), a configuration change (do=config) or all completions held
           back so far (do=release)
  wrong    one used ring entry breaks the spec: a length beyond the buffer, an id
           beyond the queue, or the same buffer twice. The driver may give up;
           this shows how it notices, so a failed cell is not a driver bug

EXIT STATUS:
  0 every cell passed; 1 some cell failed; 2 bad usage or the tool failed.

RESULTS:
  --results DIR/summary.txt has one line per cell. DIR/bootN/ is what
  guest_run.py leaves for each boot; to repeat one cell, give --only ID with the
  other options unchanged.

EXAMPLE:
  tools/virtio_fault/virtio_fault.py blk --kernel guest-kernel-debug
  tools/virtio_fault/virtio_fault.py blk --only rebind.all.s1"""

PROFILES = {
    "slow":    "delay=20000",
    "reorder": "delay=3000,reorder=on",
    "batch":   "batch=8,delay=20000,reorder=on",
    "irq":     "irq-delay=5000,irq-extra=30",
    "config":  "config=30",
    "all":     "delay=3000,reorder=on,irq-delay=2000,irq-extra=20,config=10",
}
POINT_ACTIONS = ("irq", "config", "release")
# probe、拆除、挂起和恢复都在这两个操作里
POINT_OPS = ("rebind", "suspend")
LOOP_ENDS = 8               # 头尾加起来比一个设备的队列数多，逐个设置队列的循环才会整个留下
# 停这么久，别的 vCPU 上的线程、软中断和工作队列都有机会跑进来
POINT_FAULT = "seed=1,batch=1000,delay=50000,at=%d,do=%s,stall=20000"

OPS = ("none", "rebind", "transport_rebind", "replug", "suspend", "hibernate", "cpus",
       "fail_alloc", "fail_restore")
# 它依赖其余要用的那些选项
FAIL_CONFIG = "FAULT_INJECTION_STACKTRACE_FILTER"
# 没有挂起回调的驱动，挂起之后设备就不能用了，内核的设计如此
OPS_WITHOUT_PM = ("none", "rebind", "transport_rebind", "replug", "cpus", "fail_alloc")


@dataclass
class Kind:
    """一类设备。args 是命令行上怎样加它，{dir} 是放后端文件的目录。"""
    args: tuple
    script: str = "blk"         # guest/ 里提供负载和检查的那个 .sh
    ops: tuple = OPS
    dut: str = "dut"            # 设备的 id=
    unordered: bool = True      # 规范允许乱序完成，faults.c 只对这样的队列乱序
    # 同步点后缀 -> 这时执行的 monitor 命令
    steps: dict = field(default_factory=dict)
    start: Callable | None = None     # start(dir)：host 一侧要先准备的
    build: Callable | None = None     # build(kernel, dir)：为这个内核编译的模块和程序，放进 dir
    append: str = ""            # guest 内核命令行
    mib: int = 768


def make_tap(_):
    subprocess.run("ip link set lo up && ip tuntap add dev vftap mode tap multi_queue && "
                   "ip addr add 10.77.0.1/24 dev vftap && ip link set vftap up",
                   shell=True, check=True)
    echo.serve_tcp("10.77.0.1", 5000)


def make_share(directory):
    os.mkdir(os.path.join(directory, "share"))


def build_kv(kernel_path, directory):
    config = kernel.locate(kernel_path).config
    if not config:
        raise RuntimeError("building a module needs a kernel build directory")
    subprocess.run([os.path.join(ROOT, "tools", "guest", "kv", "build.sh"),
                    os.path.dirname(config), directory], check=True)


def memory_steps(command, start, other):
    return {"": [command % other], ".off": [command % start],
            ".change": [command % other], ".back": [command % start]}


ECHO_PORT = "id=echo,bus=dut.0,nr=1,name=echo,chardev=port"
DRIVE = ("--drive", "id=disk,file={dir}/disk.img")
# 休眠时气球里的页也算在用，镜像里要再装一份，所以内存多给些，气球小一些
BALLOON_MIB = 1280
SILENT_SECONDS = 90         # 比 run.sh 判断一步卡死的时间长

KINDS = {
    "blk": Kind(DRIVE + ("--device", "virtio-blk-pci,drive=disk,id=dut")),
    "scsi": Kind(DRIVE + ("--device", "virtio-scsi-pci,id=dut,max-target=3",
                          "--device", "scsi-hd,drive=disk,bus=dut.0")),
    "pmem": Kind(DRIVE + ("--device", "virtio-pmem-pci,drive=disk,id=dut")),
    "net": Kind(("--netdev", "tap,id=net,ifname=vftap,queues=4",
                 "--device", "virtio-net-pci,netdev=net,id=dut"),
                "net", OPS + ("channels", "updown", "settings"), start=make_tap),
    "console": Kind(("--chardev", "socket,id=port,path={dir}/port,server=on,wait=off",
                     "--device", "virtio-serial-pci,id=dut,max_ports=3",
                     "--device", "virtserialport," + ECHO_PORT,
                     "--chardev", "socket,id=log,path={dir}/log,server=on,wait=off",
                     "--device", "virtconsole,bus=dut.0,nr=0,chardev=log"),
                    "console", OPS + ("port_replug",), unordered=False,
                    steps={".unplug": ["device_del echo"],
                           ".plug": ["device_add virtserialport," + ECHO_PORT]},
                    # 内核日志同时写进这个设备的 hvc0，挂起时也不停。最后一个才是 /dev/console
                    append="console=hvc0 console=ttyS0 no_console_suspend",
                    start=lambda d: echo.follow_unix(os.path.join(d, "port"))),
    "vsock": Kind(("--vsock-path", "{dir}/vsock"), "vsock", dut="grunvsock", unordered=False,
                  start=lambda d: echo.serve_unix(os.path.join(d, "vsock_5000"))),
    "kv": Kind(("--device", "virtio-kv-pci,id=dut"), "kv", build=build_kv),
    # 驱动没有挂起回调；解绑它等于抽掉别的设备正在用的 IOMMU，新的内核不再允许
    "iommu": Kind(DRIVE + ("--device", "ahci,drive=disk", "--device", "virtio-iommu-pci,id=dut"),
                  "iommu", ("none", "cpus")),
    "rng": Kind(("--device", "virtio-rng-pci,id=dut"), "rng"),
    "fs": Kind(("--device", "virtio-fs-pci,shared-dir={dir}/share,tag=dut,id=dut"),
               "fs", OPS_WITHOUT_PM, start=make_share),
    "9p": Kind(("--device", "virtio-9p-pci,shared-dir={dir}/share,tag=dut,id=dut"),
               "fs", OPS_WITHOUT_PM, start=make_share),
    "balloon": Kind(("--device", "virtio-balloon-pci,free-page-reporting=on,id=dut"),
                    "memory", unordered=False,
                    steps=memory_steps("balloon %d", BALLOON_MIB, BALLOON_MIB - 16),
                    mib=BALLOON_MIB),
    # 还有内存插着的时候驱动不支持解绑
    "mem": Kind(("--device", "virtio-mem-pci,size=256M,id=dut"), "memory", ("none", "cpus"),
                unordered=False, steps=memory_steps("virtio-mem dut %d", 0, 128)),
}


@dataclass
class Cell:
    id: str
    op: str
    fault: str
    result: str = ""                    # ok | not ok ... | crash
    reports: list = field(default_factory=list)

    @property
    def good(self):
        return self.result == "ok" and not self.reports


def random_cells(kind, seeds):
    cells = []
    for op in kind.ops:
        for name, fault in PROFILES.items():
            if not kind.unordered:
                fault = fault.replace(",reorder=on", "")
                if name == "reorder":
                    continue
            # 失败的是 guest 里的第几次分配，和完成的时机无关。一格要重复几百遍，用不推迟的那组
            if op.startswith("fail_") and name != "config":
                continue
            cells += [Cell("%s.%s.s%d" % (op, name, s), op, "seed=%d,%s" % (s, fault))
                      for s in seeds]
    return cells


def point_cell(op, action, n):
    return Cell("point.%s.%s.%s" % (op, action, n), op, POINT_FAULT % (int(n), action))


def wrong_cells():
    return [Cell("wrong." + what, "none", "wrong=" + what) for what in ("len", "id", "repeat")]


class Bench:
    def __init__(self, args, kind):
        self.args = args
        self.kind = kind
        self.boots = 0
        self.programs = os.path.join(args.results, "programs")
        # 磁盘放在结果目录里，不占 /tmp；从 /tmp 里的短路径访问，因为 unix socket 的路径有
        # 长度上限，结果目录可能太深
        self.tmp = tempfile.mkdtemp(prefix="vfault-")
        self.data = os.path.join(self.tmp, "data")
        os.symlink(tempfile.mkdtemp(prefix="data-", dir=args.results), self.data)

    def prepare(self):
        shutil.copytree(os.path.join(HERE, "guest"), self.programs)
        shutil.copy(os.path.join(ROOT, "tools", "guest", "ethchan.c"), self.programs)
        for name in os.listdir(self.programs):
            if name.endswith(".c"):
                src = os.path.join(self.programs, name)
                subprocess.run(["cc", "-O1", "-static", "-pthread", "-o", src[:-2], src],
                               check=True)
        if self.kind.build:
            self.kind.build(self.args.kernel, self.programs)
        with open(os.path.join(self.data, "disk.img"), "wb") as f:
            f.truncate(64 << 20)
        if self.kind.start:
            self.kind.start(self.data)

    def close(self):
        shutil.rmtree(os.path.realpath(self.data))
        shutil.rmtree(self.tmp)

    def boot(self, cells):
        """启动一次，执行 cells，填好走到了的那些的结果。返回这次的输出目录。"""
        self.boots += 1
        out = os.path.join(self.args.results, "boot%d" % self.boots)
        with open(os.path.join(self.programs, "plan"), "w") as f:
            f.writelines("%s %s\n" % (c.id, c.op) for c in cells)
        events = os.path.join(self.args.results, "events%d" % self.boots)
        with open(events, "w") as f:
            for c in cells:
                fault = "virtio-fault " + self.kind.dut
                setting = c.fault
                if self.args.device_log:
                    setting += ",log=" + os.path.join(self.args.results, c.id + ".faults")
                steps = {"": ["%s %s" % (fault, setting)],
                         ".off": ["info virtio-fault", fault + " off"]}
                for suffix, commands in self.kind.steps.items():
                    steps[suffix] = steps.get(suffix, []) + commands
                f.writelines("%s%s %s\n" % (c.id, suffix, command)
                             for suffix, commands in steps.items() for command in commands)
        command = [sys.executable, RUNNER, "--kernel", self.args.kernel, "--programs",
                   self.programs, "--results", out, "--events", events,
                   "--mem", "%dM" % self.kind.mib, "--smp", str(self.args.smp), "--timeout", "86400",
                   "--append", " ".join(("kasan_multi_shot", self.kind.append, self.args.append))]
        command += [self.device(a) for a in self.kind.args]
        with open(os.path.join(self.args.results, "boot%d.log" % self.boots), "w") as log:
            command += ["--", "./run.sh", self.kind.script, "plan", self.args.transport,
                        str(self.args.fail_nth or "")]
            runner = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log)
            status = self.supervise(runner, os.path.join(out, "console.log"))
        if not os.path.exists(os.path.join(out, "console.log")):
            raise RuntimeError("guest_run.py failed, see %s" % log.name)
        self.collect(cells, out, status)
        return out

    def device(self, arg):
        arg = arg.format(dir=self.data).replace("-pci,", "-%s," % self.args.transport)
        return arg + ",packed=on" if self.args.packed and "id=dut" in arg.split(",") else arg

    @staticmethod
    def supervise(runner, console):
        """等 runner 结束。run.sh 每做一步都往内核日志写一行，很久没有新的一行时停掉 guest：run.sh
        自己发现不了整个内核不动了，或者内核一直在打印报告。"""
        steps, since = 0, time.monotonic()
        try:
            while True:
                try:
                    return runner.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    pass
                seen = read(os.path.dirname(console), "console.log").count("virtio-fault: ") \
                    if os.path.exists(console) else 0
                if seen != steps:
                    steps, since = seen, time.monotonic()
                elif time.monotonic() - since > SILENT_SECONDS:
                    break
        finally:
            runner.terminate()
        runner.wait()
        return "no progress in %d s" % SILENT_SECONDS

    def collect(self, cells, out, status):
        by_id = {c.id: c for c in cells}
        console = read(out, "console.log")
        for m in re.finditer(r"virtio-fault: (ok|not ok) (\S+)(.*)", console):
            by_id[m[2]].result = m[1] if m[1] == "ok" else m[1] + m[3]
        # 控制台日志按 run.sh 打的标记切开，每段里的内核报告属于那一格
        parts = re.split(r"virtio-fault: cell (\S+) .*", console)
        for name, text in zip(parts[1::2], parts[2::2]):
            by_id[name].reports = verdict.find_reports(text)
            if not by_id[name].result:
                by_id[name].result = "the guest stopped (guest_run.py: %s)" % status
        if len(parts) == 1:
            raise RuntimeError("no cell was started, see %s" % out)

    def run(self, cells):
        """跑完全部。run.sh 半路停下时（崩溃、卡死、内核已经损坏）从下一格重新启动。"""
        todo = list(cells)
        while todo:
            out = self.boot(todo)
            for c in [c for c in todo if c.result]:
                self.report(c, out)
            todo = [c for c in todo if not c.result]

    def report(self, cell, out):
        result = cell.result
        if result == "ok" and cell.reports:
            result = "not ok, the device works but the kernel printed a report"
        # 坏掉的内核会把一处错误报告几百遍，只有函数里的偏移不同
        times = collections.Counter(re.sub(r"\+0x[0-9a-f]+/0x[0-9a-f]+", "", r)
                                    for r in cell.reports)
        reports = ["%s (%d times)" % t if t[1] > 1 else t[0] for t in times.items()]
        line = "%-24s %s" % (cell.id, result)
        with open(os.path.join(self.args.results, "summary.txt"), "a") as f:
            f.write(line + "\n")
            f.writelines("    %s\n" % r for r in reports)
        if not cell.good:
            print("FAIL %s\n     fault: %s\n     see:   %s" % (line, cell.fault, out))
            for r in reports[:5]:
                print("     kernel: " + r)
        sys.stdout.flush()


def read(out, name):
    with open(os.path.join(out, name), errors="replace") as f:
        return f.read().replace("\r", "")


def points_of(bench, op):
    """操作 op 里值得停一停的寄存器访问，是它们的序号。归还内存一类的循环会把同样几个寄存器访问
    几百遍，每一圈都停没有意义：前一次和这一次访问的寄存器都相同的算同一处，只留头尾各几圈。"""
    log = os.path.join(bench.args.results, "measure.%s.faults" % op)
    cell = Cell("measure." + op, op, "seed=1,log=" + log)
    out = bench.boot([cell])
    if not cell.good:
        raise RuntimeError("the operation fails without any fault, see %s: %s %s"
                           % (out, cell.result, cell.reports))
    places, previous = {}, None
    with open(log) as f:
        for number, register in re.findall(r" access (\d+) (\S+ offset \S+)", f.read()):
            places.setdefault((previous, register), []).append(int(number))
            previous = register
    return sorted(n for turns in places.values() for n in {*turns[:LOOP_ENDS], *turns[-LOOP_ENDS:]})


def parse_args(argv):
    p = argparse.ArgumentParser(description=DESCRIPTION, epilog=EPILOG,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("kind", choices=sorted(KINDS), help="which device")
    p.add_argument("--kernel", metavar="PATH", default=os.path.join(ROOT, "guest-kernel-debug"),
                   help="kernel build directory, best with tools/debug-kernel.config "
                        "(default: guest-kernel-debug/)")
    p.add_argument("--transport", choices=("pci", "mmio"), default="pci")
    p.add_argument("--packed", action="store_true", help="use packed virtqueues")
    p.add_argument("--cells", choices=("random", "points", "both", "wrong"), default="both")
    p.add_argument("--ops", help="only these operations, separated by commas")
    p.add_argument("--seeds", type=int, default=1, metavar="N",
                   help="run every random cell with seeds 1..N (default: %(default)s)")
    p.add_argument("--only", metavar="ID", action="append", help="only this cell, may be repeated")
    p.add_argument("--results", metavar="DIR", help="default: a new one under build/virtio-fault/")
    p.add_argument("--device-log", action="store_true",
                   help="write DIR/ID.faults: every register access, completion and injected "
                        "step of the device in cell ID")
    p.add_argument("--fail-nth", type=int, metavar="N",
                   help="in fail_* cells only fail the Nth allocation and let the kernel print "
                        "its stack; the guest log says which N came before a failure")
    p.add_argument("--smp", type=int, default=4, help="vCPUs (default: %(default)s)")
    p.add_argument("--append", default="", help="extra kernel command line")
    return p.parse_args(argv)


def make_results(path, kind):
    if path:
        os.makedirs(path)
        return os.path.abspath(path)
    base = os.path.join(ROOT, "build", "virtio-fault")
    os.makedirs(base, exist_ok=True)
    return tempfile.mkdtemp(prefix=kind + "-", dir=base)


def can_fail_allocations(path):
    config = kernel.locate(path).config
    if not config:
        return False
    with open(config) as f:
        return "CONFIG_%s=y\n" % FAIL_CONFIG in f


def choose_cells(args, kind, bench):
    if not can_fail_allocations(args.kernel):
        print("virtio-fault: skipping fail_*, the kernel lacks CONFIG_" + FAIL_CONFIG)
        kind.ops = tuple(o for o in kind.ops if not o.startswith("fail_"))
    if args.transport != "pci":
        # virtio-mmio 的设备拔不下来
        kind.ops = tuple(o for o in kind.ops if o != "replug")
    if args.ops:
        kind.ops = tuple(o for o in args.ops.split(",") if o in kind.ops)
    if args.cells == "wrong":
        return wrong_cells()
    cells = random_cells(kind, range(1, args.seeds + 1)) if args.cells != "points" else []
    if args.only:
        # 注入点的编号里已经写全了，不必先数一遍
        points = [re.fullmatch(r"point\.(\w+)\.(\w+)\.(\d+)", i) for i in args.only]
        cells += [point_cell(*m.groups()) for m in points
                  if m and m[1] in POINT_OPS and m[1] in kind.ops and m[2] in POINT_ACTIONS]
        cells = [c for c in cells if c.id in args.only]
        if len(cells) != len(set(args.only)):
            raise RuntimeError("no such cell; ids are in summary.txt of a full run")
    elif args.cells != "random":
        for op in [op for op in POINT_OPS if op in kind.ops]:
            points = points_of(bench, op)
            cells += [point_cell(op, action, n) for action in POINT_ACTIONS for n in points]
    return cells


def enter_netns(argv):
    """TAP 只有网络的管理员能建。在自己的 namespace 里就是管理员，也碰不到 host 的网络。"""
    os.environ["VIRTIO_FAULT_NETNS"] = "1"
    os.execvp("unshare", ["unshare", "-rn", sys.executable, os.path.abspath(__file__)] + argv)


def main(argv):
    args = parse_args(argv)
    if args.kind == "vsock" and (args.transport != "pci" or args.packed):
        print("virtio-fault: the vsock device is the one guest_run.py uses, on PCI with split "
              "virtqueues", file=sys.stderr)
        return 2
    if args.kind == "net" and "VIRTIO_FAULT_NETNS" not in os.environ:
        enter_netns(argv)
    # 按正常的出错处理退出，guest 才不会留在后台
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(2))
    args.results = make_results(args.results, args.kind)
    kind = KINDS[args.kind]
    bench = Bench(args, kind)
    try:
        bench.prepare()
        cells = choose_cells(args, kind, bench)
        bench.run(cells)
    except (RuntimeError, ValueError, OSError, subprocess.CalledProcessError) as e:
        print("virtio-fault: %s" % e, file=sys.stderr)
        return 2
    finally:
        bench.close()
    bad = sum(not c.good for c in cells)
    print("virtio-fault: %s: %d cells, %d failed, %d boots, results in %s"
          % (args.kind, len(cells), bad, bench.boots, args.results))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
