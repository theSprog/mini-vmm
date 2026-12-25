"""把收到的字节原样发回去的 host 一侧，guest 的数据由此走一个来回。

三种后端对应三种接法：网卡是 TCP 监听，vsock 设备的 VMM 去连 unix 监听，串口的 VMM 自己
监听、由这里去连。每条连接一个线程，随进程结束。
"""
import socket
import threading
import time


def _echo(conn):
    with conn:
        try:
            while data := conn.recv(65536):
                conn.sendall(data)
        except OSError:
            pass            # guest 的设备没了


def _start(target, *args):
    threading.Thread(target=target, args=args, daemon=True).start()


def _accept(listener):
    while True:
        _start(_echo, listener.accept()[0])


def serve_tcp(address, port):
    _start(_accept, socket.create_server((address, port), backlog=64))


def serve_unix(path):
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(path)
    listener.listen(64)
    _start(_accept, listener)


def follow_unix(path):
    """一直连着 path：VMM 每次启动重新监听它，没有别的信号说明它开始监听了。"""
    def loop():
        while True:
            conn = socket.socket(socket.AF_UNIX)
            try:
                conn.connect(path)
            except OSError:
                conn.close()
                time.sleep(0.1)
                continue
            _echo(conn)
    _start(loop)
