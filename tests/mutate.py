#!/usr/bin/env python3
"""Source-level mutation runner for the C unit tests and the e2e suites.

Each mutant in tests/mutants/<set>.py replaces one exact piece of source text
with a deliberately wrong version. For every mutant this script makes a
scratch copy of the build inputs and applies the replacement. A unit mutant
builds the listed unit tests with the Makefile's own rules and runs them (a
test ending in .py is a Python unit test and is just run); it
is CAUGHT when at least one exits non-zero with an assertion FAIL line. An
e2e mutant builds build/vmm and runs one tests/e2e/<suite>.sh; it is CAUGHT
when the case that the mutant names reports FAIL.
"""

# 为什么要有它：tests/unit/*_mutants.c 的接口层 mutant 只能整份替换对外
# 函数，而 MSI 这类逻辑的错误点在 static 函数或一条条件表达式里，只能改
# 源码文字。按文字（不是行号）定位，源码变了让 old 不再唯一出现时报
# STALE，suite 失败，不会悄悄变成“没跑”。
#
# e2e mutant 用来留住只有整机运行才看得到的错误（例如整机复位漏恢复 AP
# 的状态），它们每个最多要跑一整个 suite、启动多次 guest，所以只在点名运行
# （写出 set 或 mutant 名）或带 --e2e 时才跑；不带时仍检查 old 文字是否
# STALE，让 negctl 在源码改动后照样发现清单过期。e2e 的 suite 按顺序一个
# 一个跑，不并行：suite 里的 guest 有超时，几个 --smp 4 的 guest 抢 CPU 时
# 超时会被当成 FAIL，mutant 就成了“被抓住”，结论不可信。
#
# e2e mutant 在点名的用例失败之后就停（tests/lib.sh 的 STOP_ON_FAIL）：这时
# 已经判定为 CAUGHT，后面的用例改变不了结论，而坏掉的 guest 往往让它们一个个
# 等到超时。先失败的是别的用例时要接着跑：几个用例共用一次启动的 suite 里，第一个
# 用例通常也检查退出码和超时，后面任何一步卡住都会先红在它上面。
#
# e2e mutant 要写明该由哪个用例抓住它（case）。一个 suite 有几十个用例，每个都启动 guest，
# 只看“有用例失败”的话，一次与变异无关的偶发失败，或者变异顺带弄坏的另一个机制，都会算成
# 抓到，而真正检查那条契约的用例可能根本挡不住它。
#
# 判据和 tests/offline/negctl.sh 一致：退出非零且输出里有断言的 FAIL 行。
# 只看退出码不够，编译错、桩函数缺失、sanitizer 崩溃都会非零，但那不说明
# 断言有能力区分对错。先在没打补丁的副本上跑一遍同一批测试（baseline），
# baseline 不绿时所有 mutant 都会“被抓住”，结论没有意义，直接报错退出。

import argparse
import concurrent.futures
import os
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass, field
from enum import IntEnum
from pathlib import Path
from typing import NoReturn

import watch
from machine_lock import machine_lock


class Exit(IntEnum):
    OK = 0
    FAIL = 1
    USAGE = 2


ROOT = Path(__file__).resolve().parent.parent
SETS_DIR = ROOT / "tests" / "mutants"
# 单元测试的构建只读这些路径
COPY_PATHS = ["Makefile", "include", "src", "tests/unit", "tools/guest_run", "tests/guest_run"]
# 单元测试的对象文件所在的目录
OBJ_DIRS = ["build/asan", "build/tsan", "build/tests"]
# e2e suite 还要 tests/ 下的公共脚本和 tools/ 里的 initramfs 构建脚本
E2E_COPY_PATHS = ["Makefile", "include", "src", "tests", "tools"]
# suite 用 build/ 下的 initramfs，复制过去免得每个副本都重新打包
E2E_COPY_FILES = ["build/initramfs.cpio.gz"]
# 单测的三种失败行：tests/unit/harness.h 的 "  FAIL <用例>" 后面缩进一行
# "file.c:N: msg"；boot_tables_test 自带的 CHECK 打一行 "FAIL [表] file.c:N: msg"；
# Python 的 unittest 打 "FAIL: 用例 (类)"
FAIL_LINE = re.compile(r"^(?:  FAIL |FAIL \[|FAIL: )", re.M)
SITE_LINE = re.compile(r"^(?:\s+|FAIL \[[^]]*\] )(\S+\.c:\d+): (.*)$", re.M)
# tests/lib.sh 的 summary() 打印的汇总行和失败用例列表
SUMMARY_LINE = re.compile(r"^  PASS (\d+)  FAIL (\d+)  SKIP (\d+)$", re.M)
# e2e suite 多少秒没有输出算卡死，要长于 suite 里任何一步自己的时限
SUITE_SILENCE = 450
# gcc 的子进程或 gcc 自己被杀掉时，gcc 和 make 打印的话。SIGTERM 和 SIGKILL 不会是编译器自己
# 出的错，多半是内存不够时有人在清理，和 mutant 的内容没有关系
KILLED = re.compile(r"\b(?:Killed|Terminated)\b(?: signal terminated program .*)?$", re.M)
FAILED_CASE = re.compile(r"^  - (.+)$", re.M)
ANSI = re.compile(r"\x1b\[[0-9;]*m")

HELP_EPILOG = """\
EXAMPLE
  tests/mutate.py                          run every mutant of every set
  tests/mutate.py pci-msi                  run one set
  tests/mutate.py pci-msi/ahci-no-msi-cap  run one mutant
  tests/mutate.py --list                   list sets, mutants and what each breaks
  tests/mutate.py --stale                  only check that every mutant's old text
                                           still matches the source (seconds, no build)
  tests/mutate.py system-reset             run one set, e2e mutants included
  tests/mutate.py --e2e                    run every mutant, e2e ones included
  tests/mutate.py --repeat 40 usernet-udp  look for tests that depend on luck
  tests/mutate.py --keep pci-msi/ahci-no-msi-cap
                                           keep the scratch tree to inspect the patch

NOTE
  Progress goes to stderr, one line per finished mutant. Stdout gets one
  tab-separated line per mutant at the end, in set order:
    <STATUS>\\t<set>/<name>\\t<breaks>\\t<detail>
  STATUS is CAUGHT, ESCAPED (all listed tests passed), STALE (the old text
  is not found exactly once in the source, or the suite does not contain the
  case the mutant names), BUILD-FAIL (the mutant does not compile), NOT-RUN
  (the build was killed, most likely for lack of memory, which says nothing
  about the mutant: run it again), BAD-RED (a test failed without an assertion
  FAIL line, or an e2e suite exited non-zero without its PASS/FAIL/SKIP
  summary) or WRONG-CASE (cases of an e2e suite failed, but not the one the
  mutant names).
  With --repeat N every test runs N times, as many at a time as half of the
  free memory allows, on half as many CPUs, so that threads lose the CPU at
  odd moments. CAUGHT then needs one
  test that fails in all N runs; LUCKY means that a mutant was caught in some
  runs only, and a test of the unpatched tree that fails in some runs stops
  the script. Either way the test depends on timing: make it wait for the
  event itself instead of raising N until it passes.
  Only CAUGHT counts as success; any other status makes the exit code 1.
  With --stale only STALE lines are printed and nothing is built or run; the
  exit code is 1 when any mutant is STALE. Run it after editing source that
  mutants quote, so an out-of-date set shows up before a full negctl run.
  A mutant with `suite` is an e2e mutant and has `case`, a part of the name of
  the case that must catch it, as it is written in the suite. After WRONG-CASE
  either the other cases failed for reasons of their own (run the mutant again),
  or `case` names the wrong one, or the case that checks the contract does not
  notice when it is broken: compare the case with `breaks` before editing.
  E2e mutants run only when their
  set or name is given on the command line, or with --e2e; otherwise only
  their old text is checked, and a STALE one is still reported and fails.
  Fewer than JOBS builds and tests run at a time when half of the free memory
  is not enough for all of them.
  A baseline of the unpatched tree runs first: every listed unit test must
  pass, and every e2e suite must report FAIL 0 and SKIP 0 (a skipped case
  would let a mutant escape untested); otherwise the script stops with
  exit code 1.
  E2e suites run one at a time and need /dev/kvm, the guest kernel (VMLINUX
  and BZIMAGE, defaulting to the ones in guest-kernel/; ARCH_IMAGE defaults
  to arch-image/) and whatever else
  the suite needs, such as gdb for gdbstub. A caught mutant stops when the
  case it names has failed; to see every case it breaks, run with --keep and
  start the suite in the scratch tree by hand. An escaped mutant takes a whole
  suite run.
  Scratch trees live under $TMPDIR, or build/tmp when TMPDIR is unset, and
  are removed unless --keep is given.
  The working tree is copied as is, so uncommitted changes are included.
  Requires make and the C toolchain used by `make test unit`; --repeat
  also requires taskset.
"""


@dataclass
class Mutant:
    set: str
    name: str
    breaks: str
    file: str
    old: str
    new: str
    tests: list[str] = field(default_factory=list)  # 单元测试
    suite: str = ""                                 # 或者一个 e2e suite
    case: str = ""                                  # 和其中该抓住它的用例，写名字的一部分

    @property
    def id(self) -> str:
        return f"{self.set}/{self.name}"

    @property
    def e2e(self) -> bool:
        return bool(self.suite)


@dataclass
class Result:
    status: str
    detail: str


def scratch_parent() -> str:
    """临时目录的父目录：设了 TMPDIR 用它，否则用 build/tmp。
    这里放的是每个 mutant 一份源码副本和它的构建产物，加起来上 GiB，常见的 tmpfs /tmp 装不下，
    写满时连别的程序都跟着失败；build/ 已被 git 忽略，和构建产物在同一块盘上。"""
    env = os.environ.get("TMPDIR")
    if env:
        return env
    path = ROOT / "build" / "tmp"
    path.mkdir(parents=True, exist_ok=True)
    return str(path)


def die(msg: str, code: Exit = Exit.FAIL) -> NoReturn:
    print(f"mutate.py: {msg}", file=sys.stderr)
    sys.exit(code)


def load_sets() -> dict[str, list[Mutant]]:
    sets: dict[str, list[Mutant]] = {}
    for path in sorted(SETS_DIR.glob("*.py")):
        name = path.stem
        entries = runpy.run_path(str(path)).get("MUTANTS")
        if not isinstance(entries, list):
            die(f"{path}: MUTANTS must be a list")
        seen: set[str] = set()
        for e in entries:
            try:
                m = Mutant(set=name, **e)
            except TypeError as err:
                die(f"{path}: bad mutant entry {e.get('name', '?')}: {err}")
            if m.name in seen:
                die(f"{path}: duplicate mutant name {m.name}")
            if bool(m.tests) == bool(m.suite):
                die(f"{path}: mutant {m.name} needs exactly one of tests= "
                    f"(unit tests) or suite= (an e2e suite)")
            if m.suite and not (ROOT / "tests" / "e2e" / f"{m.suite}.sh").is_file():
                die(f"{path}: mutant {m.name}: no suite tests/e2e/{m.suite}.sh")
            if bool(m.case) != bool(m.suite):
                die(f"{path}: mutant {m.name}: case= names the case of suite= that catches it, "
                    f"give both or neither")
            seen.add(m.name)
            sets.setdefault(name, []).append(m)
    return sets


def select(sets: dict[str, list[Mutant]], wanted: list[str]) -> list[Mutant]:
    if not wanted:
        return [m for ms in sets.values() for m in ms]
    out: list[Mutant] = []
    for w in wanted:
        if w in sets:
            out += sets[w]
            continue
        hit = [m for ms in sets.values() for m in ms if m.id == w]
        if not hit:
            die(f"unknown set or mutant: {w} (see --list)", Exit.USAGE)
        out += hit
    # 同一个 mutant 写了两次只跑一次
    return list({m.id: m for m in out}.values())


def make_tree(scratch: Path, label: str, e2e: bool = False) -> Path:
    tree = scratch / label
    for rel in E2E_COPY_PATHS if e2e else COPY_PATHS:
        src = ROOT / rel
        dst = tree / rel
        if src.is_dir():
            shutil.copytree(src, dst)
        else:
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
    for rel in E2E_COPY_FILES if e2e else []:
        if (ROOT / rel).is_file():
            (tree / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / rel, tree / rel)
    return tree


class Baseline:
    """A tree without a mutation in which every unit test is built.

    单元测试的 mutant 用它的硬链接副本，只删掉依赖被改文件的对象文件，所以通常只重编一个
    文件再链接。副本里的文件和这里是同一个 inode，要改的文件必须先断开链接。
    """

    def __init__(self, tree: Path) -> None:
        self.tree = tree
        # 源文件或头文件 → 依赖它的对象文件，路径都相对于 tree
        self.objects: dict[str, list[Path]] = {}

    def index_objects(self) -> None:
        for d in OBJ_DIRS:
            for dep in (self.tree / d).rglob("*.d"):
                obj = dep.with_suffix(".o").relative_to(self.tree)
                for src in set(dep.read_text().replace(":", " ").split()):
                    self.objects.setdefault(src, []).append(obj)

    def clone(self, tree: Path, m: Mutant) -> None:
        subprocess.run(["cp", "-al", self.tree, tree], check=True)
        # 目标文件存在时链接器可能就地改写
        for f in [*self.objects.get(m.file, []), *(Path("build/tests", t) for t in m.tests)]:
            (tree / f).unlink(missing_ok=True)


def suite_text(tree: Path, suite: str) -> str:
    """The script of a suite with the files it sources: a case can stand in either."""
    script = tree / "tests" / "e2e" / f"{suite}.sh"
    text = script.read_text()
    shared = re.findall(r'^source "\$ROOT/(tests/[\w./-]+)"', text, re.M)
    return "\n".join([text, *((tree / f).read_text() for f in shared)])


def stale_reason(m: Mutant, tree: Path) -> str:
    """Why m no longer fits the source in tree, "" when it does."""
    path = tree / m.file
    if not path.is_file():
        return f"{m.file} does not exist"
    count = path.read_text().count(m.old)
    if count != 1:
        return f"old text found {count} times in {m.file}"
    # 用例改名之后才跑整个 suite 去发现它，要等上几分钟
    if m.suite and m.case not in suite_text(tree, m.suite):
        return f"no case '{m.case}' in {m.suite}"
    return ""


def apply(m: Mutant, tree: Path) -> Result | None:
    """Apply the replacement in tree; return a STALE result if it cannot."""
    if reason := stale_reason(m, tree):
        return Result("STALE", reason)
    path = tree / m.file
    text = path.read_text()
    mode = path.stat().st_mode
    path.unlink()       # 可能是硬链接
    path.write_text(text.replace(m.old, m.new))
    path.chmod(mode)    # 脚本没有执行权限时每个用例都会红，看不出是哪一处改动造成的
    return None


def anchor_only(m: Mutant) -> Result | None:
    """STALE result if m does not fit the working tree, else None."""
    reason = stale_reason(m, ROOT)
    return Result("STALE", reason) if reason else None


def e2e_env() -> dict[str, str]:
    # 副本里没有 guest-kernel/ 和 arch-image/，suite 的默认值找不到内核和
    # 发行版镜像，这里按同样的规则指到工作区里的产物
    env = dict(os.environ)
    kdir = ROOT / "guest-kernel"
    for var, rel in (("VMLINUX", "vmlinux"),
                     ("BZIMAGE", "arch/x86/boot/bzImage")):
        if not env.get(var) and (kdir / rel).is_file():
            env[var] = str(kdir / rel)
    if not env.get("ARCH_IMAGE") and (ROOT / "arch-image").is_dir():
        env["ARCH_IMAGE"] = str(ROOT / "arch-image")
    if not env.get("GUEST_RUN_DEBUG_KERNEL") and (ROOT / "guest-kernel-debug").is_dir():
        env["GUEST_RUN_DEBUG_KERNEL"] = str(ROOT / "guest-kernel-debug")
    return env


def build_failure(what: str, rc: int, out: str) -> Result:
    if rc < 0 or (line := KILLED.search(out)):
        return Result("NOT-RUN", f"{what}: the build was killed: "
                                 + (f"signal {-rc}" if rc < 0 else line.group()))
    return Result("BUILD-FAIL", f"{what}: {first_lines(out, 3)}")


def build_vmm(tree: Path) -> tuple[int, str]:
    # e2e suite 除了 build/vmm 还会启动别的程序和裸 payload，和 make test 一样把它们都建出来
    b = subprocess.run(["make", "-s", "all"], cwd=tree, capture_output=True, text=True)
    return b.returncode, b.stdout + b.stderr


def run_suite(tree: Path, suite: str, stop_on_fail: str = "") -> tuple[int, str]:
    """Run a suite, to the end or until a case with stop_on_fail in its name fails."""
    # guest 串口上可能出现任意字节（例如复位瞬间截断的转义序列），按
    # UTF-8 严格解码会让整个 mutate.py 抛异常退出
    out = bytearray()
    report = tree / "hang.txt"
    rc, hung = watch.run(["bash", str(tree / "tests" / "e2e" / f"{suite}.sh")],
                         e2e_env() | {"STOP_ON_FAIL": stop_on_fail},
                         SUITE_SILENCE, str(report), out.extend, cwd=tree)
    text = ANSI.sub("", out.decode(errors="replace"))
    if hung:
        # 去掉汇总行：卡死之后的 FAIL 不是断言判出来的，不能算抓到
        return 1, SUMMARY_LINE.sub("", text) + f"\nsuite hung\n{report.read_text()}"
    return rc, text


def is_script(test: str) -> bool:
    """tests= 里以 .py 结尾的是相对仓库根目录的 Python 单元测试，不用构建。"""
    return test.endswith(".py")


def build_tests(tree: Path, tests: list[str], jobs: int) -> tuple[int, str]:
    tests = [t for t in tests if not is_script(t)]
    if not tests:
        return 0, ""
    b = subprocess.run(["make", "-s", f"-j{jobs}", *(f"build/tests/{t}" for t in tests)],
                       cwd=tree, capture_output=True, text=True)
    return b.returncode, b.stdout + b.stderr


class Slots:
    """How many builds and tests go on at a time, and on which CPUs the tests run."""

    # 一个测试或一次编译最多用多少内存，按多数情况估计。同时跑的按可用内存的一半除出来：
    # 内存用完时，被杀掉的可能是机器上不相干的程序
    EACH_MIB = 256

    def __init__(self, jobs: int, repeat: int) -> None:
        fit = available_mib() // 2 // self.EACH_MIB
        self.prefix: list[str] = []
        self.count = max(1, min(jobs, fit))
        if self.count < jobs:
            print(f"mutate.py: {self.count} jobs instead of {jobs}: not enough free memory",
                  file=sys.stderr)
        if repeat > 1:
            cpus = sorted(os.sched_getaffinity(0))
            self.count = max(4, min(2 * len(cpus), fit))
            # 每个 CPU 上两个测试：线程随时会被换下去，靠时序碰运气的测试才露得出来。至少两个
            # CPU，否则两个线程真正同时跑的情形就没有了
            self.prefix = ["taskset", "-c", ",".join(map(str, cpus[:self.count // 2]))]
        self.lock = threading.Semaphore(self.count)


def available_mib() -> int:
    for line in Path("/proc/meminfo").read_text().splitlines():
        if line.startswith("MemAvailable:"):
            return int(line.split()[1]) // 1024
    return 0


def run_test(tree: Path, test: str, prefix: list[str]) -> tuple[int, str]:
    """Run a test that is built already, return its exit code and output."""
    env = dict(os.environ)
    env.setdefault("ASAN_OPTIONS", "detect_leaks=1:print_stacktrace=1")
    env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1")
    # 改过的源文件旁边不能用旧的 __pycache__
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    # 测试自己会发现卡死并记成失败。这个时限只在变异让那个机制也失效时起作用，否则一个
    # 停不下来的进程会让整轮测试等下去；没有 FAIL 行，结果是 BAD-RED，不会算作抓到
    command = ([sys.executable, str(tree / test)] if is_script(test)
               else [str(tree / "build" / "tests" / test)])
    # 出错的断言把读到的内容也打印出来，它可以是任意字节
    r = subprocess.run([*prefix, "timeout", "-s", "KILL", "180", *command], cwd=tree,
                       capture_output=True, text=True, errors="replace", env=env)
    return r.returncode, r.stdout + r.stderr


def run_repeatedly(tree: Path, test: str, repeat: int, slots: Slots) -> list[tuple[int, str]]:
    """Run a built test repeat times at once, as far as slots allow."""
    def one(_: int) -> tuple[int, str]:
        with slots.lock:
            return run_test(tree, test, slots.prefix)

    with concurrent.futures.ThreadPoolExecutor(repeat) as pool:
        return list(pool.map(one, range(repeat)))


def first_lines(text: str, n: int) -> str:
    lines = [l.strip() for l in text.strip().splitlines() if l.strip()]
    return " | ".join(lines[:n])


def run_e2e_mutant(m: Mutant, scratch: Path, suite_lock: threading.Lock,
                   slots: Slots) -> Result:
    tree = make_tree(scratch, m.id.replace("/", "__"), e2e=True)
    stale = apply(m, tree)
    if stale:
        return stale
    with slots.lock:
        rc, out = build_vmm(tree)
    if rc:
        return build_failure("build/vmm", rc, out)
    with suite_lock:
        rc, out = run_suite(tree, m.suite, stop_on_fail=m.case)
    summ = SUMMARY_LINE.findall(out)
    if not summ:
        if rc == 0:
            return Result("ESCAPED", f"{m.suite} exited 0 without a summary")
        return Result("BAD-RED", f"{m.suite}: exit {rc} without a summary, "
                      f"{first_lines(out[-2000:], 2)}")
    _, n_fail, _ = (int(x) for x in summ[-1])
    if rc and n_fail:
        cases = FAILED_CASE.findall(out[out.rfind("  PASS "):])
        for case in cases:
            if m.case in case:
                return Result("CAUGHT", f"{m.suite}: {case}")
        return Result("WRONG-CASE", f"{m.suite}: expected '{m.case}', failed: "
                      + " | ".join(cases))
    if rc:
        return Result("BAD-RED", f"{m.suite}: exit {rc} with FAIL 0")
    return Result("ESCAPED", f"every case of {m.suite} passed")


def run_mutant(m: Mutant, scratch: Path, base: Baseline, keep: bool, repeat: int,
               slots: Slots) -> Result:
    tree = scratch / m.id.replace("/", "__")
    base.clone(tree, m)
    try:
        return judge_mutant(m, tree, repeat, slots)
    finally:
        # 全部留到最后的话，每个副本里的可执行文件加起来有几 GiB
        if not keep:
            shutil.rmtree(tree, ignore_errors=True)


def judge_mutant(m: Mutant, tree: Path, repeat: int, slots: Slots) -> Result:
    stale = apply(m, tree)
    if stale:
        return stale

    caught: list[str] = []
    lucky: list[str] = []
    bad: list[str] = []
    for t in m.tests:
        with slots.lock:
            rc, out = build_tests(tree, [t], 1)
        if rc:
            return build_failure(t, rc, out)
        runs = run_repeatedly(tree, t, repeat, slots)
        red = [out for rc, out in runs if rc and FAIL_LINE.search(out)]
        if red:
            sites = [f"{f} {msg}" for f, msg in SITE_LINE.findall(red[0])]
            what = (f"{t}: {len(FAIL_LINE.findall(red[0]))} failed"
                    + (f" (first: {sites[0]})" if sites else ""))
            if len(red) == len(runs):
                caught.append(what)
            else:
                lucky.append(f"in {len(red)} of {len(runs)} runs {what}")
        else:
            bad += [f"{t}: exit {rc}, {first_lines(out, 2)}" for rc, out in runs if rc][:1]
    if caught:
        return Result("CAUGHT", "; ".join(caught))
    if lucky:
        return Result("LUCKY", "; ".join(lucky))
    if bad:
        return Result("BAD-RED", "; ".join(bad))
    return Result("ESCAPED", "all of " + ", ".join(m.tests) + " passed")


def baseline(tests: list[str], suites: list[str], scratch: Path, jobs: int, repeat: int,
             slots: Slots) -> Baseline:
    base = Baseline(scratch / "baseline")
    if tests:
        tree = make_tree(scratch, base.tree.name)
        names = sorted(set(tests))
        rc, out = build_tests(tree, names, min(jobs, slots.count))
        if rc:
            die(f"baseline does not build:\n{first_lines(out, 10)}")
        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            results = list(pool.map(lambda t: run_repeatedly(tree, t, repeat, slots), names))
        for t, runs in zip(names, results):
            if red := [(rc, out) for rc, out in runs if rc]:
                rc, out = red[0]
                die(f"baseline {t} is not green (exit {rc} in {len(red)} of {len(runs)} runs); "
                    f"fix it before judging mutants:\n{first_lines(out, 10)}")
        base.index_objects()
    if suites:
        tree = make_tree(scratch, "baseline-e2e", e2e=True)
        rc, out = build_vmm(tree)
        if rc:
            die(f"baseline build/vmm failed:\n{first_lines(out, 10)}")
        for s in sorted(set(suites)):
            rc, out = run_suite(tree, s)
            summ = SUMMARY_LINE.findall(out)
            if rc or not summ or summ[-1][1:] != ("0", "0"):
                got = "PASS %s  FAIL %s  SKIP %s" % summ[-1] if summ else "no summary"
                die(f"baseline suite {s} is not green (exit {rc}, {got}); "
                    f"every case must pass, none may SKIP, before judging "
                    f"mutants:\n{first_lines(out[-3000:], 12)}")
    return base


def main() -> Exit:
    ap = argparse.ArgumentParser(
        description=__doc__,
        epilog=HELP_EPILOG,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("targets", nargs="*", metavar="SET[/MUTANT]",
                    help="sets or single mutants to run (default: all)")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--list", action="store_true",
                      help="list mutants as <set>/<name>\\t<tests>\\t<breaks> and exit")
    mode.add_argument("--stale", action="store_true",
                      help="only report mutants that no longer fit the source, and exit")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 1,
                    help="mutants built in parallel, fewer when memory is short (default: "
                         "CPU count)")
    ap.add_argument("--keep", action="store_true",
                    help="keep the scratch trees and print their location")
    ap.add_argument("--e2e", action="store_true",
                    help="also run e2e mutants when no target is named")
    ap.add_argument("--repeat", type=int, default=1, metavar="N",
                    help="run each unit test N times at once and report mutants that only some "
                         "runs catch; does not run e2e mutants (default: 1)")
    args = ap.parse_args()
    if args.jobs < 1:
        die("--jobs must be at least 1", Exit.USAGE)
    if args.repeat < 1:
        die("--repeat must be at least 1", Exit.USAGE)
    if args.repeat > 1 and args.e2e:
        die("--repeat is for unit mutants, it does not go with --e2e", Exit.USAGE)

    sets = load_sets()
    if not sets:
        die(f"no mutant sets in {SETS_DIR}")
    mutants = select(sets, args.targets)

    if args.list:
        for m in mutants:
            what = f"e2e:{m.suite}" if m.e2e else ",".join(m.tests)
            print(f"{m.id}\t{what}\t{m.breaks}")
        return Exit.OK

    if args.stale:
        n_stale = 0
        for m in mutants:
            if r := anchor_only(m):
                n_stale += 1
                print(f"{r.status}\t{m.id}\t{m.breaks}\t{r.detail}")
        sys.stdout.flush()
        print(f"{n_stale}/{len(mutants)} mutants stale", file=sys.stderr)
        return Exit.FAIL if n_stale else Exit.OK

    with machine_lock("shared"):
        return run_mutants(args, mutants)


def run_mutants(args: argparse.Namespace, mutants: list[Mutant]) -> Exit:
    # 没点名又没带 --e2e 时 e2e mutant 只查 old 文字，过期的照样报 STALE
    run_e2e = args.e2e or (bool(args.targets) and args.repeat == 1)
    unrun = [m for m in mutants if m.e2e and not run_e2e]
    stale = {m.id: r for m in unrun if (r := anchor_only(m))}
    unrun_ids = {m.id for m in unrun}
    # 输出里留下要跑的和过期的，按清单顺序
    mutants = [m for m in mutants if m.id not in unrun_ids or m.id in stale]
    to_run = [m for m in mutants if m.id not in stale]
    scratch = Path(tempfile.mkdtemp(prefix="mini-vmm-mutate-", dir=scratch_parent()))
    suite_lock = threading.Lock()
    slots = Slots(args.jobs, args.repeat)
    try:
        base = baseline([t for m in to_run for t in m.tests],
                        [m.suite for m in to_run if m.e2e], scratch, args.jobs, args.repeat, slots)
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            futures = {m.id: pool.submit(run_e2e_mutant, m, scratch, suite_lock, slots)
                       if m.e2e else pool.submit(run_mutant, m, scratch, base, args.keep,
                                                       args.repeat, slots)
                       for m in to_run}
            # 进度按完成次序写到 stderr。只在最后输出的话，卡住的一轮和正常
            # 运行的一轮从外面看没有区别
            names = {f: i for i, f in futures.items()}
            for n, f in enumerate(concurrent.futures.as_completed(names), 1):
                print(f"[{time.strftime('%H:%M:%S')}] {n}/{len(names)} {names[f]}: "
                      f"{'ERROR' if f.exception() else f.result().status}",
                      file=sys.stderr, flush=True)
            # 按清单顺序输出，结果稳定，方便和 --list 对照
            results = [stale[m.id] if m.id in stale else futures[m.id].result()
                       for m in mutants]
    finally:
        if args.keep:
            print(f"scratch trees kept in {scratch}", file=sys.stderr)
        else:
            shutil.rmtree(scratch, ignore_errors=True)

    for m, r in zip(mutants, results):
        print(f"{r.status}\t{m.id}\t{m.breaks}\t{r.detail}")
    n_bad = sum(r.status != "CAUGHT" for r in results)
    sys.stdout.flush()
    note = ""
    if len(unrun) > len(stale):
        note = (f"; {len(unrun) - len(stale)} e2e mutants not run, "
                f"old text checked (name their set or pass --e2e, without --repeat, to run them)")
    print(f"{len(results) - n_bad}/{len(results)} caught{note}", file=sys.stderr)
    return Exit.FAIL if n_bad else Exit.OK


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        die("interrupted")
