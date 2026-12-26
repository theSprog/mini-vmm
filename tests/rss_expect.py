#!/usr/bin/env python3
"""tests/rss_expect.py — 从 guest 看到的 key、间接表和字段算出每一帧该有的哈希和接收队列，和实际对照

标准输入是 guest 的串口输出。guest 里 ethrss 打印驱动正在用的配置（RSS-TABLE、RSS-KEY、
RSS-FIELDS），rxhash 给每一帧打印一行 RXHASH，"ROUND 名字" 开始新的一轮。一轮用它开始时最近一次
打印的配置，得到一行：

    EXPECT 名字 frames=帧数 hash-ok=哈希对的帧数 queue-ok=队列对的帧数 queues=出现过的队列

哈希按 Toeplitz 的定义逐个 bit 地算，和 VMM、eBPF 程序里的查表实现没有共同的代码，也不依赖驱动
发来的命令：命令解析错了，这里也对不上。
"""

from __future__ import annotations

import argparse
import ipaddress
import re
import sys

FRAME = re.compile(r"RXHASH q=(\d+) hash=([0-9a-f]{8}) (tcp|udp) (\S+) (\d+) (\S+) (\d+)")


def toeplitz(key: bytes, data: bytes) -> int:
    k = int.from_bytes(key, "big")
    bits = len(key) * 8
    h = 0
    for i in range(len(data) * 8):
        if data[i // 8] >> (7 - i % 8) & 1:
            h ^= k >> (bits - 32 - i) & 0xFFFFFFFF
    return h


def finish(name: str, frames: list, conf: dict) -> None:
    hash_ok = queue_ok = 0
    queues = set()
    for q, seen, proto, src, sport, dst, dport in frames:
        a, b = ipaddress.ip_address(src), ipaddress.ip_address(dst)
        data = a.packed + b.packed
        if conf["fields"][f"{proto}{a.version}"] == "sdfn":
            data += int(sport).to_bytes(2, "big") + int(dport).to_bytes(2, "big")
        want = toeplitz(conf["key"], data)
        table = conf["table"]
        hash_ok += want == int(seen, 16)
        queue_ok += table[want % len(table)] == int(q) if table else 0
        queues.add(int(q))
    print(f"EXPECT {name} frames={len(frames)} hash-ok={hash_ok} queue-ok={queue_ok} "
          f"queues={','.join(map(str, sorted(queues)))}")


def main() -> int:
    argparse.ArgumentParser(description=__doc__,
                            formatter_class=argparse.RawDescriptionHelpFormatter).parse_args()
    conf: dict = {}
    name, frames, used = None, [], {}
    for line in sys.stdin.buffer.read().decode("utf-8", "replace").splitlines():
        if m := re.search(r"^ROUND (\S+)", line):
            if name:
                finish(name, frames, used)
            name, frames, used = m[1], [], dict(conf)
        elif m := re.search(r"^RSS-TABLE ([\d,]*)", line):
            conf["table"] = [int(x) for x in m[1].split(",") if x]
        elif m := re.search(r"^RSS-KEY ([0-9a-f]+)", line):
            conf["key"] = bytes.fromhex(m[1])
        elif m := re.search(r"^RSS-FIELDS (.*)", line):
            conf["fields"] = dict(x.split("=") for x in m[1].split())
        elif m := FRAME.search(line):
            frames.append(m.groups())
    if name:
        finish(name, frames, used)
    return 0


if __name__ == "__main__":
    sys.exit(main())
