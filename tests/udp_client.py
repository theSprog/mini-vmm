#!/usr/bin/env python3
"""tests/udp_client.py — host 侧的几个 UDP 客户端，同时和同一个端口说话

  udp_client.py ADDRESS PORT TEXT...

每个 TEXT 用一个自己的 socket 发出，全部发完才开始等回答，所以对方同一时刻有几个客户端。每个
socket 都 connect 过，内核只交给它从 ADDRESS:PORT 来的数据报；回答从别的地址发出时它收不到。

每个客户端打印一行：回答的内容，或者 "TEXT timeout"。
"""

from __future__ import annotations

import argparse
import socket

# 对方每一步都是毫秒级的，这里兜的是数据报丢失
TIMEOUT = 5


def main() -> None:
    p = argparse.ArgumentParser(description="Send each TEXT from a socket of its own and print the answers.")
    p.add_argument("address")
    p.add_argument("port", type=int)
    p.add_argument("text", nargs="+")
    args = p.parse_args()
    clients = []
    for text in args.text:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(TIMEOUT)
        s.connect((args.address, args.port))
        s.send(text.encode())
        clients.append((s, text))
    for s, text in clients:
        try:
            print(s.recv(65536).decode())
        except TimeoutError:
            print(f"{text} timeout")


if __name__ == "__main__":
    main()
