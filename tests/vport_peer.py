#!/usr/bin/env python3
"""tests/vport_peer.py — 连上 VMM 的 unix socket chardev，当 virtio 串口的 host 端

用法：
  vport_peer.py [--timeout S] SOCKET [--send FILE] [--recv FILE --recv-bytes N]
  vport_peer.py [--timeout S] SOCKET --stall

连上之后同时做两件事：把 --send 文件的内容整个写过去；从 socket 收满
--recv-bytes 个字节写进 --recv 文件。两边都完成后打印结果、关闭连接退出，
guest 那头随之看到 host 断开，这时结果已经写出。只给 --send 时写完就关。

收发放在两个线程里：guest 可能先写后读，也可能边读边写，单线程先写完再
读会在双方 socket 缓冲都满时互相等死。

--stall 连着但从不读，让 VMM 的发送缓冲写满，直到 VMM 关闭连接才退出。

每完成一个方向打印一行，供 e2e 断言：
  PEER-SENT <字节数>
  PEER-RECV <字节数>
退出码：0 完成；2 用法错误；3 连不上或对端提前断开；124 超时。超时只兜底
guest 卡住，正常传输远小于它。
"""

import argparse
import select
import socket
import sys
import threading

TIMEOUT_RC = 124


def send_all(sock, path, out):
    with open(path, 'rb') as f:
        data = f.read()
    sock.sendall(data)
    out['sent'] = len(data)


def recv_exact(sock, path, want, out):
    got = 0
    with open(path, 'wb') as f:
        while got < want:
            chunk = sock.recv(min(65536, want - got))
            if not chunk:
                break
            f.write(chunk)
            got += len(chunk)
    out['recv'] = got


def stall(sock, timeout):
    # 不关心任何事件时 poll 仍会报 POLLHUP，所以不必读就能知道对端关了
    p = select.poll()
    p.register(sock, 0)
    if not p.poll(timeout * 1000):
        print('PEER-TIMEOUT', flush=True)
        return TIMEOUT_RC
    return 0


def main():
    ap = argparse.ArgumentParser(description=(__doc__ or '').split('\n')[1])
    ap.add_argument('socket')
    ap.add_argument('--send', metavar='FILE')
    ap.add_argument('--recv', metavar='FILE')
    ap.add_argument('--recv-bytes', type=int, default=0, metavar='N')
    ap.add_argument('--stall', action='store_true')
    ap.add_argument('--timeout', type=float, default=60)
    a = ap.parse_args()
    if bool(a.recv) != (a.recv_bytes > 0):
        ap.error('--recv and --recv-bytes go together')
    if a.stall and (a.send or a.recv):
        ap.error('--stall does not transfer anything')
    if not (a.send or a.recv or a.stall):
        ap.error('nothing to do: give --send and/or --recv, or --stall')

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.connect(a.socket)
    except OSError as e:
        print(f'PEER-CONNECT-FAILED {e}', flush=True)
        return 3

    if a.stall:
        return stall(s, a.timeout)

    out = {}
    jobs = []
    if a.send:
        jobs.append(threading.Thread(target=send_all, args=(s, a.send, out), daemon=True))
    if a.recv:
        jobs.append(threading.Thread(target=recv_exact,
                                     args=(s, a.recv, a.recv_bytes, out), daemon=True))
    for j in jobs:
        j.start()
    for j in jobs:
        j.join(a.timeout)
        if j.is_alive():
            print('PEER-TIMEOUT', flush=True)
            return TIMEOUT_RC
    # 先打印再关：guest 读到 EOF 时这几行已经写出去了
    if a.send:
        print(f"PEER-SENT {out.get('sent', 0)}", flush=True)
    if a.recv:
        print(f"PEER-RECV {out.get('recv', 0)}", flush=True)
    s.close()
    return 0 if out.get('recv', 0) == a.recv_bytes else 3


if __name__ == '__main__':
    sys.exit(main())
