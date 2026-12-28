#!/usr/bin/env python3
"""tests/tcp_peer.py — host 侧的 TCP 对端

每个端口参数是 [ADDRESS:]PORT=MODE（ADDRESS 可以是 IPv6 地址，不加方括号），决定怎样对待连上来的人：
  hash    读到头，然后回答 "字节数 sha256"。收到头之后还要能发，对方得支持半关闭
  late    同 hash，但是要等 --gate 指定的 FIFO 被人写了一次，才开始读第一个字节
  bytes   读一行十进制数 N，回答 N 个字节，内容由 N 决定，见 --digest
  reset   读一行，然后用 RST 断开

每条连接结束时往 --log 里加一行 "MODE eof" 或 "MODE reset"，说的是对方怎样结束的。所有端口都在监听
之后才打印 "ready"。收到信号才结束。

  --digest N...  不监听，打印每个 N 对应的内容的 sha256
"""

from __future__ import annotations

import argparse
import hashlib
import random
import socket
import struct
import threading

CHUNK = 1 << 20


def content(n: int) -> bytes:
    return random.Random(n).randbytes(n)


def digest(n: int) -> str:
    return hashlib.sha256(content(n)).hexdigest()


def read_line(c: socket.socket) -> bytes:
    line = b""
    while not line.endswith(b"\n") and (b := c.recv(1)):
        line += b
    return line


def serve_hash(c: socket.socket) -> None:
    digest, total = hashlib.sha256(), 0
    while data := c.recv(CHUNK):
        digest.update(data)
        total += len(data)
    c.sendall(f"{total} {digest.hexdigest()}\n".encode())


def serve(c: socket.socket, mode: str, args: argparse.Namespace) -> None:
    end = "eof"
    try:
        if mode == "late":
            with open(args.gate, "rb") as gate:
                gate.read()
        if mode in ("hash", "late"):
            serve_hash(c)
        elif mode == "bytes":
            c.sendall(content(int(read_line(c))))
            c.shutdown(socket.SHUT_WR)
            while c.recv(CHUNK):
                pass
        elif mode == "reset":
            read_line(c)
            c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    except (ConnectionResetError, BrokenPipeError):
        end = "reset"
    c.close()
    if args.log:
        with open(args.log, "a", encoding="ascii") as log:
            log.write(f"{mode} {end}\n")


def accept_loop(s: socket.socket, mode: str, args: argparse.Namespace) -> None:
    while True:
        c, _ = s.accept()
        threading.Thread(target=serve, args=(c, mode, args), daemon=True).start()


def main() -> None:
    p = argparse.ArgumentParser(description="Serve TCP connections until killed.")
    p.add_argument("port", nargs="*", help="[ADDRESS:]PORT=hash|late|bytes|reset")
    p.add_argument("--gate", help="FIFO that opens the late ports when it is written")
    p.add_argument("--log", help="file that gets one line per finished connection")
    p.add_argument("--digest", type=int, nargs="+", metavar="N", help="print the sha256 of what a bytes port answers to N, and exit")
    args = p.parse_args()
    if args.digest:
        for n in args.digest:
            print(digest(n))
        return
    threads = []
    for spec in args.port:
        where, _, mode = spec.partition("=")
        if mode not in ("hash", "late", "bytes", "reset"):
            p.error(f"unknown mode {mode!r}")
        address, _, port = where.rpartition(":")
        family = socket.AF_INET6 if ":" in address else socket.AF_INET
        s = socket.create_server((address, int(port)), family=family, backlog=128)
        threads.append(threading.Thread(target=accept_loop, args=(s, mode, args)))
    print("ready", flush=True)
    for t in threads:
        t.start()


if __name__ == "__main__":
    main()
