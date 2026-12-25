"""一次 guest 运行：打包 initramfs、启动 VMM、经 vsock 和 guest 对话，收集事实。

vsock 的 host 端是 VMM 的 unix socket 后端：guest 连 host 的端口 P，VMM 就去连 unix
socket PATH_P，所以监听必须在启动 VMM 之前建好。协议见 guest/proto.h。
"""

import os
import selectors
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass, field

import events
import monitor
import verdict

PORT_CTL = 1000
PORT_SYNC = 1001
GUEST_CID = 3
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
VMM = os.path.join(ROOT, "build", "vmm")

# 只读由 host 内核保证：在私有的 user+mount namespace 里把目录只读地 bind 一份给
# VMM 共享，guest 的写在 host 一侧得到 EROFS，VMM 不必多一个只读选项
_READONLY_BIND = 'mount --bind "$1" "$2" && mount -o remount,bind,ro "$2" && shift 2 && exec "$@"'


class SetupError(Exception):
    """运行器自己没法开始：缺东西、打包失败等。"""


@dataclass
class Job:
    command: list
    kernel: str
    mem: str = "512M"
    smp: int = 2
    programs: str | None = None
    rootfs: str | None = None
    vmm_args: list = field(default_factory=list)    # 额外的设备和后端
    vsock_path: str | None = None                   # vsock 的 unix socket，默认放在临时目录
    append: str = ""
    timeout: float = 600.0
    step_timeout: float = 120.0


def _run(args, what):
    done = subprocess.run(args, capture_output=True, text=True)
    if done.returncode:
        raise SetupError("%s failed:\n%s%s" % (what, done.stdout, done.stderr))


def build_initramfs(tmp):
    cc = os.environ.get("CC", "cc")
    tools = []
    for source, name in (("agent.c", "grun-agent"), ("sync.c", "grun-sync")):
        binary = os.path.join(tmp, name)
        _run([cc, "-static", "-O2", "-Wall", "-Wextra", "-Werror",
              "-o", binary, os.path.join(HERE, "guest", source)], "compiling " + name)
        tools += ["--add", "%s:/sbin/%s" % (binary, name)]
    image = os.path.join(tmp, "initramfs.cpio.gz")
    _run([os.path.join(ROOT, "tools", "build_initramfs.sh"), image] + tools, "building initramfs")
    return image


class _SyncChannel:
    """同步连接的 host 一端，给 events.run_step 当 guest 用。"""

    def __init__(self, conn):
        self.conn = conn
        self.file = conn.makefile("rb")

    def read_line(self, timeout):
        self.conn.settimeout(timeout)
        line = self.file.readline()
        if not line.endswith(b"\n"):
            raise events.StepError("the guest closed the sync connection")
        return line[:-1].decode(errors="replace")

    def send(self, line):
        self.conn.sendall(line.encode() + b"\n")

    def memtotal(self, timeout):
        self.send("MEM")
        words = self.read_line(timeout).split()
        if len(words) != 2 or words[0] != "MEM" or not words[1].isdigit():
            raise events.StepError("bad reply from grun-sync: %s" % words)
        return int(words[1])

    def wait_memtotal(self, kib, timeout):
        self.send("WAIT %d" % kib)
        try:
            if self.read_line(timeout) != "OK":
                raise events.StepError("bad reply from grun-sync")
        except TimeoutError:
            raise events.StepError("MemTotal in the guest never reached %d kB (is memory "
                                   "onlined automatically?)" % kib) from None


class Session:
    """steps 为 None 时所有同步点直接放行（基线轮）。"""

    def __init__(self, job, outdir, initramfs, tmp, steps=None):
        self.job, self.outdir, self.initramfs, self.tmp = job, outdir, initramfs, tmp
        self.steps = steps
        self.vsock_path = job.vsock_path or os.path.join(tmp, "vsock")
        self.facts = verdict.Facts()
        self.reached = set()
        self.step_lock = threading.Lock()
        self.abort_read, self.abort_write = os.pipe()
        self.inbuf = b""
        self.ctl = None
        self.listeners = {}
        self.threads = []

    def path(self, name):
        return os.path.join(self.outdir, name)

    # ---- 启动 ----

    def _listen(self, port):
        s = socket.socket(socket.AF_UNIX)
        s.bind("%s_%d" % (self.vsock_path, port))
        s.listen(16)
        self.listeners[port] = s
        return s

    def _rootfs_copy(self):
        copy = self.path("rootfs.img")
        _run(["cp", "--sparse=always", "--reflink=auto", self.job.rootfs, copy], "copying rootfs")
        os.chmod(copy, 0o600)
        return copy

    def _share(self, path, tag):
        if "," in path:
            raise SetupError("shared directory paths must not contain ',': %s" % path)
        return ["--device", "virtio-9p-pci,shared-dir=%s,tag=%s" % (path, tag)]

    def _command_line(self):
        job = self.job
        os.makedirs(self.path("shared"), exist_ok=True)
        args = [VMM, "--mode", "linux", "--mem", job.mem, "--smp", str(job.smp), "--no-reboot",
                "--monitor", os.path.join(self.tmp, "monitor"),
                "--device", "virtio-vsock-pci,id=grunvsock,guest-cid=%d,uds-path=%s"
                % (GUEST_CID, self.vsock_path)]
        args += self._share(self.path("shared"), "results")
        wrap = []
        if job.programs:
            view = os.path.join(self.tmp, "programs")
            os.makedirs(view, exist_ok=True)
            args += self._share(view, "programs")
            wrap = ["unshare", "-rm", "--", "sh", "-c", _READONLY_BIND, "sh", job.programs, view]
        if job.rootfs:
            args += ["--drive", "id=grunroot,file=%s" % self._rootfs_copy(),
                     "--device", "virtio-blk-pci,drive=grunroot"]
        args += job.vmm_args
        append = "ignore_loglevel rdinit=/sbin/grun-agent memhp_default_state=online_movable"
        args += ["--append", " ".join(filter(None, [append, job.append])),
                 "--initrd", self.initramfs, job.kernel]
        return wrap + args

    # ---- 和 guest 对话 ----

    def _job_blob(self):
        words = ["1" if self.job.rootfs else "0", "1" if self.job.programs else "0"]
        words += self.job.command
        blob = b"".join(os.fsencode(w) + b"\0" for w in words)
        return struct.pack("<I", len(blob)) + blob

    def _control_data(self, data, output):
        self.inbuf += data
        while len(self.inbuf) >= 5:
            kind, length = struct.unpack_from("<cI", self.inbuf)
            if len(self.inbuf) < 5 + length:
                return
            payload, self.inbuf = self.inbuf[5:5 + length], self.inbuf[5 + length:]
            if kind == b"O":
                output.write(payload)
                output.flush()
                sys.stdout.buffer.write(payload)
                sys.stdout.buffer.flush()
                continue
            text = payload.decode(errors="replace")
            if kind == b"S":
                self.facts.result = tuple(int(x) for x in text.split())
            else:
                self.facts.agent_error = text
            try:
                assert self.ctl
                self.ctl.sendall(b"B")
            except OSError:
                pass    # VMM 已经退出，原因由它的退出状态和日志判断

    def _serve_sync(self, conn, mon):
        """在自己的线程里：事件要做一阵子，这期间测试的输出还得有人读。"""
        channel = _SyncChannel(conn)
        try:
            words = channel.read_line(self.job.step_timeout).split()
            if len(words) != 2 or words[0] != "SYNC":
                raise events.StepError("bad request from grun-sync: %s" % words)
            point = words[1]
            with self.step_lock:
                self.reached.add(point)
                commands = (self.steps or {}).get(point, [])
                if commands:
                    print("guest-run: sync point '%s'" % point, file=sys.stderr)
                    events.run_step(mon, channel, commands, self.job.step_timeout)
            channel.send("GO")
        except (events.StepError, monitor.MonitorError, OSError) as e:
            self.facts.step_errors.append("sync point failed: %s" % e)
            os.write(self.abort_write, b"x")    # 测试停在这个点上，继续等没有意义
        finally:
            channel.file.close()
            conn.close()

    # ---- 主循环 ----

    def _loop(self, proc, sel, output, mon):
        deadline = time.monotonic() + self.job.timeout
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                return "hang"
            for key, _ in sel.select(left):
                if key.data == "exit":
                    return "exit"
                if key.data == "abort":
                    # 同步失败可能只是 guest 正在崩：VMM 已经退出时按退出处理
                    return "exit" if proc.poll() is not None else "abort"
                self._event(key, sel, output, mon)

    def _accept_control(self, listener, sel):
        conn, _ = listener.accept()
        if self.ctl:
            # guest 的 vsock 驱动重新初始化过，agent 重连：任务它已经有了
            if self.ctl in sel.get_map():
                sel.unregister(self.ctl)
            self.ctl.close()
            self.inbuf = b""
        else:
            conn.sendall(self._job_blob())
        self.ctl = conn
        sel.register(conn, selectors.EVENT_READ, "ctl")

    def _event(self, key, sel, output, mon):
        if key.data == "ctl-listen":
            self._accept_control(key.fileobj, sel)
        elif key.data == "sync-listen":
            conn, _ = key.fileobj.accept()
            t = threading.Thread(target=self._serve_sync, args=(conn, mon), daemon=True)
            t.start()
            self.threads.append(t)
        else:
            assert self.ctl
            try:
                data = self.ctl.recv(65536)
            except ConnectionResetError:
                data = b""
            if data:
                self._control_data(data, output)
            else:
                sel.unregister(self.ctl)

    def _drain(self, output):
        """VMM 退出后，内核缓冲区里可能还有没读的帧。"""
        if not self.ctl:
            return
        self.ctl.settimeout(5)      # 对端已经没了，读到 EOF 是必然的
        try:
            while data := self.ctl.recv(65536):
                self._control_data(data, output)
        except OSError:
            pass

    def _dump_registers(self):
        with open(self.path("registers.txt"), "w") as log:
            mon = monitor.Monitor(os.path.join(self.tmp, "monitor"), log)
            try:
                mon.command("info registers -a", 10)    # 兜底 monitor 本身也卡住
            except monitor.MonitorError as e:
                log.write("%s\n" % e)
            mon.close()

    def _supervise(self, proc, output, mon):
        sel = selectors.DefaultSelector()
        pidfd = os.pidfd_open(proc.pid)
        sel.register(pidfd, selectors.EVENT_READ, "exit")
        sel.register(self.abort_read, selectors.EVENT_READ, "abort")
        sel.register(self.listeners[PORT_CTL], selectors.EVENT_READ, "ctl-listen")
        sel.register(self.listeners[PORT_SYNC], selectors.EVENT_READ, "sync-listen")
        try:
            how = self._loop(proc, sel, output, mon)
            if how != "exit":
                self._dump_registers()
                proc.kill()
                self.facts.hung = how == "hang"
            self.facts.vmm_status = proc.wait()
            self._drain(output)
        finally:
            sel.close()
            os.close(pidfd)

    def run(self):
        """运行到 guest 结束（或超时），返回 verdict.Facts。"""
        proc = None
        try:
            args = self._command_line()
            for port in (PORT_CTL, PORT_SYNC):
                self._listen(port)
            with open(self.path("console.log"), "wb") as console, \
                 open(self.path("vmm.log"), "wb") as vmm_log, \
                 open(self.path("output.log"), "wb") as output, \
                 open(self.path("monitor.log"), "w") as monitor_log:
                mon = monitor.Monitor(os.path.join(self.tmp, "monitor"), monitor_log)
                proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=console,
                                        stderr=vmm_log)
                self._supervise(proc, output, mon)
                for t in self.threads:
                    t.join(self.job.step_timeout)
                mon.close()
        finally:
            self._cleanup(proc)
        for name, attr in (("console.log", "console"), ("vmm.log", "vmm_log")):
            with open(self.path(name), errors="replace") as f:
                setattr(self.facts, attr, f.read())
        self.facts.unreached = [p for p in (self.steps or {}) if p not in self.reached]
        return self.facts

    def _cleanup(self, proc):
        if proc and proc.poll() is None:
            proc.kill()
            proc.wait()
        for s in self.listeners.values():
            path = s.getsockname()
            s.close()
            os.unlink(path)
        if self.ctl:
            self.ctl.close()
        os.close(self.abort_read)
        os.close(self.abort_write)
        if self.job.rootfs and os.path.exists(self.path("rootfs.img")):
            os.unlink(self.path("rootfs.img"))


def make_tmp():
    """放 socket 和编译产物。unix socket 路径有长度上限，所以不放在结果目录里。"""
    return tempfile.mkdtemp(prefix="grun-")


def remove_tmp(tmp):
    shutil.rmtree(tmp, ignore_errors=True)
