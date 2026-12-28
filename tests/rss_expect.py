"""tests/rss_expect.py — 从 guest 看到的 key、间接表和字段算出每一帧该有的哈希和接收队列，和实际对照

输入是 guest 里两个工具的输出：ethrss 打印驱动正在用的配置（RSS-TABLE、RSS-KEY、RSS-FIELDS），
rxhash 给每一帧打印一行 RXHASH。

哈希按 Toeplitz 的定义逐个 bit 地算，和 VMM、eBPF 程序里的查表实现没有共同的代码，也不依赖驱动
发来的命令：命令解析错了，这里也对不上。
"""

from __future__ import annotations

import ipaddress
import re
from dataclasses import dataclass, field

FRAME = re.compile(r"^RXHASH q=(\d+) hash=([0-9a-f]{8}) (tcp|udp) (\S+) (\d+) (\S+) (\d+)$", re.M)


def toeplitz(key: bytes, data: bytes) -> int:
    k = int.from_bytes(key, "big")
    bits = len(key) * 8
    h = 0
    for i in range(len(data) * 8):
        if data[i // 8] >> (7 - i % 8) & 1:
            h ^= k >> (bits - 32 - i) & 0xFFFFFFFF
    return h


@dataclass
class Frames:
    total: int = 0
    hash_ok: int = 0            # 哈希对的
    queue_ok: int = 0           # 进了该进的队列的
    queues: set[int] = field(default_factory=set)


def compare(config: str, frames: str) -> Frames:
    conf = dict(re.findall(r"^RSS-(\w+) ?(.*)$", config, re.M))
    key = bytes.fromhex(conf["KEY"])
    table = [int(q) for q in conf["TABLE"].split(",") if q]
    fields = dict(f.split("=") for f in conf["FIELDS"].split())
    result = Frames()
    for queue, seen, proto, src, sport, dst, dport in FRAME.findall(frames):
        a, b = ipaddress.ip_address(src), ipaddress.ip_address(dst)
        data = a.packed + b.packed
        if fields[f"{proto}{a.version}"] == "sdfn":
            data += int(sport).to_bytes(2, "big") + int(dport).to_bytes(2, "big")
        want = toeplitz(key, data)
        result.total += 1
        result.hash_ok += want == int(seen, 16)
        result.queue_ok += bool(table) and table[want % len(table)] == int(queue)
        result.queues.add(int(queue))
    return result
