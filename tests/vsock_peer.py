#!/usr/bin/env python3
"""tests/vsock_peer.py — vsock 设备的 host 端：经 VMM 的 unix socket 和 guest 的程序通信

用法：
  vsock_peer.py connect PATH PORT [--send FILE] [--recv FILE]
      连 guest 的 PORT，同时发 FILE 和收，发完关发送方向，收到 EOF 后退出
  vsock_peer.py serve PATH PORT [--send FILE] [--recv FILE]
      等 guest 连 host 的 PORT，之后同上
  vsock_peer.py churn PATH PORT COUNT
      guest 的 PORT 是回显服务。20 个线程一共开 COUNT 个连接，各发一段不同的数据，核对
      回显再关闭
  vsock_peer.py stall PATH PORT
      guest 的 PORT 是回显服务。一个连接只发不收，直到再也发不进去；这时另一个连接照样
      能回显 1 MiB；然后把第一个连接的回显全部收回来，核对一个字节都不少
  vsock_peer.py hold-out PATH PORT COUNT
      开 COUNT 个到 guest 的连接，不收不发，等它们全部被对方关闭
  vsock_peer.py hold-in PATH PORT COUNT
      接受 guest 发来的 COUNT 个连接，不收不发，等它们全部被对方关闭

guest 还没有监听时连接会被拒绝，除 connect 加 --once 以外都会重试，上限是 --timeout。
做完打印以 PEER- 开头的结果供 e2e 断言。退出码：0 完成；1 内容不对；2 用法错误；3 被拒
绝；124 超时。超时只兜底某一方卡住。
"""

import argparse
import hashlib
import os
import select
import socket
import sys
import threading
import time


def expired():
    print('PEER-TIMEOUT', flush=True)
    os._exit(124)


def dial_once(path, port):
    """按 "CONNECT port" / "OK hostport" 握手，被拒绝时返回 None"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(path)
    s.sendall(b'CONNECT %d\n' % port)
    line = b''
    while not line.endswith(b'\n'):
        try:
            c = s.recv(1)
        except ConnectionResetError:
            c = b''
        if not c:
            s.close()
            return None
        line += c
    if not line.startswith(b'OK '):
        raise SystemExit('unexpected answer: %r' % line)
    return s


def dial(path, port):
    while True:
        s = dial_once(path, port)
        if s:
            return s
        time.sleep(0.05)


def listen(path, port, backlog):
    name = '%s_%d' % (path, port)
    if os.path.exists(name):
        os.unlink(name)
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.bind(name)
    s.listen(backlog)
    return s


def recv_all(sock):
    chunks = []
    while True:
        c = sock.recv(1 << 16)
        if not c:
            return b''.join(chunks)
        chunks.append(c)


def exchange(sock, send, recv):
    data = open(send, 'rb').read() if send else b''

    def push():
        sock.sendall(data)
        sock.shutdown(socket.SHUT_WR)

    t = threading.Thread(target=push)
    t.start()
    got = recv_all(sock)
    t.join()
    if recv:
        with open(recv, 'wb') as f:
            f.write(got)
    print('PEER-SENT %d' % len(data))
    print('PEER-RECV %d' % len(got))
    return 0


def echo(sock, data):
    t = threading.Thread(target=lambda: (sock.sendall(data), sock.shutdown(socket.SHUT_WR)))
    t.start()
    got = recv_all(sock)
    t.join()
    return got == data


def churn(path, port, count):
    bad, lock, left = [], threading.Lock(), iter(range(count))

    def work():
        while True:
            with lock:
                i = next(left, None)
            if i is None:
                return
            data = hashlib.sha256(b'%d' % i).digest() * (1 + i % 700)
            with dial(path, port) as s:
                if not echo(s, data):
                    bad.append(i)

    ts = [threading.Thread(target=work) for _ in range(20)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    print('PEER-CHURN %d connections, %d bad' % (count, len(bad)))
    return 1 if bad else 0


def stall(path, port):
    block = bytes(i % 251 for i in range(251 * 256))
    sent = 0
    with dial(path, port) as slow:
        slow.setblocking(False)
        # 一秒钟都没有空间就当作停住了。判早了也没有关系：后面要求的是另一个连接这时
        # 能用、停住的数据最后完整，它们不依赖“真的停住”
        while select.select([], [slow], [], 1)[1]:
            try:
                sent += slow.send(block[sent % len(block):])
            except BlockingIOError:
                pass
            if sent > 64 << 20:
                print('PEER-STALL never blocked')
                return 1
        print('PEER-STALL after %d KiB' % (sent >> 10))
        with dial(path, port) as other:
            ok = echo(other, os.urandom(1 << 20))
        print('PEER-OTHER %s' % ('works' if ok else 'broken'))
        slow.setblocking(True)
        slow.shutdown(socket.SHUT_WR)
        got = recv_all(slow)
        want = (block * (sent // len(block) + 1))[:sent]
        print('PEER-DRAINED %s' % ('intact' if got == want else 'damaged, %d of %d bytes'
                                   % (len(got), sent)))
        return 0 if ok and got == want else 1


def hold(socks):
    print('PEER-HOLDING %d' % len(socks), flush=True)
    data = 0
    for s in socks:
        try:
            data += len(recv_all(s))
        except ConnectionResetError:
            pass
        s.close()
    print('PEER-RELEASED %d' % len(socks), flush=True)
    return 1 if data else 0


def main():
    ap = argparse.ArgumentParser(description=(__doc__ or '').split('\n')[0])
    ap.add_argument('mode', choices=['connect', 'serve', 'churn', 'stall', 'hold-out', 'hold-in'])
    ap.add_argument('path')
    ap.add_argument('port', type=int)
    ap.add_argument('count', type=int, nargs='?', default=0)
    ap.add_argument('--send', metavar='FILE')
    ap.add_argument('--recv', metavar='FILE')
    ap.add_argument('--once', action='store_true', help='do not retry a refused connection')
    ap.add_argument('--timeout', type=float, default=60, metavar='SECONDS')
    a = ap.parse_args()

    timer = threading.Timer(a.timeout, expired)
    timer.daemon = True
    timer.start()
    if a.mode == 'connect':
        s = dial_once(a.path, a.port) if a.once else dial(a.path, a.port)
        if not s:
            print('PEER-REFUSED')
            return 3
        return exchange(s, a.send, a.recv)
    if a.mode == 'serve':
        return exchange(listen(a.path, a.port, 1).accept()[0], a.send, a.recv)
    if a.mode == 'churn':
        return churn(a.path, a.port, a.count)
    if a.mode == 'stall':
        return stall(a.path, a.port)
    if a.mode == 'hold-out':
        return hold([dial(a.path, a.port) for _ in range(a.count)])
    l = listen(a.path, a.port, a.count)
    return hold([l.accept()[0] for _ in range(a.count)])


if __name__ == '__main__':
    sys.exit(main())
