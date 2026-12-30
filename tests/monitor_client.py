#!/usr/bin/env python3
"""tests/monitor_client.py — 连接 VMM 的 monitor socket，依次发命令并检查回复

用法：
  monitor_client.py [--timeout S] SOCKET STEP...

每个 STEP 是一条 monitor 命令，或者一个测试动作：
  CMD                 发送一行命令，打印 "mon> CMD" 和完整回复
  @repeat:N:CMD       连续发送 N 次 CMD，打印 OK/ERR 计数和第一条 ERR

协议见 include/monitor.h：正文行以两个空格开头，最后一行是 OK 或 ERR。
退出码：0 正常走完，不管回复是 OK 还是 ERR；2 用法错误；
3 连不上 socket 或连接意外断开；124 等回复超时。超时只兜底 VMM 卡死，
正常回复是毫秒级的。
"""

import argparse
import socket
import sys

TIMEOUT_RC = 124


class Conn:
    def __init__(self, path, timeout):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(timeout)
        self.s.connect(path)
        self.buf = b""

    def send(self, data):
        self.s.sendall(data)

    def line(self):
        """读一行（不含换行）；连接关闭返回 None"""
        while b"\n" not in self.buf:
            chunk = self.s.recv(65536)
            if not chunk:
                return None
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode(errors="replace")

    def reply(self):
        """读一条完整回复，返回 (正文行列表, 结束行)；连接关闭时结束行为 None"""
        body = []
        while True:
            line = self.line()
            if line is None:
                return body, None
            if line.startswith("  "):
                body.append(line[2:])
                continue
            return body, line

    def command(self, cmd):
        self.send(cmd.encode() + b"\n")
        return self.reply()

    def answered(self, end):
        """没有结束行的回复是断开的连接，不能算成功，也不能算 ERR"""
        if end is None:
            raise ConnectionError("the connection closed before the end of the reply")

    def close(self):
        self.s.close()


def show(label, body, end):
    print(f"mon> {label}")
    for b in body:
        print(f"  {b}")
    print(end if end is not None else "mon: connection closed")


def main(argv):
    p = argparse.ArgumentParser(
        description="Send commands to the VMM monitor socket and check replies.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="Steps starting with @ are test actions, see the module docstring.")
    p.add_argument("--timeout", type=float, default=30,
                   help="seconds to wait for each reply before exiting 124")
    p.add_argument("socket")
    p.add_argument("steps", nargs="+")
    a = p.parse_args(argv)

    conn = None
    st = ""
    try:
        for st in a.steps:
            if conn is None:
                conn = Conn(a.socket, a.timeout)
            if st.startswith("@repeat:"):
                _, n, cmd = st.split(":", 2)
                ok = err = 0
                first_err = None
                for _ in range(int(n)):
                    _, end = conn.command(cmd)
                    conn.answered(end)
                    if end == "OK":
                        ok += 1
                    else:
                        err += 1
                        first_err = first_err or end
                print(f"mon> {cmd} (x{n}): {ok} OK, {err} ERR"
                      + (f", first: {first_err}" if first_err else ""))
            elif st.startswith("@"):
                p.error(f"unknown test action {st!r}")
            else:
                body, end = conn.command(st)
                show(st, body, end)
                conn.answered(end)
    except socket.timeout:
        print(f"TIMEOUT waiting for the monitor after step {st!r}")
        return TIMEOUT_RC
    except OSError as e:
        print(f"monitor_client: {a.socket}: {e}")
        return 3
    finally:
        if conn is not None:
            conn.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
