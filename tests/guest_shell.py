#!/usr/bin/env python3
"""tests/guest_shell.py — 启动 VMM，在 guest 的 shell 里依次执行命令

用法：
  guest_shell.py --timeout 60 [--pty] [--login USER] [--cmd CMD | --host CMD | --reboot CMD]... (--stop CMD [--stop-after TEXT] | --stop-host CMD) -- VMM [VMM 参数...]

VMM 的 stdin 接一个管道，stdout/stderr 合并后转发到本进程的 stdout，按整行转发：内核
日志落在 shell 的一行中间时移到这一行前面，其余原样。
--pty 时三者都接一个伪终端的从端，VMM 是这个终端所在会话的首进程、前台
进程组，和在真终端里运行一样（raw 模式、SIGWINCH）；--host 命令的环境
变量 VMM_TTY 是从端的路径，`stty -F "$VMM_TTY" rows R cols C` 改终端大小，
内核随即给 VMM 发 SIGWINCH。
每条 --cmd 都等 shell 打印出提示符之后才发送；--stop（poweroff -f、
reboot -f、exit 等）发出后不再等提示符，等 VMM 进程自己退出。

退出码：VMM 的退出码；--timeout 到了仍未结束时杀掉 VMM 返回 124（与
coreutils timeout 相同，测试里的 expect_rc 据此报错）；用法错误返回 2。

为什么要等提示符而不是按固定延迟发送：guest 的串口驱动在 tty 打开时会
清空 RX FIFO，shell 起来之前送进去的字节全部丢失。

--host 在 host 上用 sh -c 执行一条命令，时机和 --cmd 一样是“出现提示符
之后”，用来在 guest 确实跑起来、停在 shell 里的时候观察 VMM 进程（线程、
fd、统计）。环境变量 VMM_PID 是 VMM 的 pid；输出夹在 "[host] $ CMD" 和
"[host] rc=N" 两行之间插进输出流。它不往 guest 发任何字节，所以不消耗
提示符，下一步仍然等同一个提示符。启动耗时随内核配置、
vCPU 数、host 负载变化，任何固定延迟都有猜错的时候，猜错时 shell 一直
等输入，用例以超时失败，看起来和 VMM 卡死一模一样。

--stop-after TEXT 让 --stop 不等提示符，而是等上一步之后的输出里出现
TEXT 就发出，用于按键必须落在提示符标不出的窗口里的场景，例如 guest
复位的过程中按 Ctrl-A x：复位期间没有 shell，提示符要等下一次启动才出现。

--stop-host 把最后一步换成一条 host 命令，用于由 host 让 VMM 退出的
场景（例如 monitor 的 quit）。它和 --host 一样等提示符出现后执行，之后
不再往 guest 发任何东西，等 VMM 进程自己退出。

--login 用于跑完整发行版的 guest（getty + bash，而不是 initramfs 里直接
起的 busybox shell）。每次输出里出现 getty 的 "HOST login: " 就发用户名，
所以 guest 重启后再次出现登录提示时会自动重新登录；用户必须是空密码，
pam_unix 对空密码不再问 Password。拿到 bash 提示符后发一行 LOGIN_SETUP，
把 shell 规整成和 busybox 一样：提示符改成同一个格式，后面的步骤因此
完全不区分两种 guest；关掉 systemd 往 PROMPT_COMMAND 和 PS0 里挂的
OSC 3008 上下文转义（/etc/profile.d/80-systemd-osc-context.sh），否则每条
命令前后都夹着一段转义序列；TERM=dumb 和 SYSTEMD_PAGER= 让 systemctl、
journalctl 不开分页器、不输出颜色，分页器会停在那里等按键。

--reboot（要求 --login）发出一条让 guest 重启的命令（systemctl reboot），
之后的步骤只认重新登录之后的提示符。不能用 --cmd 代替：systemctl reboot
只是把请求交给 systemd 就返回，旧 shell 马上又打出提示符，下一条命令会
发给正在关机的 shell 而丢失。

约束：
- 提示符的格式来自 tools/build_initramfs.sh 写的 /etc/profile 里的 PS1
  （'[guest \\w]# '），两边要一起改。
- guest 里的命令打印内核日志时，时间戳要么在行首，要么用 dmesg -t 去掉。带前缀再打印时间戳的
  一行和“日志落在一行中间”长得一样，会被拆开。
- 后台任务（cmd &）在 shell 空等输入时结束，BusyBox 会多打一个提示符，后面的步骤就都提
  前了一步。会自己结束的后台命令写成 "( cmd & )"，它不是登录 shell 的任务。
- 单条命令不能超过 LINE_MAX_BYTES：guest 的 shell 对超长的行静默截断，
  截掉的若是右括号或引号，shell 停在续行提示符上，用例以超时失败，看不出
  原因。超长命令在这里直接拒绝。
- 超时时在输出末尾写明卡在哪一步，这条诊断写进 stdout 而不是 stderr，
  因为调用方只断言和打印 stdout。
"""

import argparse
import fcntl
import os
import re
import select
import signal
import struct
import subprocess
import sys
import termios
import time

# 与 /etc/profile 的 PS1='[guest \w]# ' 对应；\w 是当前目录，不含 ']' 和换行
PROMPT = re.compile(rb"\[guest [^\]\r\n]*\]# ")

# getty 的登录提示：agetty 在新的一行打印 "主机名 login: "
LOGIN = re.compile(rb"\n\S+ login: ")

# 登录后 bash 的第一个提示符，来自发行版 /etc/bash.bashrc 的
# PS1='[\u@\h \W]\$ '；只用来知道 bash 已经在读输入
LOGIN_SHELL = re.compile(rb"\]# ")

# PS1 里的 '[guest'' \w]# ' 拆成两段引号：这一行会被 tty 回显，写成连续的
# '[guest \w]# ' 时回显本身就匹配 PROMPT，下一步会在 bash 执行这一行之前
# 发出去
LOGIN_SETUP = ("unset PROMPT_COMMAND PS0; "
               "export TERM=dumb SYSTEMD_COLORS=0 SYSTEMD_PAGER=; "
               "PS1='[guest'' \\w]# '")

# 一行命令最多多少字节（不含换行）。限制在 guest 一侧：initramfs 的 busybox
# 开着行编辑，一行的长度受它的 CONFIG_FEATURE_EDITING_MAX_LEN 限制，多出的
# 部分丢掉。VMM 一侧不是瓶颈：放不进串口 FIFO 的输入留在 chardev 的暂存里
# （CHARDEV_BUF）等 guest 读走。换了 busybox 之后重新测：依次发
# "echo L<n>-xxx..." 这样总长 n 字节的命令，回显比 n-5 短的第一个 n 减一
# 就是新的上限
LINE_MAX_BYTES = 1022

# 内核日志的时间戳，console 上每条日志以它开头
KERNEL_LOG = re.compile(rb"\[ *\d+\.\d{6}\]")

TIMEOUT_RC = 124


def parse_args(argv):
    p = argparse.ArgumentParser(
        prog="guest_shell.py",
        description="Boot the VMM and run commands in the guest shell, "
                    "sending each one only after the shell prompt appears.")
    p.add_argument("--timeout", type=float, required=True,
                   help="seconds before the VMM is killed (exit 124)")
    # --cmd 和 --host 进同一个列表，保持命令行上的先后顺序
    p.add_argument("--cmd", dest="steps", action="append", default=[],
                   type=lambda c: ("cmd", c), metavar="CMD",
                   help="command to run in the guest at a prompt; repeatable, "
                        "in order")
    p.add_argument("--host", dest="steps", action="append",
                   type=lambda c: ("host", c), metavar="CMD",
                   help="shell command to run on the host at a prompt, with "
                        "VMM_PID set; sends nothing to the guest")
    p.add_argument("--reboot", dest="steps", action="append",
                   type=lambda c: ("reboot", c), metavar="CMD",
                   help="command that reboots the guest, e.g. 'systemctl "
                        "reboot'; later steps wait for the prompt after the "
                        "next login (requires --login)")
    p.add_argument("--pty", action="store_true",
                   help="run the VMM on a pseudo terminal it controls; host "
                        "commands get its path in VMM_TTY")
    p.add_argument("--inherit-fds", action="store_true",
                   help="keep the files open that this program inherited, for "
                        "VMM options that take a file descriptor number")
    p.add_argument("--login", metavar="USER",
                   help="log in as USER (empty password) whenever a getty "
                        "'login:' prompt appears, then switch the shell to "
                        "the standard prompt")
    last = p.add_mutually_exclusive_group(required=True)
    last.add_argument("--stop",
                      help="last command, e.g. 'poweroff -f', 'reboot -f', "
                           "'exit'; after it the VMM is expected to exit by "
                           "itself")
    last.add_argument("--stop-host", metavar="CMD",
                      help="last step is a host command (like --host) that "
                           "makes the VMM exit, e.g. a monitor 'quit'")
    p.add_argument("--stop-after", metavar="TEXT",
                   help="send --stop once TEXT appears in the output after "
                        "the previous step instead of at a prompt, e.g. a "
                        "key that must land while the guest is resetting")
    p.add_argument("vmm", nargs=argparse.REMAINDER,
                   help="-- followed by the VMM command line")
    a = p.parse_args(argv)
    if a.vmm and a.vmm[0] == "--":
        a.vmm = a.vmm[1:]
    if not a.vmm:
        p.error("missing VMM command line after --")
    if a.stop_after is not None and a.stop is None:
        p.error("--stop-after requires --stop: it says when to send it")
    if not a.login and any(kind == "reboot" for kind, _ in a.steps):
        p.error("--reboot requires --login: the prompt after the reboot "
                "comes from a new login")
    lines = [c for kind, c in a.steps if kind != "host"]
    if a.stop is not None:
        lines.append(a.stop)
    if a.login:
        lines.append(a.login)
    for c in lines:
        if len(c.encode()) > LINE_MAX_BYTES:
            p.error(f"command longer than {LINE_MAX_BYTES} bytes would be "
                    f"truncated by the guest shell: {c[:40]!r}...")
        if "\n" in c:
            p.error(f"command must be a single line: {c[:40]!r}")
    return a


class WholeLines:
    """转发输出，把落在一行中间的内核日志移到这一行前面

    内核的 console 和 shell 共用一个串口。内核一次写完一整条日志，连同换行；shell 的一行却
    可能分几次写，日志就落在中间，把一行拆成两半。原样转发的话，每个断言、每个从输出里取数
    的地方都得自己考虑这种情况，漏掉的那个平时通过，内核恰好在那一刻打印时才失败。
    """

    def __init__(self, write):
        self.write = write
        self.head = b""     # 被日志打断的一行，已经打印出来的部分
        self.tail = b""     # 还没有等到换行的部分

    def feed(self, data):
        *lines, self.tail = (self.tail + data).split(b"\n")
        out = bytearray()
        for line in lines:
            m = KERNEL_LOG.search(line)
            if m:
                self.head += line[:m.start()].strip(b"\r")
                out += line[m.start():] + b"\n"
            else:
                out += self.head + line + b"\n"
                self.head = b""
        self.write(bytes(out))

    def flush(self):
        self.write(self.head + self.tail)
        self.head = self.tail = b""


def emit(data):
    sys.stdout.buffer.write(data)
    sys.stdout.buffer.flush()


GUEST_OUT = WholeLines(emit)


def note(msg):
    GUEST_OUT.flush()
    emit(f"\n[guest_shell] {msg}\n".encode())


def run_host(cmd, pid, tty, deadline):
    # 超时只兜底 host 命令自己卡住，用整个用例剩下的时间
    GUEST_OUT.flush()
    emit(f"\n[host] $ {cmd}\n".encode())
    env = dict(os.environ, VMM_PID=str(pid))
    if tty:
        env["VMM_TTY"] = tty
    try:
        r = subprocess.run(["sh", "-c", cmd], env=env, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=max(deadline - time.monotonic(), 0))
        emit(r.stdout)
        emit(f"[host] rc={r.returncode}\n".encode())
    except subprocess.TimeoutExpired:
        emit(b"[host] timed out\n")


def kill(proc):
    # 兜底路径：VMM 已经超时，先 SIGTERM 让它恢复终端、写完日志，
    # 不理会 SIGTERM 时 SIGKILL。这里的 5 秒只限制清理本身不会卡住。
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()


def start_vmm(a):
    """启动 VMM，返回 (proc, 写 fd, 读 fd, 伪终端从端路径或 None)"""
    if not a.pty:
        proc = subprocess.Popen(a.vmm, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT,
                                close_fds=not a.inherit_fds)
        assert proc.stdin is not None and proc.stdout is not None
        return proc, proc.stdin.fileno(), proc.stdout.fileno(), None
    master, slave = os.openpty()
    tty = os.ttyname(slave)
    # 一个已知的初始大小：从 0x0 开始时 guest 分不清“没收到”和“就是 0”
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
    # setsid 之后把从端设为控制终端，VMM 就在前台进程组里
    proc = subprocess.Popen(a.vmm, stdin=slave, stdout=slave, stderr=slave,
                            start_new_session=True, close_fds=not a.inherit_fds,
                            preexec_fn=lambda: fcntl.ioctl(0, termios.TIOCSCTTY, 0))
    os.close(slave)
    return proc, master, master, tty


def main(argv):
    a = parse_args(argv)
    if a.stop is not None:
        steps = a.steps + [("cmd", a.stop)]
        last = f"stop {a.stop!r}"
    else:
        steps = a.steps + [("host", a.stop_host)]
        last = f"stop-host {a.stop_host!r}"
    labels = [f"{kind} {i + 1}/{len(a.steps)} {c!r}"
              for i, (kind, c) in enumerate(a.steps)]
    labels.append(last)

    try:
        proc, wfd, fd, tty = start_vmm(a)
    except OSError as e:
        print(f"guest_shell.py: cannot run {a.vmm[0]}: {e}", file=sys.stderr)
        return 2

    deadline = time.monotonic() + a.timeout
    out = bytearray()
    scan_from = 0       # 下一个提示符只在这之后找，旧提示符不算数
    sent = 0            # 已完成的步骤数
    stdin_ok = True
    login_from = 0      # 下一个登录提示只在这之后找
    login_at = None     # 已发用户名、等 bash 提示符时，从这里找
    relogin = False     # 发过 --reboot，下一步要等重新登录

    def send(line):
        nonlocal stdin_ok
        try:
            os.write(wfd, line.encode() + b"\n")
        except OSError:
            stdin_ok = False

    while True:
        # 登录：先于步骤处理。登录完成前 PROMPT 不会出现，步骤自然停着
        while a.login and stdin_ok:
            if login_at is None:
                m = LOGIN.search(out, login_from)
                if not m:
                    break
                send(a.login)
                login_at = login_from = m.end()
            else:
                m = LOGIN_SHELL.search(out, login_at)
                if not m:
                    break
                send(LOGIN_SETUP)
                login_at = None
                login_from = m.end()
                if relogin:
                    # 之前出现的提示符都属于重启前的 shell
                    scan_from = max(scan_from, login_from)
                    relogin = False

        # 能发就发：上一条命令之后出现了新的提示符
        while sent < len(steps) and stdin_ok and not relogin:
            if a.stop_after is not None and sent == len(steps) - 1:
                at = out.find(a.stop_after.encode(), scan_from)
                end = at + len(a.stop_after.encode()) if at >= 0 else None
            else:
                m = PROMPT.search(out, scan_from)
                end = m.end() if m else None
            if end is None:
                break
            kind, c = steps[sent]
            if kind == "host":
                run_host(c, proc.pid, tty, deadline)
                sent += 1
                continue
            scan_from = end
            send(c)
            if not stdin_ok:
                break
            sent += 1
            relogin = kind == "reboot"

        left = deadline - time.monotonic()
        if left <= 0:
            if login_at is not None:
                what = f"waiting for the shell after logging in as {a.login!r}"
            elif relogin:
                what = f"waiting for the login after {labels[sent - 1]}"
            elif sent == len(steps) - 1 and a.stop_after is not None:
                what = f"waiting for {a.stop_after!r} before {labels[sent]}"
            elif sent < len(steps):
                what = f"waiting for prompt before {labels[sent]}"
            else:
                what = f"waiting for the VMM to exit after {labels[-1]}"
            note(f"timeout after {a.timeout:g}s while {what}")
            kill(proc)
            return TIMEOUT_RC

        r, _, _ = select.select([fd], [], [], left)
        if not r:
            continue
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            chunk = b""     # 伪终端的从端全部关闭后主端读出 EIO
        if not chunk:
            break       # EOF：VMM 退出（或关掉了输出）
        GUEST_OUT.feed(chunk)
        out += chunk

    GUEST_OUT.flush()
    if sent < len(steps):
        note(f"VMM output ended before {labels[sent]} was sent")
    # 管道模式下 wfd 属于 proc.stdin，要经文件对象关，否则它析构时再关一次
    try:
        if proc.stdin is not None:
            proc.stdin.close()
        else:
            os.close(wfd)
    except OSError:
        pass
    try:
        rc = proc.wait(timeout=max(deadline - time.monotonic(), 0))
        # 被信号杀死时 Popen 给负数，换成 shell 的 128+N 约定
        return 128 - rc if rc < 0 else rc
    except subprocess.TimeoutExpired:
        note(f"timeout after {a.timeout:g}s: VMM closed its output "
             f"but did not exit")
        kill(proc)
        return TIMEOUT_RC


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
