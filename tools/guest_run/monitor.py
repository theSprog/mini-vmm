"""VMM monitor 的客户端：一行一条命令，正文行以两个空格开头，最后一行是 OK 或 ERR。"""

import socket


class MonitorError(Exception):
    """命令回了 ERR，或者连接没了、没有按时回复。"""


class Monitor:
    def __init__(self, path, log=None):
        self.path = path
        self.log = log          # 可写的文本流，记录每条命令和回复
        self.sock = None
        self.buf = b""

    def record(self, text):
        if self.log:
            self.log.write(text + "\n")
            self.log.flush()

    def command(self, line, timeout, record=True):
        """返回回复的正文行。timeout 只兜底 VMM 或 guest 卡死；record=False 给反复
        查询状态用，不写日志。"""
        try:
            if self.sock is None:
                self.sock = socket.socket(socket.AF_UNIX)
                self.sock.connect(self.path)
            self.sock.settimeout(timeout)
            if record:
                self.record("mon> " + line)
            self.sock.sendall(line.encode() + b"\n")
            body = []
            while True:
                reply = self._line()
                if record:
                    self.record(reply)
                if reply == "OK":
                    return body
                if reply.startswith("ERR"):
                    raise MonitorError("monitor command '%s' failed: %s" % (line, reply))
                body.append(reply)
        except OSError as e:
            self.close()
            raise MonitorError("monitor command '%s': %s" % (line, e)) from e

    def _line(self):
        assert self.sock
        while b"\n" not in self.buf:
            data = self.sock.recv(4096)
            if not data:
                raise OSError("monitor connection closed")
            self.buf += data
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode(errors="replace")

    def close(self):
        if self.sock:
            self.sock.close()
        self.sock = None
        self.buf = b""
