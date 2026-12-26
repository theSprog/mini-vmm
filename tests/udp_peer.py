#!/usr/bin/env python3
"""tests/udp_peer.py — host 侧的 UDP 对端

每个端口参数是 [ADDRESS:]PORT[=who]（ADDRESS 可以是 IPv6 地址，不加方括号）：默认把收到的内容原样送回；带 =who 时回答发送者的
"地址:端口"，用来看对方在网络上是什么身份。

所有 socket 都绑定好之后才打印 "ready"，调用方读到这一行就可以开始，不需要猜它起来要多久。
收到信号才结束。
"""

from __future__ import annotations

import argparse
import selectors
import socket

# <linux/in.h>：Python 的 socket 模块没有导出它们
IP_MTU_DISCOVER = 10
IP_PMTUDISC_DONT = 0


def open_socket(spec: str) -> tuple[socket.socket, bool]:
    where, _, mode = spec.partition("=")
    if mode not in ("", "who"):
        raise SystemExit(f"udp_peer: unknown mode {mode!r}")
    address, _, port = where.rpartition(":")
    ipv6 = ":" in address
    s = socket.socket(socket.AF_INET6 if ipv6 else socket.AF_INET, socket.SOCK_DGRAM)
    s.bind((address, int(port)))
    # 回答也要能分片：大的数据报经过小 MTU 的链路时，由路由器切开。IPv6 的路由器不切，由发送者按路径 MTU 切
    if not ipv6:
        s.setsockopt(socket.IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_DONT)
    return s, mode == "who"


def main() -> None:
    p = argparse.ArgumentParser(description="Answer UDP datagrams until killed.")
    p.add_argument("port", nargs="+", help="[ADDRESS:]PORT echoes, [ADDRESS:]PORT=who tells the sender its address")
    sel = selectors.DefaultSelector()
    for spec in p.parse_args().port:
        s, who = open_socket(spec)
        sel.register(s, selectors.EVENT_READ, who)
    print("ready", flush=True)
    while True:
        for key, _ in sel.select():
            data, peer = key.fileobj.recvfrom(65536)
            key.fileobj.sendto((f"[{peer[0]}]:{peer[1]}" if ":" in peer[0] else f"{peer[0]}:{peer[1]}").encode() if key.data else data, peer)


if __name__ == "__main__":
    main()
