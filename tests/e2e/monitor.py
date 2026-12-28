#!/usr/bin/env python3
# tests/e2e/monitor.py — unix socket 上的 HMP 风格命令：状态、vCPU、寄存器、实时 exit 统计、quit，错误输入不影响 guest
#
#   --monitor PATH 在 unix socket 上提供 HMP 风格的按行文本命令：
#   info status、info cpus、info registers、info exit-stats、cpu、help、quit
#   错误命令、超长行、半行断开、超出连接数都只影响那一个连接，guest 照常运行
#   quit 让 VMM 以退出码 0 退出并删除 socket 文件
#
# 判据的来源：
#   info cpus 的 thread_id 和 /proc/<pid>/task/<tid>/comm 对照，名字必须是
#   对应的 vcpuN（smp.c 给 vCPU 线程起的名字），不是只看格式。
#   info registers 的 rip 必须落在 vmlinux 的 _stext.._etext 之间：guest
#   停在 shell 提示符时所有 vCPU 都在内核的 idle 循环里；CR0.PG 和 EFER.LMA
#   置位说明读到的是 64 位内核运行中的真实状态，而不是上电复位值。
#   exit 计数在两次查询之间增长，中间 guest 往串口打印了一行（PIO exit），
#   证明 info exit-stats 读的是运行中的实时计数。
#   绑在 CPU 1 上空转的进程让 vCPU 1 线程在 host 上一直可运行，host 状态
#   必须是 R；空闲 vCPU 停在 KVM 内部的 HLT 里睡眠，状态是 S。
# 协议层面的边界（拆包、CRLF、超长行的边界、异步完成的顺序）由单元测试
# monitor_test 逐字节验证；这里验证真实 socket、真实 vCPU 线程两边对得上。

import contextlib
import re
import socket
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import monitor_client
import vmtest
from vmtest import Case, Guest, Suite

SERIAL64 = str(vmtest.ROOT / "build" / "serial64.bin")
SMP = 2
MEM = "512M"
MAX_CLIENTS = 4
# 每条回复的兜底超时：正常回复是毫秒级，10 秒只在 VMM 卡死时触发
CLIENT_TIMEOUT = 10.0


def make_stale_socket(path: Path) -> None:
    s = socket.socket(socket.AF_UNIX)
    s.bind(str(path))
    s.close()


def socket_path_cases(t: Suite) -> None:
    t.head("socket 路径")

    with t.case("路径上是普通文件：拒绝启动，文件保留") as c:
        path = t.work / "regular"
        path.write_text("")
        p = t.start("regular", t.paths.vmm, "--mode", "long64",
                    "--monitor", str(path), SERIAL64)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, f"--monitor: {path} exists and is not a socket")
        c.true("the regular file is still there", path.is_file())

    with t.case("路径超过 sun_path 的长度：拒绝启动") as c:
        path = t.work / ("p" * 120)
        p = t.start("long-path", t.paths.vmm, "--mode", "long64",
                    "--monitor", str(path), SERIAL64)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--monitor: a socket path must be 1 to 107 bytes")

    with t.case("上次留下的 socket 文件被替换，VMM 退出时删除") as c:
        path = t.work / "stale.sock"
        make_stale_socket(path)
        p = t.start("stale", t.paths.vmm, "--mode", "long64",
                    "--monitor", str(path), SERIAL64)
        c.eq("exit code", p.wait(), 0)
        c.has(p.err, f"monitor listening on {path}")
        c.true("socket file removed at exit", not path.exists())


def ask(c: Case, conn: monitor_client.Conn, command: str) -> str:
    body, end = conn.command(command)
    c.eq(f"end of the reply to {command!r}", end, "OK")
    return "\n".join(body)


def check_cpus(c: Case, g: Guest, reply: str) -> None:
    line = r"CPU #{}: thread_id=([0-9]+) state=guest host=[RS] exits=[0-9]+ last=[A-Z_]+$"
    c.match(reply, r"^\* " + line.format(0))
    c.match(reply, "^  " + line.format(1))
    c.match(reply, r"CPU #[01]: thread_id=[0-9]+ state=guest host=S ")
    threads = re.findall(r"CPU #(\d+): thread_id=(\d+)", reply)
    c.eq("vCPUs reported", len(threads), SMP)
    for cpu, tid in threads:
        comm = Path(f"/proc/{g.proc.popen.pid}/task/{tid}/comm")
        c.eq(f"name of the thread of CPU #{cpu}", comm.read_text().strip(), f"vcpu{cpu}")


def check_regs(c: Case, reply: str, text_start: int, text_end: int) -> None:
    # 每个 vCPU 一段，标题行是 "=== vCPU N state ==="
    _, *parts = re.split(r"^=== vCPU (\d+) state ===$", reply, flags=re.M)
    c.eq("vCPUs in the register dump", parts[::2], [str(cpu) for cpu in range(SMP)])
    for cpu, dump in zip(parts[::2], parts[1::2]):
        regs = {name: int(value, 16) for name, value in re.findall(r"\b(rip|cr0|efer)=([0-9a-f]+)", dump)}
        c.true(f"vCPU {cpu}: rip {regs['rip']:#x} is inside the kernel text", text_start <= regs["rip"] < text_end)
        c.true(f"vCPU {cpu}: CR0.PG is set in {regs['cr0']:#x}", regs["cr0"] >> 31 & 1)
        c.true(f"vCPU {cpu}: EFER.LMA is set in {regs['efer']:#x}", regs["efer"] >> 10 & 1)


def check_repeat(c: Case, conn: monitor_client.Conn, command: str, n: int) -> None:
    ends = [conn.command(command)[1] for _ in range(n)]
    c.eq(f"replies to {command!r} x{n}", set(ends), {"OK"})


def check_clients(c: Case, path: str) -> None:
    conns = [monitor_client.Conn(path, CLIENT_TIMEOUT) for _ in range(MAX_CLIENTS + 1)]
    ends = []
    for conn in conns:
        try:
            ends.append(conn.command("info status")[1])
        except (BrokenPipeError, ConnectionResetError):
            # 被拒绝的连接可能在发送之前就被关掉了，原因行仍在接收缓冲里
            ends.append(conn.line())
    for conn in conns:
        conn.close()
    c.eq("connections", ends, ["OK"] * MAX_CLIENTS + [f"ERR too many monitor clients (max {MAX_CLIENTS})"])


def text_bounds(vmlinux: str) -> tuple[int, int]:
    symbols = subprocess.run(["nm", vmlinux], check=True, capture_output=True, text=True).stdout
    return tuple(int(re.search(rf"^(\w+) \w {name}$", symbols, re.M).group(1), 16)
                 for name in ("_stext", "_etext"))


def exits(g: Guest) -> int:
    # 第一段的 total 行，第一列是所有 vCPU 的和
    return int(re.search(r"^ *total +(\d+)", g.monitor("info exit-stats"), re.M).group(1))


def guest_case(t: Suite, g: Guest) -> None:
    t.head(f"guest 运行中查询（{SMP} vCPU）")

    with t.case("状态、vCPU、寄存器、实时 exit 统计；错误输入不影响 guest") as c:
        g.wait_shell()

        with contextlib.closing(monitor_client.Conn(g.monitor_path, CLIENT_TIMEOUT)) as conn:
            status = ask(c, conn, "info status")
            c.match(status, "^VM status: running$")
            c.match(status, rf"^vcpus: {SMP}, memory: 512 MiB, uptime: [0-9]+\.[0-9]+ s, resets: 0$")
            check_cpus(c, g, ask(c, conn, "info cpus"))

            # help 和 info 由注册表生成
            commands = ask(c, conn, "help")
            c.match(commands, r"^info registers \[-a\] +show the current CPU's registers")
            c.match(commands, "^cpu <index> +")
            c.match(commands, "^quit +")
            c.match(commands, "^info exit-stats +")
            c.match(ask(c, conn, "info"), "^info exit-stats +")

            # cpu 切换当前 CPU，info registers 跟着变
            ask(c, conn, "cpu 1")
            c.match(ask(c, conn, "info registers"), "^=== vCPU 1 state ===$")

            for bad, want in (
                ("cpu 9", f"ERR no such CPU 9 (this VM has {SMP})"),
                ("cpu x", "ERR invalid CPU index 'x'"),
                ("frob", "ERR unknown command 'frob' (try 'help')"),
                ("info frob", "ERR unknown info command 'frob' (try 'info')"),
                ("info cpus extra", "ERR info cpus: too many arguments (usage: info cpus)"),
                ("x" * 5000, "ERR line too long (max 1024 bytes)"),
            ):
                c.eq(f"reply to {bad[:20]!r}", conn.command(bad)[1], want)
            c.match(ask(c, conn, "info status"), "^VM status: running$")

            # 64 位内核里，rip 在内核代码段；反复读不影响 guest
            check_regs(c, ask(c, conn, "info registers -a"), *text_bounds(t.paths.vmlinux))
            check_repeat(c, conn, "info registers -a", 200)

        before = exits(g)
        c.eq("guest echo", g.out("echo exits-$((6*7))"), "exits-42")
        after = exits(g)
        c.true(f"exit count grew ({before} -> {after})", after > before)

        # 空转的 vCPU 1 在 host 上一直可运行；读寄存器把它踢出 guest 再放回去
        spin = g.out("taskset 2 sh -c 'while :; do :; done' >/dev/null 2>&1 & echo $!")
        with contextlib.closing(monitor_client.Conn(g.monitor_path, CLIENT_TIMEOUT)) as conn:
            c.match(ask(c, conn, "info cpus"), "^  CPU #1: thread_id=[0-9]+ state=(guest|vmm) host=R ")
            check_repeat(c, conn, "info registers -a", 100)
        g.run(f"kill {spin}")

        # 半行断开、超出连接数之后 monitor 和 guest 都还在
        with contextlib.closing(monitor_client.Conn(g.monitor_path, CLIENT_TIMEOUT)) as conn:
            conn.send(b"info sta")
        check_clients(c, g.monitor_path)
        c.eq("guest still alive", g.out("echo still-alive-$((40+2))"), "still-alive-42")
        c.eq("exit code", g.poweroff(), 0)
        c.true("socket file removed at exit", not Path(g.monitor_path).exists())


def quit_case(t: Suite, g: Guest) -> None:
    t.head("quit")

    with t.case("quit：VMM 退出码 0，连接被关闭，socket 文件删除，不打印 vCPU 现场") as c:
        g.wait_boot()
        with contextlib.closing(monitor_client.Conn(g.monitor_path, CLIENT_TIMEOUT)) as conn:
            ask(c, conn, "info status")
            ask(c, conn, "quit")
            c.eq("after the reply to quit the VMM closes the connection", conn.line(), None)
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, "monitor: quit requested")
        c.lacks(g.log, "=== vCPU")
        c.true("socket file removed at exit", not Path(g.monitor_path).exists())


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    socket_path_cases(t)
    if not setup:
        return
    queried, stopped = (t.vmm(name, smp=SMP, mem=MEM) for name in ("queried", "stopped"))
    guest_case(t, queried)
    quit_case(t, stopped)


def manual_guide() -> None:
    vmtest.guide(
        "用 socat 手动连上 monitor",
        "./build/vmm --mode linux --smp 2 --mem 512M --monitor /tmp/mon.sock \\\n"
        "    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
        "# 另一个终端\n"
        "socat READLINE UNIX-CONNECT:/tmp/mon.sock",
        "输入 help 列出命令；info cpus 里空闲 vCPU 的 host 列是 S，guest 里跑\n"
        "'while :; do :; done' 之后对应 vCPU 变成 R；info registers 的 rip 随\n"
        "guest 在做的事变化")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
