"""tests/vmtest.py — e2e suite 的公共部分：用例、guest、进程、namespace 和清理

一个 suite 是 tests/e2e/NAME.py，形状是：

    def auto_tests(t):
        g = t.vmm("main", "--device", "virtio-rng-pci")
        with t.case("guest 看得到设备") as c:
            c.eq("rng", g.out("cat /sys/class/misc/hw_random/rng_current"), "virtio_rng.0")
        with t.case("正常关机") as c:
            c.eq("exit code", g.poweroff(), 0)

    if __name__ == "__main__":
        vmtest.suite_main(auto_tests, manual_guide)

命令经第二个串口交给 guest 里的 tools/guest/testagent.c，所以 stdout、stderr、退出码是分开的，内核
日志在 g.console，VMM 自己的日志在 g.log，三者不会混在一起，也没有回显。命令默认必须返回 0，否则
这个用例当场失败；c.eq 这类检查失败之后接着往下走。

会让 guest 复位的步骤放在 with g.reboot(): 里，出来时新的一次启动已经能执行命令。g.monitor("info pci") 执行
VMM 的 monitor 命令。c.refuses("错误信息", "--device", ...) 检查一条该被拒绝的命令行。t.arch 启动完整的
发行版，其余和 t.vmm 一样。

guest、对端、namespace 都由 t 建立，suite 结束时（包括失败、被中断）自动收走，启动的命令立即返回，
几台 guest 因此自然是同时启动的。凡是等待都是在等一件具体的事，时限只兜住它永远不来的情况；guest 在
这期间退出了会立刻报出来，不会等到时限。

打印的格式是 tests/run.py 和 tests/mutate.py 认得的那一种，和 tests/lib.sh 一致。
"""

from __future__ import annotations

import codecs
import contextlib
import fcntl
import os
import re
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from dataclasses import dataclass
from pathlib import Path
from typing import BinaryIO, Callable, Iterable, Iterator

import monitor_client

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent

BOOT_TIMEOUT = 90.0     # 从启动 VMM 到 agent 就绪
RUN_TIMEOUT = 60.0      # guest 里的一条命令


class Failed(Exception):
    """This case cannot go on."""


def host(*argv: object, stdin: str | None = None) -> bytes:
    """What a short command on the host prints."""
    data = None if stdin is None else stdin.encode()
    done = subprocess.run([str(a) for a in argv], input=data, capture_output=True)
    if done.returncode:
        raise Failed(f"exit code {done.returncode}: {shlex.join(map(str, argv))}: "
                     f"{done.stderr.decode(errors='replace')}")
    return done.stdout


def machine_lock(name: str) -> BinaryIO:
    """Hold an exclusive lock across worktrees until the returned file is closed."""
    root = Path(os.environ.get("TMPDIR") or "/tmp")
    path = root / f"mini-vmm-{os.getuid()}.{name}.lock"
    lock = os.fdopen(os.open(path, os.O_RDWR | os.O_CREAT, 0o600), "r+b")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX)
    except BaseException:
        lock.close()
        raise
    return lock


class Events:
    """What happened in all guests and processes, in order of time."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.lines: list[tuple[float, str, str]] = []
        self.start = time.monotonic()

    def add(self, source: str, text: str) -> None:
        now = time.monotonic() - self.start
        with self.lock:
            self.lines += [(now, source, line) for line in text.splitlines()]

    def text(self, first: int = 0) -> str:
        with self.lock:
            return "\n".join(f"{when:8.3f} {source}: {line}" for when, source, line in self.lines[first:])


class Stream:
    """Text that arrives while the test goes on, one stream of a process or of a command."""

    def __init__(self, events: Events, source: str, cond: threading.Condition) -> None:
        self.events, self.source, self.cond = events, source, cond
        self.text = ""
        self.decoder = codecs.getincrementaldecoder("utf-8")("replace")
        self.closed = False
        self.logged = 0

    def feed(self, data: bytes) -> None:
        with self.cond:
            self.text += self.decoder.decode(data).replace("\r", "")
            end = self.text.rfind("\n") + 1
            self.log(end)
            self.cond.notify_all()

    def close(self) -> None:
        with self.cond:
            self.log(len(self.text))
            self.closed = True
            self.cond.notify_all()

    def log(self, end: int) -> None:
        if end > self.logged:
            self.events.add(self.source, self.text[self.logged:end])
            self.logged = end

    def wait(self, pattern: str, timeout: float = RUN_TIMEOUT) -> re.Match[str]:
        """The first match of a regular expression, at a line start with ^."""
        found = None

        def ready() -> bool:
            nonlocal found
            found = re.search(pattern, self.text, re.M)
            return found is not None or self.closed

        with self.cond:
            self.cond.wait_for(ready, timeout)
        if not found:
            why = "it ended first" if self.closed else f"waited {timeout:g} s"
            raise Failed(f"{self.source}: no match for {pattern!r}: {why}")
        return found


@dataclass(frozen=True)
class Result:
    rc: int
    out: str
    err: str


class Proc:
    """A process on the host. Its output is collected from the start."""

    def __init__(self, t: Suite, name: str, argv: list[str], stdin: int = subprocess.DEVNULL) -> None:
        self.name = name
        self.cond = threading.Condition()
        self.out = Stream(t.events, name, self.cond)
        self.err = Stream(t.events, f"{name} stderr", self.cond)
        t.events.add(name, f"[host] $ {shlex.join(argv)}")
        self.popen = subprocess.Popen(argv, stdin=stdin, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, close_fds=True)
        self.readers = [threading.Thread(target=self._read, args=pair, daemon=True)
                        for pair in ((self.popen.stdout, self.out), (self.popen.stderr, self.err))]
        for r in self.readers:
            r.start()
        t.on_exit(self.kill)

    @staticmethod
    def _read(pipe, stream: Stream) -> None:
        while data := os.read(pipe.fileno(), 65536):
            stream.feed(data)
        stream.close()

    def wait(self, timeout: float = RUN_TIMEOUT) -> int:
        """Exit code, after all output has been collected."""
        try:
            rc = self.popen.wait(timeout)
        except subprocess.TimeoutExpired:
            raise Failed(f"{self.name}: still running after {timeout:g} s") from None
        for r in self.readers:
            r.join(10)      # 它留下的后台进程可能还拿着管道
        return rc

    def kill(self) -> None:
        if self.popen.poll() is None:
            self.popen.kill()
            self.popen.wait()

    def stop(self) -> None:
        """SIGTERM, then wait for the end."""
        self.popen.terminate()
        self.wait()


class Command:
    """A shell command in a guest."""

    def __init__(self, guest: Guest, number: int, text: str) -> None:
        self.guest, self.text = guest, text
        source = f"{guest.name} #{number}"
        self.out = Stream(guest.t.events, source, guest.cond)
        self.err = Stream(guest.t.events, f"{source} stderr", guest.cond)
        self.rc: int | None = None
        self.lost = ""          # 等不到结果了，原因是什么
        self.source = source

    def finish(self, rc: int) -> None:
        self.out.close()
        self.err.close()
        self.guest.t.events.add(self.source, f"rc={rc}")
        with self.guest.cond:
            self.rc = rc
            self.guest.cond.notify_all()

    def wait(self, timeout: float = RUN_TIMEOUT, check: bool = True) -> Result:
        g = self.guest
        with g.cond:
            g.cond.wait_for(lambda: self.rc is not None or self.lost, timeout)
        if self.rc is None:
            raise Failed(f"{g.name}: {self.lost or f'still running after {timeout:g} s'}: $ {self.text}")
        if check and self.rc:
            raise Failed(f"{g.name}: exit code {self.rc}: $ {self.text}")
        return Result(self.rc, self.out.text, self.err.text)


class Guest:
    """A virtual machine whose second serial port is connected to testagent."""

    FRAME = struct.Struct("<cII")
    HELLO = FRAME.pack(b"H", 0, 0)

    def __init__(self, t: Suite, name: str, argv: list[str], sockets: Path,
                 stdin: int = subprocess.DEVNULL) -> None:
        self.t, self.name, self.path = t, name, Path(f"{sockets}.agent")
        self.monitor_path = f"{sockets}.monitor"
        self.proc = Proc(t, name, argv, stdin)
        # stdout 是第一个串口，内核日志在那里；stderr 是 VMM 自己的日志
        self.console, self.log = self.proc.out, self.proc.err
        self.cond = threading.Condition()
        self.commands: dict[int, Command] = {}
        self.ready = False      # agent 问候过
        self.heard = False      # 这次启动里 agent 回答过命令，此后它不会再问候
        self.resetting = False  # 在 reboot() 里，新的 agent 还没有问候
        self.gone = ""          # 不能再执行命令了，原因是什么
        self.sock: socket.socket | None = None
        threading.Thread(target=self._serve, daemon=True).start()

    # ---- 和 agent 的连接，都在自己的线程上
    def _connect(self) -> socket.socket | None:
        # 监听的一方不会告诉别人它准备好了，只能试。它在 guest 执行第一条指令之前就监听，退出时停止
        while self.proc.popen.poll() is None:
            s = socket.socket(socket.AF_UNIX)
            try:
                s.connect(str(self.path))
                return s
            except (FileNotFoundError, ConnectionRefusedError):
                s.close()
                time.sleep(0.01)
        return None

    def _serve(self) -> None:
        s = self._connect()
        if s:
            with self.cond:
                self.sock = s
            try:
                self._receive(s)
            except OSError:
                pass
        try:
            why = f"the VMM exited with code {self.proc.popen.wait(5)}"
        except subprocess.TimeoutExpired:
            why = "the connection to the agent is closed"
        with self.cond:
            self.gone = self.gone or why
            self._lose_commands(why)

    def _lose_commands(self, why: str) -> None:
        for c in self.commands.values():
            if c.rc is None:
                c.lost = c.lost or why
                c.out.close()
                c.err.close()
        self.cond.notify_all()

    def _receive(self, s: socket.socket) -> None:
        buf = b""
        while data := s.recv(65536):
            buf += data
            # 从 agent 的问候开始才是帧。之前可能有别的字节：复位会把正在写的一帧截断，内核探测串口时也
            # 会往里写
            if (self.resetting or not self.ready) and self.HELLO in buf:
                buf = buf[buf.index(self.HELLO):]
            elif not self.ready:
                continue
            while len(buf) >= self.FRAME.size:
                kind, number, length = self.FRAME.unpack_from(buf)
                end = self.FRAME.size + length
                if len(buf) < end:
                    break
                self._frame(kind, self.commands.get(number), buf[self.FRAME.size:end])
                buf = buf[end:]

    def _frame(self, kind: bytes, command: Command | None, data: bytes) -> None:
        if kind == b"H":
            self._greeting()
            return
        self.heard = True
        if command and kind == b"X":
            command.finish(int(data))
        elif command:
            (command.out if kind == b"O" else command.err).feed(data)

    def _greeting(self) -> None:
        with self.cond:
            if self.heard:
                self._lose_commands("the guest was reset")
                if not self.resetting:
                    self.gone = "the guest was reset"
                    return
            self.ready, self.heard, self.resetting = True, False, False
            self.cond.notify_all()
        self.sock.sendall(self.FRAME.pack(b"P", 0, 0))

    # ---- 给 suite 用的
    def wait_boot(self, timeout: float = BOOT_TIMEOUT) -> None:
        """Until the agent answers for the first time."""
        with self.cond:
            self.cond.wait_for(lambda: self.ready or self.gone, timeout)
            if not self.ready:
                raise Failed(f"{self.name}: {self.gone or 'no agent'} during boot")

    def wait_shell(self) -> None:
        """Until the shell on the first serial port shows its prompt: the guest is idle, and what type()
        sends is no longer thrown away by the driver, which clears the FIFO when the port is opened."""
        self.console.wait(r"\[guest [^\]\r\n]*\]# ", timeout=BOOT_TIMEOUT)

    def type(self, text: str) -> None:
        """Send this to the stdin of the VMM, which needs stdin=subprocess.PIPE."""
        self.proc.popen.stdin.write(text.encode())
        self.proc.popen.stdin.flush()

    @contextlib.contextmanager
    def reboot(self, timeout: float = BOOT_TIMEOUT) -> Iterator[None]:
        """The body resets the guest. The end waits until the agent has started again, commands of the
        old boot are lost. A reset outside of this fails all commands from then on."""
        self.run("true")        # 此后再听到问候，就一定是新的 agent
        self.resetting = True
        yield
        with self.cond:
            self.cond.wait_for(lambda: not self.resetting or self.gone, timeout)
            if self.resetting:
                raise Failed(f"{self.name}: {self.gone or 'no agent'} after the reset")

    def start(self, command: str) -> Command:
        """Run a command, do not wait for its end."""
        self.wait_boot()
        with self.cond:
            if self.gone:
                raise Failed(f"{self.name}: {self.gone}: $ {command}")
            number = len(self.commands) + 1
            c = self.commands[number] = Command(self, number, command)
        self.t.events.add(c.source, f"$ {command}")
        data = command.encode()
        try:
            self.sock.sendall(self.FRAME.pack(b"R", number, len(data)) + data)
        except OSError:
            pass                # VMM 退出了，_serve 会说出原因
        return c

    def run(self, command: str, timeout: float = RUN_TIMEOUT, check: bool = True) -> Result:
        return self.start(command).wait(timeout, check)

    def out(self, command: str, timeout: float = RUN_TIMEOUT) -> str:
        """What the command printed, without white space at the ends."""
        return self.run(command, timeout).out.strip()

    def sha_file(self, path: str) -> str:
        """SHA-256 of a guest file, as distinct from a command pipeline's output."""
        return self.out(f"sha256sum < {shlex.quote(path)}").split()[0]

    def monitor(self, command: str, check: bool = True) -> str:
        """Run a command of the VMM's monitor, return the reply. With check it must end with OK,
        without it the line "ERR ..." is part of what is returned."""
        self.wait_boot()
        source = f"{self.name} monitor"
        self.t.events.add(source, f"$ {command}")
        try:
            conn = monitor_client.Conn(self.monitor_path, RUN_TIMEOUT)
            with contextlib.closing(conn):
                body, end = conn.command(command)
        except OSError as e:
            raise Failed(f"{source}: {e}: {command}") from None
        self.t.events.add(source, "\n".join([*body, end or "connection closed"]))
        if check and end != "OK":
            raise Failed(f"{source}: {end or 'connection closed'}: {command}")
        return "\n".join(body if end == "OK" else [*body, end or "connection closed"])

    def wait_exit(self, timeout: float = RUN_TIMEOUT) -> int:
        return self.proc.wait(timeout)

    def poweroff(self, timeout: float = RUN_TIMEOUT) -> int:
        """Power the guest off, return the exit code of the VMM."""
        self.start("poweroff -f")
        return self.wait_exit(timeout)


class Netns:
    """User, network and mount namespaces that end with the suite.

    wrap: the command line that starts something inside, put it before a command. It replaces itself
    with the command, so the process id and the open files are those of the command."""

    def __init__(self, t: Suite) -> None:
        self.t = t
        # 里面的第一个进程等着 stdin 关闭：这边不管怎样结束，它都会退出，内核随即杀掉整个 pid namespace。
        # /proc 仍然是外面的，所以它读到的是自己在外面的编号
        self.holder = subprocess.Popen(
            ["unshare", "-Urnmpf", "--kill-child", "sh", "-c",
             "read -r pid rest < /proc/self/stat; ip link set lo up; echo $pid; exec cat"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        pid = self.holder.stdout.readline().strip()
        if not pid:
            raise Failed("cannot create namespaces")
        t.on_exit(self.close)
        self.wrap = ["nsenter", "-t", pid, "-U", "--preserve-credentials", "-n", "-m"]

    @staticmethod
    def usable() -> bool:
        return subprocess.run(["unshare", "-Urnmpf", "true"], capture_output=True).returncode == 0

    def start(self, name: str, *argv: object) -> Proc:
        return self.t.start(name, *self.wrap, *argv)

    def run(self, *argv: object, timeout: float = RUN_TIMEOUT) -> str:
        """Run a command to its end, return what it printed. Daemons that it leaves behind are in
        the pid namespace as well and end with it."""
        p = self.start("netns", "-p", *argv)
        rc = p.wait(timeout)
        if rc:
            raise Failed(f"exit code {rc}: {shlex.join(map(str, argv))}: {p.err.text.strip()}")
        return p.out.text

    def close(self) -> None:
        self.holder.kill()
        self.holder.wait()


class Case:
    """The checks of one case. They note a failure and go on."""

    def __init__(self, suite: Suite, name: str) -> None:
        self.suite, self.name, self.bad = suite, name, False

    def fail(self, why: str) -> None:
        self.bad = True
        first, *rest = why.splitlines() or [""]
        self.suite.say(f"   {self.suite.color(31, 'FAIL')} {first}", *(f"        {r}" for r in rest))
        self.suite.events.add("case", f"FAIL {why}")

    def true(self, what: str, ok: object) -> None:
        if not ok:
            self.fail(what)

    def eq(self, what: str, got: object, want: object) -> None:
        if got != want:
            self.fail(f"{what}: got {got!r}, want {want!r}")

    def has(self, stream: Stream | str, text: str) -> None:
        if text not in getattr(stream, "text", stream):
            self.fail(f"not in {getattr(stream, 'source', 'the output')}: {text}")

    def lacks(self, stream: Stream | str, text: str) -> None:
        if text in getattr(stream, "text", stream):
            self.fail(f"must not be in {getattr(stream, 'source', 'the output')}: {text}")

    def match(self, stream: Stream | str, pattern: str) -> None:
        if not re.search(pattern, getattr(stream, "text", stream), re.M):
            self.fail(f"no match in {getattr(stream, 'source', 'the output')}: {pattern}")

    def parse_error(self, message: str, *args: object, both_streams: bool = False) -> Stream:
        """Expect an option error before opening KVM, and return stderr for further checks."""
        # 参数检查发生在打开镜像和读内核之前，任意可读文件就够了。
        t = self.suite
        dummy = ROOT / "Makefile"
        p = t.start("vmm", t.paths.vmm, "--mode", "linux", *args, "--initrd", dummy, dummy)
        self.eq("exit code", p.wait(), 1)
        self.has(p.err, message)
        self.lacks(p.err.text + p.out.text if both_streams else p.err, "KVM API")
        return p.err

    def refuses(self, message: str, *args: object) -> None:
        """The VMM does not start with these arguments, exits with 1, says why on stderr and
        prints nothing on stdout."""
        p = self.suite.start("vmm", *self.suite.vmm_argv(args))
        try:
            self.eq("exit code", p.wait(), 1)
            self.eq("stdout", p.out.text, "")
        finally:
            p.kill()
        self.has(p.err, message)


@dataclass(frozen=True)
class Setup:
    """Paths that tests/lib.sh decides on, "" when there is none."""

    vmm: str
    vmlinux: str
    bzimage: str
    initrd: str


class Suite:
    SHOWN = 60      # 失败时打印最近多少行，全部的在文件里

    def __init__(self) -> None:
        self.events = Events()
        self.cleanups: list[Callable[[], None]] = []
        self.passed = self.skipped = 0
        self.failed: list[str] = []
        self.stop_on_fail = os.environ.get("STOP_ON_FAIL", "")
        name = Path(sys.argv[0]).stem
        stamp = f"{time.strftime('%Y%m%d-%H%M%S')}-{os.getpid()}"
        # 取走之后就去掉，否则这个 suite 再启动的测试会写进同一个目录
        self.fail_dir = Path(os.environ.pop("TEST_FAIL_DIR", "") or
                             ROOT / "build" / "test-failures" / name / stamp)
        self.colors = sys.stdout.isatty() or os.environ.get("TEST_COLOR") == "1"
        self.work = Path(tempfile.mkdtemp(prefix=f"{name}."))
        # 有的对端（passt）会换成一个没有特权的用户，也要走得进来
        self.work.chmod(0o711)
        self.on_exit(lambda: shutil.rmtree(self.work, ignore_errors=True))

    # ---- 输出
    def color(self, code: int, text: str) -> str:
        return f"\x1b[{code}m{text}\x1b[0m" if self.colors else text

    def say(self, *lines: str) -> None:
        print(*lines, sep="\n", flush=True)

    def head(self, text: str) -> None:
        self.say("", self.color(1, f"=== {text} ==="))

    # ---- 用例
    @contextlib.contextmanager
    def case(self, name: str) -> Iterator[Case]:
        first = len(self.events.lines)
        self.events.add("case", f"-> {name}")
        self.say(f"{self.color(36, '->')} {name}")
        c = Case(self, name)
        try:
            yield c
        except Failed as e:
            c.fail(str(e))
        except Exception:
            c.fail(traceback.format_exc())
        if not c.bad:
            self.passed += 1
            self.say(f"   {self.color(32, 'PASS')}")
            return
        self.failed.append(name)
        self._report(first)
        # tests/mutate.py 只想知道这个用例会不会失败
        if self.stop_on_fail and self.stop_on_fail in name:
            raise SystemExit(self.summary())

    def _report(self, first: int) -> None:
        lines = self.events.text(first).splitlines()
        self.say(f"   {self.color(33, f'--- last {self.SHOWN} lines of this case ---')}",
                 *(f"   | {line}" for line in lines[-self.SHOWN:]))
        self.fail_dir.mkdir(parents=True, exist_ok=True)
        path = self.fail_dir / f"{len(self.failed):02d}.txt"
        path.write_text(f"case: {self.failed[-1]}\n\n{self.events.text()}\n")
        self.say(f"   {self.color(33, f'everything since the start saved to {path}')}")

    def skip(self, name: str, why: str) -> None:
        self.skipped += 1
        self.say(f"{self.color(36, '->')} {name}", f"   {self.color(33, 'SKIP')} {why}")

    def summary(self) -> int:
        self.head("result")
        self.say(f"  PASS {self.passed}  FAIL {len(self.failed)}  SKIP {self.skipped}")
        if self.failed:
            self.say(self.color(31, "failed cases:"), *(f"  - {name}" for name in self.failed),
                     f"full outputs of failed cases: {self.fail_dir}")
        return 1 if self.failed else 0

    # ---- 资源
    def on_exit(self, action: Callable[[], None]) -> None:
        self.cleanups.append(action)

    def close(self) -> None:
        while self.cleanups:
            self.cleanups.pop()()

    def setup(self) -> Setup | None:
        """Build what is missing. Without a guest kernel or an initramfs: note a SKIP, return None."""
        script = ('source "$0"; need_kvm >&2; need_build >&2; : "${VMLINUX:=}" "${BZIMAGE:=}"; '
                  'initrd_ready "$INITRD" >&2 || INITRD=; '
                  'printf "%s\\n" "$VMM" "$VMLINUX" "$BZIMAGE" "$INITRD"')
        done = subprocess.run(["bash", "-c", script, TESTS / "lib.sh"], stdout=subprocess.PIPE, text=True)
        if done.returncode:
            raise SystemExit(1)
        self.paths = Setup(*done.stdout.split("\n")[:4])
        if not Path(self.paths.vmlinux).is_file():
            self.skip("guest", "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux")
        elif not self.paths.initrd:
            self.skip("guest", "tools/build_initramfs.sh failed")
        else:
            return self.paths
        return None

    def start(self, name: str, *argv: object) -> Proc:
        """Start a process on the host."""
        return Proc(self, name, [str(a) for a in argv])

    def vmm_argv(self, args: Iterable[object], mem: str = "256M", smp: int = 1, append: str = "",
                 initrd: str = "", kernel: str = "") -> list[object]:
        return [self.paths.vmm, "--mode", "linux", "--mem", mem, "--smp", smp, *args,
                *(["--append", append] if append else []),
                "--initrd", initrd or self.paths.initrd, kernel or self.paths.vmlinux]

    def vmm(self, name: str, *args: object, wrap: list[str] = (),
            stdin: int = subprocess.DEVNULL, **options: object) -> Guest:
        """Boot the guest kernel in this VMM, options: those of vmm_argv. wrap: a command that starts
        the VMM, such as Netns.wrap. {NAME} in args becomes the value that the variable NAME has there.
        stdin: subprocess.PIPE gives the suite the VMM's stdin, which is /dev/null by default."""
        sockets = self.work / name
        argv = self.vmm_argv(["--chardev", f"socket,id=agent,path={sockets}.agent,server=on,wait=off",
                              "--device", "isa-serial,chardev=agent",
                              "--monitor", f"{sockets}.monitor", *args], **options)
        return self._guest(name, argv, wrap, sockets, stdin)

    def arch(self, name: str, *args: object, append: str = "", **options: object) -> Guest | None:
        """Boot Arch Linux with a disk of its own. Without an image: note a SKIP, return None."""
        image = Path(os.environ.get("ARCH_IMAGE") or ROOT / "arch-image")
        kernel, initrd, base = (image / f for f in ("vmlinuz-linux", "initramfs-linux.img", "disk.img"))
        missing = [str(f) for f in (kernel, initrd, base) if not f.is_file()]
        if missing:
            self.skip(f"Arch Linux: {name}", f"{missing[0]} missing: run tools/build_arch_image.sh (needs "
                                             "network) or set ARCH_IMAGE=/path")
            return None
        disk, commands = self.arch_disk(name, base)
        host("debugfs", "-w", "-f", "/dev/stdin", disk, stdin="\n".join(commands))
        uuid = host("blkid", "-p", "-o", "value", "-s", "UUID", disk).decode().strip()
        return self.vmm(name, "--device", "ahci,drive=arch", "--drive", f"id=arch,file={disk}", *args,
                        **{"mem": "1G", "smp": 2, "kernel": kernel, "initrd": initrd,
                           "append": f"root=UUID={uuid} rw {append}", **options})

    def arch_disk(self, name: str, base: Path) -> tuple[Path, list[str]]:
        """Copy the system disk and return debugfs commands to install testagent."""
        # self.work 可能在内存里，放不下整个系统盘。debugfs 可以直接写 ext4，无需 root；
        # 交给调用方一次写完，这样可以连同自己的文件一起装进去。
        fd, path = tempfile.mkstemp(prefix=f"{name}.", suffix=".img", dir=ROOT / "build")
        os.close(fd)
        disk = Path(path)
        self.on_exit(disk.unlink)
        host("cp", "--sparse=always", base, disk)
        agent, unit = self.work / "testagent", self.work / "testagent.service"
        agent.write_bytes(host("bsdtar", "-xOf", self.paths.initrd, "./sbin/testagent"))
        unit.write_text("[Unit]\nAfter=systemd-user-sessions.service\n"
                        "[Service]\nExecStart=/usr/bin/testagent /dev/ttyS1\n")
        where = "/etc/systemd/system"
        return disk, [
            f"write {agent} /usr/bin/testagent",
            "sif /usr/bin/testagent mode 0100755",
            f"write {unit} {where}/testagent.service",
            f"symlink {where}/multi-user.target.wants/testagent.service {where}/testagent.service",
        ]

    def qemu(self, name: str, *args: object, wrap: list[str] = (), mem: str = "256M") -> Guest:
        sockets = self.work / name
        argv = ["qemu-system-x86_64", "-accel", "kvm", "-machine", "q35", "-cpu", "host", "-m", mem,
                "-nodefaults", "-no-user-config", "-display", "none", "-serial", "stdio",
                "-chardev", f"socket,id=agent,path={sockets}.agent,server=on,wait=off",
                "-serial", "chardev:agent", *args, "-append", "console=ttyS0 reboot=k panic=-1",
                "-initrd", self.paths.initrd, "-kernel", self.paths.bzimage]
        return self._guest(name, argv, wrap, sockets)

    def _guest(self, name: str, argv: list[object], wrap: list[str], sockets: Path,
               stdin: int = subprocess.DEVNULL) -> Guest:
        # 每一层 wrap 都可能设置环境变量，所以由最里面的 shell 展开
        line = re.sub(r"\{([A-Z_]+)\}", r"""'"$\1"'""", shlex.join(map(str, argv)))
        return Guest(self, name, [*wrap, "sh", "-c", f"exec {line}"], sockets, stdin)

    def disk(self, name: str, size: int) -> Path:
        """An empty disk image, removed with the suite."""
        path = self.work / name
        path.touch()
        os.truncate(path, size)
        return path


def guide(title: str, command: str, expected: str) -> None:
    """A check that a person has to judge."""
    print(f"\n[manual] {title}\n  run:")
    print(*(f"    {line}" for line in command.splitlines()), sep="\n")
    print("  expected:")
    print(*(f"    {line}" for line in expected.splitlines()), sep="\n")


def suite_main(auto_tests: Callable[[Suite], None], manual_guide: Callable[[], None]) -> None:
    what = (sys.argv[1:] or ["all"])[0]
    if what in ("-m", "--manual"):
        manual_guide()
        return
    if what not in ("-a", "--auto", "all"):
        sys.exit(f"usage: {sys.argv[0]} [-a (automatic cases only) | -m (manual guide only)]")
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    t = Suite()
    try:
        try:
            auto_tests(t)
        except Exception as e:
            with t.case("outside the cases"):
                raise e
        rc = t.summary()
    finally:
        t.close()
    if what == "all":
        manual_guide()
    sys.exit(rc)
