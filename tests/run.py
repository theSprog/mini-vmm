#!/usr/bin/env python3
"""Run test suites, several at a time, and stop the ones that hang."""

# `make test [suite...]` 的入口。一个 suite 一个脚本，自成一体，也可以单独跑；这里只负责
# 选 suite、排顺序、看住卡死、汇总。没有 suite 清单：e2e/ 和 offline/ 下的每个 .sh 都是一个
# suite，名字就是文件名，说明和属性写在它自己的开头，见 read_suite。

import argparse
import concurrent.futures
import dataclasses
import hashlib
import json
import os
import re
import shutil
import signal
import sys
import tempfile
import threading
import time
from pathlib import Path

import watch
from machine_lock import machine_lock

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
LOGS = ROOT / "build" / "test-logs"
DURATIONS = LOGS / "durations.json"
FAILURES = ROOT / "build" / "test-failures"
VMM = ROOT / "build" / "vmm"
KEEP_FAILURES = 10      # 每个 suite 留下最近几次失败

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
  IRQCHIP=split tests/run.py e2e     every Linux guest on the split irqchip (no other suite starts one)

NOTE
  This script builds nothing: `make test SUITE...` builds what is out of date, then runs it.

  Suites run in parallel, except those that load all CPUs or judge by time; these run
  alone at the end. With one suite its output goes to the terminal, with several there is
  one line per suite. build/test-logs/SUITE.log has the whole output of the last run.

  A run that fails leaves build/test-failures/SUITE/TIME/: this log and the output of each
  failed case. Later runs do not touch it, the last 10 failures of a suite are kept.

  A suite that prints nothing for its limit (see --hang-after) counts as hung. The state of
  its processes and their stacks are saved next to the log, then it is stopped and
  counts as failed.

  Nothing starts when the file system for temporary files (TMPDIR) or the one of build/
  is nearly full: guests would fail in ways that do not look like a full disk.

  Building in the same tree during a run mixes two versions in one result. When build/vmm
  is replaced, the suite that was running counts as failed and the others do not start.

  Runs on the same machine wait for each other: with one e2e suite the lock is shared,
  with several, or with one that judges by time, it is exclusive.

ENVIRONMENT
  VMLINUX, BZIMAGE   guest kernel, default from guest-kernel/ (tools/build_guest_kernel.sh);
                     cases that need one are skipped without it
  FUZZ_TIME          seconds for each target of the fuzz suite, default 300
  IRQCHIP            on or split: the --kernel-irqchip of every Linux guest

EXIT CODE
  0 all suites passed, 1 a suite failed or hung, 2 wrong usage or not enough space
"""


FLAGS = {"alone": ("alone", True), "not in the default set": ("default", False)}


@dataclasses.dataclass(frozen=True)
class Suite:
    path: Path
    desc: str
    e2e: bool
    alone: bool = False     # 不和别的 suite 同时跑：占满所有 CPU，或者按时间判定
    default: bool = True

    @property
    def name(self):
        return self.path.stem


def read_suite(path, e2e):
    """The first lines of a suite describe it:

        #!/usr/bin/env bash
        # tests/e2e/NAME.sh — what it checks
        # suite: alone                      (optional, one of FLAGS)
    """
    lines = path.read_text().split("\n", 3)
    head = re.fullmatch(rf"# tests/{path.parent.name}/{re.escape(path.name)} — (.+)", lines[1])
    if not head:
        sys.exit(f"{path}: the second line must be '# tests/{path.parent.name}/{path.name} — description'")
    flags = {}
    if m := re.match(r"# suite: (.*)", lines[2]):
        if m[1] not in FLAGS:
            sys.exit(f"{path}: unknown flag '{m[1]}', one of: {', '.join(FLAGS)}")
        flags = dict([FLAGS[m[1]]])
    return Suite(path, head[1], e2e, **flags)


SUITES = [read_suite(p, kind == "e2e") for kind in ("offline", "e2e") for p in sorted((TESTS / kind).glob("*.sh"))]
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
    kept = FAILURES / s.name / f"{time.strftime('%Y%m%d-%H%M%S')}-{os.getpid()}"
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
        env = dict(os.environ, TEST_COLOR="1" if live and say.tty else "0", TEST_FAIL_DIR=str(kept))
        rc, hung = watch.run(["bash", str(s.path), "-a"], env, hang_after, str(hang),
                             on_output, note_every=120, on_note=on_note)
    seconds = time.monotonic() - start
    out = ANSI.sub("", text.decode(errors="replace"))
    if hung or rc:
        keep_failure(kept, log, hang)
    if hung:
        return Result("HUNG", seconds, out, f"no output for {hang_after} s, see {kept.relative_to(ROOT)}/hang")
    if rc:
        return Result("FAIL", seconds, out, f"exit code {rc}, see {kept.relative_to(ROOT)}/log")
    return Result("PASS", seconds, out)


def keep_failure(kept, log, hang):
    """Put the log next to the outputs of the failed cases and drop the oldest failures."""
    kept.mkdir(parents=True, exist_ok=True)     # 没有失败用例就退出的 suite 没有建它
    shutil.copy(log, kept / "log")
    if hang.exists():
        shutil.move(hang, kept / "hang")
    for old in sorted(kept.parent.iterdir())[:-KEEP_FAILURES]:
        shutil.rmtree(old, ignore_errors=True)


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


def digest(path):
    """None when there is no such file."""
    try:
        return hashlib.sha256(path.read_bytes()).digest()
    except FileNotFoundError:
        return None


def load_durations():
    try:
        return json.loads(DURATIONS.read_text())
    except (OSError, ValueError):
        return {}


def run_all(suites, jobs, hang_after):
    """The parallel ones first, the longest first, then the others one by one."""
    tested = digest(VMM)
    known = load_durations()
    live = len(suites) == 1
    results = {}

    def one(s):
        if digest(VMM) != tested:
            r = Result("FAIL", note=f"not started: {VMM.name} was replaced during this run")
        else:
            r = run_suite(s, hang_after, live)
            if digest(VMM) != tested:
                r = Result("FAIL", r.seconds, r.text, f"{VMM.name} was replaced while it ran")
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


# 几个 suite 同时跑时最多一起占用多少 MiB，留了余量。加了占用大的 suite 之后重新量：
# 一边跑 e2e，一边看这两个文件系统的剩余空间最低到多少
SPACE = ((tempfile.gettempdir(), 1024), (ROOT / "build", 8192))


def available_gib():
    """一个 suite 的 guest 和它用到的页缓存按 1 GiB 估。内存不够时并行只会换来换出，guest 反而超时"""
    with open("/proc/meminfo") as f:
        kib = next(int(line.split()[1]) for line in f if line.startswith("MemAvailable:"))
    return kib >> 20


def missing_space(places):
    """(directory, needed MiB) pairs; the ones that have less, as text, None if all have enough."""
    short = []
    for path, need in places:
        fs = os.statvfs(path)
        free = fs.f_bavail * fs.f_frsize >> 20
        if free < need:
            short.append(f"{path} has {free} MiB free, the tests need {need} MiB "
                         f"(what takes it: du -xsh {path}/* | sort -h)")
    return "\n".join(short) or None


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
        # 拿到锁才看：之前占着空间的可能是正在跑的另一轮测试
        if short := missing_space(SPACE):
            print(short, file=sys.stderr)
            return 2
        start = time.monotonic()
        results |= run_all(runnable, a.jobs, a.hang_after)
        return summarize(a.suites, results, time.monotonic() - start)


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except KeyboardInterrupt:
        sys.exit(130)
