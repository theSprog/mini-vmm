"""Run a command, and find out why when it stops making progress.

run() reads the output of the command. When nothing was printed for `limit` seconds the
command counts as hung: the state of all its processes goes to a report (what each thread
waits for or spins in, with user space stacks when gdb is installed), then they are stopped.
"""

# 进展以输出为准：每个用例开始时至少打印一行，而总时长随机器和负载变，定不出一个既不误报
# 又不用等很久的值。被测代码里各步自己的时限都比 limit 短，所以 limit 到了说明连负责计时的
# 那一层也停住了，这时重跑多半复现不了，现场只有这一次。

import ctypes
import os
import select
import shutil
import signal
import subprocess
import sys
import time
import uuid

# 环境变量会传给所有后代，被重新认父的、换了会话的、在 user namespace 里的都能靠它认出来
MARK = "MINI_VMM_WATCH"
PR_SET_CHILD_SUBREAPER = 36


def read(path):
    try:
        with open(path, "rb") as f:
            return f.read()
    except OSError:
        return b""


def marked(mark):
    """pids of all live processes started for the command, the guard included"""
    found = []
    for p in filter(str.isdigit, os.listdir("/proc")):
        for var in read(f"/proc/{p}/environ").split(b"\0"):
            if var.startswith(MARK.encode() + b"=") and mark.encode() in var:
                found.append(int(p))
    return found


def stat_fields(path):
    """(state, ppid, cpu ticks) from a stat file, or None when the task is gone"""
    s = read(path).decode(errors="replace")
    if not s:
        return None
    f = s[s.rindex(")") + 2:].split()
    return f[0], int(f[1]), int(f[11]) + int(f[12])


def tasks(pid):
    try:
        return sorted(int(t) for t in os.listdir(f"/proc/{pid}/task"))
    except OSError:
        return []


def describe(pids):
    """One block per process, one line per thread. A thread that used CPU during the sample
    spins, the others wait in the kernel function named by wchan."""
    def ticks():
        return {(p, t): stat_fields(f"/proc/{p}/task/{t}/stat") for p in pids for t in tasks(p)}

    before = ticks()
    time.sleep(1)       # 采样窗口：只比较前后的 CPU 时间
    after = ticks()
    hz = os.sysconf("SC_CLK_TCK")
    out = []
    for p in pids:
        st = stat_fields(f"/proc/{p}/stat")
        if not st:
            continue
        cmd = read(f"/proc/{p}/cmdline").replace(b"\0", b" ").decode(errors="replace").strip()
        out.append(f"pid {p} ppid {st[1]}: {cmd[:300]}")
        for t in tasks(p):
            a, b = before.get((p, t)), after.get((p, t))
            if not a or not b:
                continue
            comm = read(f"/proc/{p}/task/{t}/comm").decode(errors="replace").strip()
            wchan = read(f"/proc/{p}/task/{t}/wchan").decode(errors="replace").strip("0") or "-"
            out.append(f"  {t} {comm:<16} {b[0]}  cpu {100 * (b[2] - a[2]) // hz:3d}%  wchan {wchan}")
    return "\n".join(out) + "\n"


def is_script(pid):
    """Shells and interpreters: their C stacks do not say which line they are at."""
    exe = os.path.basename(os.path.realpath(f"/proc/{pid}/exe"))
    return exe.startswith(("bash", "sh", "dash", "zsh", "busybox", "python", "timeout", "make"))


def save_state(guard, mark, silent, report):
    pids = [p for p in marked(mark) if p != guard.pid]
    with open(report, "w") as f:
        f.write(f"no output for {silent:.0f} s\n\n{describe(pids)}\n")
        if not shutil.which("gdb"):
            f.write("no user space stacks: gdb is not installed\n")
            return
        f.write("user space stacks\n")
    native = [str(p) for p in pids if not is_script(p)]
    if not native:
        return
    with open(report + ".pids", "w") as f:
        f.write(" ".join(native))
    os.kill(guard.pid, signal.SIGUSR1)
    try:
        guard.wait(timeout=60)          # 兜 gdb 自己卡住
    except subprocess.TimeoutExpired:
        guard.kill()
        guard.wait()
        with open(report, "a") as f:
            f.write("gdb did not finish within 60 s\n")
    os.unlink(report + ".pids")


def stop(mark, fd, on_output):
    """End what hangs but leave the shells alone for a moment: the suite then reports the
    case as failed and prints what the guest had written so far."""
    for p in marked(mark):
        if not is_script(p) or b"guest_shell.py" in read(f"/proc/{p}/cmdline"):
            send(p, signal.SIGTERM)
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if select.select([fd], [], [], 0.2)[0]:
            data = os.read(fd, 65536)
            if not data:
                break
            on_output(data)
        elif not any(is_script(p) for p in marked(mark)):
            break


def send(pid, sig):
    try:
        os.kill(pid, sig)
    except ProcessLookupError:
        pass


def kill_all(mark):
    while pids := marked(mark):
        for p in pids:
            send(p, signal.SIGKILL)
        time.sleep(0.02)        # 被杀的进程要等父进程或 init 收走才从 /proc 消失


def run(argv, env, limit, report, on_output, note_every=0, on_note=None, cwd=None):
    """Run argv and pass its output on in chunks of bytes. Returns (exit code, hung).

    on_note(seconds) is called every note_every seconds in which nothing was printed.
    """
    mark = uuid.uuid4().hex
    env = dict(env)
    env[MARK] = f"{env[MARK]}:{mark}" if MARK in env else mark
    guard = subprocess.Popen([sys.executable, os.path.abspath(__file__), report, *argv], env=env,
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, start_new_session=True, cwd=cwd)
    fd = guard.stdout.fileno()
    hung, notes, last = False, 0, time.monotonic()
    try:
        # 先看进程再看管道：进程结束之后管道里剩下的也要读完。不等 EOF，因为留在后台的
        # 进程会一直占着写端
        while (alive := guard.poll() is None) or select.select([fd], [], [], 0)[0]:
            if select.select([fd], [], [], 0.2 if alive else 0)[0]:
                data = os.read(fd, 65536)
                if not data:
                    break
                on_output(data)
                notes, last = 0, time.monotonic()
                continue
            silent = time.monotonic() - last
            if silent >= limit:
                hung = True
                save_state(guard, mark, silent, report)
                stop(mark, fd, on_output)
                break
            if note_every and silent >= (notes + 1) * note_every:
                notes += 1
                on_note(silent)
        if not hung:
            guard.wait()
    finally:
        kill_all(mark)
        guard.wait()
        guard.stdout.close()
    return guard.returncode, hung


def main(report, *argv):
    """The guard: a process between run() and the command, there only for its place in the
    process tree.

    Yama 的 ptrace_scope 为 1 时只能 attach 自己的后代，run() 起的 gdb 和被测进程是兄弟，会被
    拒绝。guard 是它们的祖先，收到 SIGUSR1 就 exec 成 gdb，pid 不变，祖先关系也就还在。
    """
    # 父进程先退出的后代挂回 guard 下面，仍然是它的后代。它们结束时也归 guard 收走，不收的话
    # 用 kill -0 等一个守护进程消失的脚本会一直等下去
    ctypes.CDLL(None).prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)

    def become_gdb(*_):
        args = ["gdb", "-batch", "-nx", "-iex", "set debuginfod enabled off"]
        with open(report + ".pids") as f:
            for p in f.read().split():
                args += ["-ex", f"echo \\n=== pid {p}\\n", "-ex", f"attach {p}",
                         "-ex", "thread apply all backtrace 24", "-ex", "detach"]
        out = os.open(report, os.O_WRONLY | os.O_APPEND)
        os.dup2(out, 1)
        os.dup2(out, 2)
        os.execvp("gdb", args)

    signal.signal(signal.SIGUSR1, become_gdb)
    try:
        child = subprocess.Popen(argv)
    except OSError as e:
        print(f"cannot run {argv[0]}: {e}")
        return 127
    pid = 0
    while pid != child.pid:
        pid, status = os.wait()
    rc = os.waitstatus_to_exitcode(status)
    return 128 - rc if rc < 0 else rc


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
