#!/usr/bin/env python3
"""tests/fuzz/mkseeds.py — 生成 fuzz 的种子语料

种子的作用是让 libFuzzer 从“已经能走到深处”的输入开始变异，而不是
先花几百万次执行去猜 ELF 魔数、HdrS 或者一条合法的 descriptor chain。
内核加载器的种子有两类：

  1. 手写的最小合法镜像。不依赖机器上有没有真内核，CI 里也能跑。
  2. 真 vmlinux / bzImage 的头部切片（如果找得到）。真镜像的 header
     字段组合是手写不出来的，切片保留了它们，又不会让语料变成几十 MB。

virtqueue 的种子是几条合法的 chain（split 的 direct、indirect、EVENT_IDX、满队列，
packed 的 chain、indirect 和跨 wrap），
fuzz 从合法输入出发，变异一两个字段就能走到各条拒绝路径。

usernet 的种子是几段 guest 和网关之间的对话：先问地址再 ping、没问就 ping、带 IP 选项、地址表
放满、乱序和重叠的分片、经 host 的 socket 往返，IPv6 的邻居发现、扩展首部和同样的往返。校验和由 fuzz target 填，这里留 0。

用法：mkseeds.py <输出目录>          可选 VMLINUX= / BZIMAGE= 环境变量
"""
import ipaddress
import os
import struct
import sys

ELFMAG = b"\x7fELF"


def elf64(phdrs, entry=0x100000, phoff=64, phnum=None, machine=0x3E,
          klass=2, data_enc=1, phentsize=56, body_at=0x1000, body_len=0x100):
    """拼一个 ELF64。phdrs 是 (type, flags, off, vaddr, paddr, filesz, memsz, align) 列表。"""
    if phnum is None:
        phnum = len(phdrs)
    eh = bytearray(64)
    eh[0:4] = ELFMAG
    eh[4] = klass          # EI_CLASS
    eh[5] = data_enc       # EI_DATA
    eh[6] = 1              # EI_VERSION
    struct.pack_into("<HHIQQQIHHHHHH", eh, 16,
                     2,            # e_type = ET_EXEC
                     machine,      # e_machine
                     1,            # e_version
                     entry,        # e_entry
                     phoff,        # e_phoff
                     0,            # e_shoff
                     0,            # e_flags
                     64,           # e_ehsize
                     phentsize,    # e_phentsize
                     phnum,        # e_phnum
                     64,           # e_shentsize
                     0,            # e_shnum
                     0)            # e_shstrndx
    out = bytearray(eh)
    for ph in phdrs:
        out += struct.pack("<IIQQQQQQ", *ph)
    if len(out) < body_at + body_len:
        out += b"\x00" * (body_at + body_len - len(out))
    for i in range(body_len):
        out[body_at + i] = (i * 7 + 3) & 0xFF
    return bytes(out)


def bzimage(setup_sects=1, version=0x020F, xloadflags=0x01, loadflags=0x01,
            pref_address=0x1000000, kernel_alignment=0x200000,
            relocatable=1, init_size=0x100000, syssize=0, jump_len=0x6A,
            total=0x1000, kernel_version=0):
    """拼一个最小的 bzImage：只有 bzimage_load() 会读的那些字段是有意义的。"""
    b = bytearray(total)
    b[0x1F1] = setup_sects & 0xFF
    struct.pack_into("<I", b, 0x1F4, syssize)
    struct.pack_into("<H", b, 0x1FE, 0xAA55)          # boot_flag
    b[0x200] = 0xEB                                    # jmp
    b[0x201] = jump_len                                # header 长度的来源
    b[0x202:0x206] = b"HdrS"
    struct.pack_into("<H", b, 0x206, version)
    struct.pack_into("<H", b, 0x20E, kernel_version)
    b[0x211] = loadflags & 0xFF                        # LOADED_HIGH
    struct.pack_into("<I", b, 0x230, kernel_alignment)
    b[0x234] = relocatable & 0xFF
    struct.pack_into("<H", b, 0x236, xloadflags)       # XLF_KERNEL_64
    struct.pack_into("<Q", b, 0x258, pref_address)
    struct.pack_into("<I", b, 0x260, init_size)
    # 保护模式部分：填点非零内容，让变异有东西可改
    for i in range((setup_sects + 1) * 512, total):
        b[i] = (i * 13 + 7) & 0xFF
    return bytes(b)


def head_of(path, nbytes):
    try:
        with open(path, "rb") as f:
            return f.read(nbytes)
    except OSError:
        return None


# virtqueue_fuzz 的输入：3 字节头 + slot A 镜像 + slot B 镜像 + 操作串。
# 布局常量和 tests/fuzz/virtqueue_fuzz.c 里的一致，那边改了这里要跟着改
VQ_SLOT_A = 0x800
VQ_SLOT_B = 0x400
VQ_DESC, VQ_AVAIL, VQ_USED = 0x000, 0x100, 0x140
VQ_F_NEXT, VQ_F_WRITE, VQ_F_INDIRECT = 1, 2, 4


def vq_image(log2num, descs, heads, event_idx=False, indirect=False,
             cap=8, tables=(), slot_b=b"", ops=()):
    """descs: {index: (addr, len, flags, next)}；heads: 依次放进 avail ring；
    tables: [(gpa, [(addr, len, flags, next), ...])]；ops: [(offset, u16)]"""
    num = 1 << log2num
    a = bytearray(VQ_SLOT_A)
    for i, d in descs.items():
        struct.pack_into("<QIHH", a, VQ_DESC + 16 * i, *d)
    for gpa, entries in tables:
        for i, d in enumerate(entries):
            struct.pack_into("<QIHH", a, gpa + 16 * i, *d)
    for i, h in enumerate(heads):
        struct.pack_into("<H", a, VQ_AVAIL + 4 + 2 * (i % num), h)
    struct.pack_into("<H", a, VQ_AVAIL + 2, len(heads))
    hdr = bytes([log2num, (1 if event_idx else 0) | (2 if indirect else 0),
                 cap - 1])
    b = bytes(slot_b).ljust(VQ_SLOT_B, b"\0")
    tail = b"".join(struct.pack("<HH", off, v) for off, v in ops)
    return hdr + bytes(a) + b + tail


VQ_P_AVAIL, VQ_P_USED = 1 << 7, 1 << 15


def vq_packed_image(num, descs, event_idx=False, indirect=False, cap=8,
                    tables=(), slot_b=b"", ops=()):
    """packed 环：descs: {index: (addr, len, id, flags)}，flags 里自己带 AVAIL；
    driver 区（VQ_AVAIL）全 0 即 ENABLE。tables、ops 同 vq_image"""
    a = bytearray(VQ_SLOT_A)
    for i, d in descs.items():
        struct.pack_into("<QIHH", a, VQ_DESC + 16 * i, *d)
    for gpa, entries in tables:
        for i, d in enumerate(entries):
            struct.pack_into("<QIHH", a, gpa + 16 * i, *d)
    hdr = bytes([num - 1, (1 if event_idx else 0) | (2 if indirect else 0) | 4,
                 cap - 1])
    b = bytes(slot_b).ljust(VQ_SLOT_B, b"\0")
    tail = b"".join(struct.pack("<HH", off, v) for off, v in ops)
    return hdr + bytes(a) + b + tail


# usernet_fuzz 的记录：标志、长度、帧，标志的含义见 tests/fuzz/usernet_fuzz.c
UN_FIX, UN_REFUSE, UN_LATER, UN_MUCH = 3, 4, 8, 16
UN_HOST, UN_NO_SOCKET, UN_SEND_FAIL = 32, 64, 128
UN_GATEWAY_MAC = bytes([0x52, 0x55, 10, 0, 2, 2])


def un_record(flags, frame):
    return struct.pack("<BH", flags, len(frame)) + frame


def un_guest_mac(host):
    return bytes([0x52, 0x54, 0, 0x12, 0x34, host])


def un_arp(op, host=15):
    """10.0.2.host 问网关的地址（op=1），或者回答网关（op=2）。"""
    mac = un_guest_mac(host)
    dst = b"\xff" * 6 if op == 1 else UN_GATEWAY_MAC
    return un_record(0, dst + mac + struct.pack(">HHHBBH", 0x0806, 1, 0x0800, 6, 4, op) +
                     mac + bytes([10, 0, 2, host]) + UN_GATEWAY_MAC + bytes([10, 0, 2, 2]))


def un_ping(host=15, data=b"ping data", options=b"", pad=0, flags=UN_FIX, dst=(10, 0, 2, 2)):
    icmp = struct.pack(">BBHHH", 8, 0, 0, 0x1234, 1) + data
    hdr_len = 20 + len(options)
    ip = struct.pack(">BBHHHBBH4B4B", 0x40 | hdr_len // 4, 0, hdr_len + len(icmp), 0, 0x4000,
                     64, 1, 0, 10, 0, 2, host, *dst) + options
    return un_record(flags, UN_GATEWAY_MAC + un_guest_mac(host) + b"\x08\x00" + ip + icmp +
                     b"\x00" * pad)


def un_udp(dport, data, src=(10, 0, 2, 15), dst=(10, 0, 2, 2), host=15, flags=UN_FIX):
    udp = struct.pack(">HHHH", 68, dport, 8 + len(data), 0) + data
    ip = struct.pack(">BBHHHBBH4B4B", 0x45, 0, 20 + len(udp), 0, 0x4000, 64, 17, 0, *src, *dst)
    mac = b"\xff" * 6 if dst[3] == 255 else UN_GATEWAY_MAC
    return un_record(flags, mac + un_guest_mac(host) + b"\x08\x00" + ip + udp)


def un_frag(first, data, more, proto=17, ident=7, dst=(192, 0, 2, 7)):
    ip = struct.pack(">BBHHHBBH4B4B", 0x45, 0, 20 + len(data), ident,
                     first // 8 | (0x2000 if more else 0), 64, proto, 0, 10, 0, 2, 15, *dst)
    return un_record(1, UN_GATEWAY_MAC + un_guest_mac(15) + b"\x08\x00" + ip + data)


UN_FAR6, UN_GATEWAY6, UN_DNS6 = "2001:db8::7", "fd6d:766d:6d00::2", "fd6d:766d:6d00::3"


def un_ip6(dst, proto, data, src="fd6d:766d:6d00::5054:ff:fe12:340f", hops=64, flags=UN_FIX):
    """一个 IPv6 包，dst 是组播地址时帧也是。"""
    to = ipaddress.IPv6Address(dst).packed
    mac = b"\x33\x33" + to[12:] if to[0] == 0xff else UN_GATEWAY_MAC
    return un_record(flags, mac + un_guest_mac(15) + b"\x86\xdd" +
                     struct.pack(">IHBB", 6 << 28, len(data), proto, hops) +
                     ipaddress.IPv6Address(src).packed + to + data)


def un_ndp(kind, dst, target=None, options=b"", flags=0, **kw):
    body = ipaddress.IPv6Address(target).packed if target else b""
    return un_ip6(dst, 58, struct.pack(">BBHI", kind, 0, 0, flags << 24) + body + options,
                  hops=255, **kw)


def un_solicit():
    """guest 问网关的地址。"""
    return un_ndp(135, "ff02::1:ff00:2", UN_GATEWAY6, b"\1\1" + un_guest_mac(15))


def un_udp6(dport, data, dst=UN_FAR6, before=b"", first=17, **kw):
    """before 是 UDP 前面的扩展首部，first 是其中第一个的类型。"""
    udp = struct.pack(">HHHH", 40000, dport, 8 + len(data), 0) + data
    return un_ip6(dst, first, before + udp, **kw)


def un_frag6(first, data, more, proto=58, ident=7, dst=UN_GATEWAY6):
    return un_ip6(dst, 44, struct.pack(">BBHI", proto, 0, first | more, ident) + data)


def un_host(sock, data, kind=0, code=0, addr=(192, 0, 2, 7), port=9, reporter=(198, 51, 100, 1)):
    """第 sock 个 socket 收到一个数据报，或者（kind 不为 0）一条 ICMP 类型为 kind 的差错。"""
    return un_record(UN_HOST, bytes([sock, kind, code, *addr]) + struct.pack(">H", port) +
                     bytes(reporter) + data)


TH_FIN, TH_SYN, TH_RST, TH_ACK = 1, 2, 4, 16
UN_CONNECTED, UN_FAILED, UN_READABLE, UN_WRITABLE, UN_EOF, UN_BROKEN = range(0x80, 0x86)
(UN_ACCEPT, UN_FORWARD, UN_FORWARD_ERROR, UN_FORWARD_CLOSED, UN_LOOPBACK,
 UN_REPORT, UN_RESOLVER) = range(0x86, 0x8d)


def un_tcp(kind, seq=0, ack=0, data=0, options=b"", wnd=0xffff, sport=40000, dport=80,
           dst=(192, 0, 2, 7), relative=True, flags=UN_FIX):
    """guest 的一个段，dst 是字符串时用 IPv6。relative 时序号从连接现在的位置算起，内容由 harness 填。"""
    options = options.ljust(-(-len(options) // 4) * 4, b"\x01")
    tcp = struct.pack(">HHIIBBHHH", sport, dport, seq & 0xffffffff, ack & 0xffffffff,
                      (20 + len(options)) // 4 << 4, kind, wnd, 0, 0) + options + bytes(data)
    if isinstance(dst, str):
        frame = un_ip6(dst, 6, tcp)[3:]
    else:
        ip = struct.pack(">BBHHHBBH4B4B", 0x45, 0, 20 + len(tcp), 0, 0x4000, 64, 6, 0,
                         10, 0, 2, 15, *dst)
        frame = UN_GATEWAY_MAC + un_guest_mac(15) + b"\x08\x00" + ip + tcp
    return struct.pack("<BH", flags, len(frame) | (0x8000 if relative else 0)) + frame


def un_stream(event, n=0, index=0, flags=0):
    """host 的第 index 个流 socket 的变化，n 是字节数或者哪一种错误。"""
    return un_record(UN_HOST | flags, bytes([index, event]) + struct.pack(">H", n))


def un_outside(event, data=b"", index=0, host=15, addr=(127, 0, 0, 1), port=50000, gport=22,
               flags=0):
    """和转发的第 index 个端口有关的一件事。"""
    return un_record(UN_HOST | flags, bytes([index, event, host, *addr]) +
                     struct.pack(">HHH", port, gport, 0) + data)


def un_offloaded(seed):
    """同样的一串记录，两边都把校验和与分段留给对方。"""
    out, at = b"", 0
    while at < len(seed):
        flags, length = struct.unpack_from("<BH", seed, at)
        end = at + 3 + (length & 0x3fff)
        out += struct.pack("<BH", flags, length | 0x4000) + seed[at + 3:end]
        at = end
    return out


def un_connect(seq=1000, options=b"\x02\x04\x05\xb4\x01\x03\x03\x07", room=0xffff, **kw):
    """一条走完握手的连接，两个方向都有 room 字节可以传。"""
    return (un_tcp(TH_SYN, seq=seq, options=options, relative=False, **kw) +
            un_stream(UN_CONNECTED, room) + un_tcp(TH_ACK, **kw))


def un_dhcp(kind, options=b"", ciaddr=None, host=15, bcast=False, flags=UN_FIX, fields=b""):
    """一条 DHCP 消息。有 ciaddr 时单播，fields 从 sname 开始放。"""
    here = (10, 0, 2, ciaddr) if ciaddr else (0, 0, 0, 0)
    msg = (struct.pack(">BBBBIHH4B12x", 1, 1, 6, 0, 0x3903F326, 0, 0x8000 if bcast else 0, *here) +
           un_guest_mac(host).ljust(16, b"\0") + fields.ljust(192, b"\0") + b"\x63\x82\x53\x63" +
           bytes([53, 1, kind]) + options + b"\xff")
    return un_udp(67, msg, src=here, dst=(10, 0, 2, 2) if ciaddr else (255,) * 4, host=host,
                  flags=flags)


def un_opt_ip(code, host):
    return bytes([code, 4, 10, 0, 2, host])


def ipv6_seeds():
    """名字和内容。"""
    echo = struct.pack(">BBHHH", 128, 0, 0, 1, 1) + bytes(2000)
    # 目的地选项、已经走完的路由首部，再加逐跳选项（router alert）
    chain = b"\x3c\0\5\2\0\0\1\0" + b"\x2b\0\x1e\1\0\1\1\0" + b"\x11\0\0\0\0\0\0\0"
    unspecified = {"src": "::"}
    big = un_udp6(9, b"question" * 20)
    yield "router", (
        un_ndp(133, "ff02::2", **unspecified) +
        un_ndp(135, "ff02::1:ff00:2", UN_GATEWAY6, **unspecified) +
        un_ndp(135, "ff02::1:ff12:340f", "fd6d:766d:6d00::5054:ff:fe12:340f", **unspecified) +
        un_ndp(133, "ff02::2", options=b"\1\1" + un_guest_mac(15), src="fe80::5054:ff:fe12:340f") +
        un_solicit() + un_ip6("ff02::1", 58, echo[:20]) + un_ip6(UN_GATEWAY6, 58, echo[:20]))
    yield "resolve", (
        un_ip6(UN_GATEWAY6, 58, echo[:20]) +
        un_ndp(136, UN_GATEWAY6, "fd6d:766d:6d00::5054:ff:fe12:340f", b"\2\1" + un_guest_mac(15),
               flags=0x60) +
        un_ip6(UN_GATEWAY6, 58, echo[:20], flags=UN_FIX | UN_LATER | UN_MUCH) +
        un_ndp(136, UN_GATEWAY6, "fd6d:766d:6d00::5054:ff:fe12:340f", flags=0x40) +
        un_ndp(136, "ff02::1", UN_GATEWAY6, flags=0x20))
    yield "fragments", un_solicit() + (
        un_frag6(1448, echo[1448:], False) + un_frag6(0, echo[:1448], True) +
        un_frag6(0, echo[:16], True, ident=8) + un_frag6(8, echo[8:24], True, ident=8) +
        un_frag6(0, echo[:16], True, ident=9) + un_frag6(0, echo[:15], True, ident=9) +
        un_frag6(0, echo[:20], False) +
        un_ip6(UN_GATEWAY6, 58, echo[:20], flags=UN_FIX | UN_LATER | UN_MUCH))
    yield "extensions", un_solicit() + (
        un_udp6(9, b"question", before=chain, first=0) +
        un_udp6(9, b"question", before=b"\x11\0\x9e\1\0\1\1\0", first=60) +
        un_udp6(9, b"question", before=b"\x11\0\0\1\0\0\0\0", first=43) +
        un_ip6(UN_GATEWAY6, 253, b"data") + un_ip6(UN_FAR6, 253, b"data"))
    yield "udp", (
        un_solicit() + big + un_host(0, b"answer") + un_host(0, b"x" * 3000) +
        un_host(0, b"question", kind=3) + un_host(0, b"", kind=2) +
        un_udp6(9, b"question", hops=1) + un_udp6(9, b"question", flags=UN_FIX | UN_SEND_FAIL) +
        un_udp6(9, b"question", dst=UN_GATEWAY6) + un_host(0, b"answer", addr=(127, 0, 0, 1)))
    yield "dns", (
        un_solicit() + un_arp(1) + un_udp6(53, b"query", dst=UN_DNS6) +
        un_host(0, b"reply", addr=(203, 0, 113, 53), port=53) +
        un_host(0, b"query", kind=3, code=1, addr=(203, 0, 113, 53), port=53) +
        un_outside(UN_RESOLVER) + un_udp6(53, b"query", dst=UN_DNS6) +
        un_host(1, b"reply", addr=(0, 0, 0, 0x53), port=53) + un_udp(53, b"query", dst=(10, 0, 2, 3)) +
        un_host(2, b"reply", addr=(0, 0, 0, 0x53), port=53) + un_outside(UN_REPORT))
    yield "ping_away", (
        un_solicit() + un_ip6(UN_FAR6, 58, echo[:20]) +
        un_host(0, struct.pack(">BBHHH", 129, 0, 0, 1, 1) + b"ping", port=0) +
        un_host(0, echo[:20], kind=3, port=0))
    fin = TH_FIN | TH_ACK
    far = {"dst": UN_FAR6}
    options = b"\x02\x04\x05\xa0\x01\x03\x03\x07\x04\x02"
    yield "tcp", (
        un_solicit() + un_connect(seq=0xfffffff0, options=options, **far) +
        un_tcp(TH_ACK, data=1440, **far) + un_tcp(TH_ACK, seq=2000, data=600, **far) +
        un_tcp(TH_ACK, data=1000, **far) +
        un_stream(UN_READABLE, 5000) + un_tcp(TH_ACK, **far) + un_outside(UN_REPORT) +
        un_tcp(fin, seq=1600, **far) + un_stream(UN_EOF) + un_tcp(TH_ACK, **far))
    yield "tcp_refused", (
        un_solicit() + un_tcp(TH_SYN, sport=40002, flags=UN_FIX | UN_SEND_FAIL, **far) +
        un_tcp(TH_SYN, sport=40004, dst=UN_GATEWAY6) + un_stream(UN_FAILED, 0) +
        un_tcp(TH_SYN, sport=40005, **far) + un_stream(UN_FAILED, 0x100) +
        un_tcp(TH_SYN, dport=53, dst=UN_DNS6))


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    root = sys.argv[1]
    elf_dir = os.path.join(root, "elf")
    bz_dir = os.path.join(root, "bzimage")
    vq_dir = os.path.join(root, "virtqueue")
    un_dir = os.path.join(root, "usernet")
    fr_dir = os.path.join(root, "frames")
    os.makedirs(elf_dir, exist_ok=True)
    os.makedirs(bz_dir, exist_ok=True)
    os.makedirs(vq_dir, exist_ok=True)
    os.makedirs(un_dir, exist_ok=True)
    os.makedirs(fr_dir, exist_ok=True)

    seeds = {}

    # --- ELF ---
    one_load = (1, 7, 0x1000, 0xFFFFFFFF81000000, 0x100000, 0x100, 0x200, 0x1000)
    seeds[os.path.join(elf_dir, "min_one_load")] = elf64([one_load])
    seeds[os.path.join(elf_dir, "two_loads")] = elf64([
        one_load,
        (1, 6, 0x1100, 0xFFFFFFFF81200000, 0x300000, 0x80, 0x1000, 0x1000),
    ], body_at=0x1180, body_len=0x80)
    # bss 比 filesz 大得多的段：memsz 清零路径
    seeds[os.path.join(elf_dir, "big_bss")] = elf64([
        (1, 6, 0x1000, 0xFFFFFFFF81000000, 0x200000, 0x10, 0x400000, 0x1000),
    ])
    # PT_NOTE + PT_LOAD：非 LOAD 段必须被跳过
    seeds[os.path.join(elf_dir, "note_and_load")] = elf64([
        (4, 4, 0x1000, 0, 0, 0x20, 0x20, 8),
        one_load,
    ])
    # 入口用虚拟地址表示：走 p_vaddr -> p_paddr 换算分支
    seeds[os.path.join(elf_dir, "virt_entry")] = elf64(
        [one_load], entry=0xFFFFFFFF81000000)

    vmlinux = os.environ.get("VMLINUX", "")
    if vmlinux:
        blob = head_of(vmlinux, 16 * 1024)
        if blob:
            seeds[os.path.join(elf_dir, "real_vmlinux_head")] = blob

    # --- bzImage ---
    seeds[os.path.join(bz_dir, "min")] = bzimage()
    seeds[os.path.join(bz_dir, "setup_sects_0")] = bzimage(setup_sects=0,
                                                           total=0x1000)
    seeds[os.path.join(bz_dir, "big_init_size")] = bzimage(init_size=0x2000000)
    seeds[os.path.join(bz_dir, "no_reloc")] = bzimage(relocatable=0,
                                                      kernel_alignment=0)
    seeds[os.path.join(bz_dir, "with_version_str")] = bzimage(
        kernel_version=0x400, total=0x2000)

    bzpath = os.environ.get("BZIMAGE", "")
    if bzpath:
        blob = head_of(bzpath, 64 * 1024)
        if blob:
            seeds[os.path.join(bz_dir, "real_bzimage_head")] = blob


    # --- virtqueue ---
    # out + in 两段的 chain，第二段在 slot B
    seeds[os.path.join(vq_dir, "chain")] = vq_image(
        3, {0: (0x400, 16, VQ_F_NEXT, 1), 1: (0x1000, 64, VQ_F_WRITE, 0)}, [0])
    # direct 段之后接 indirect table
    seeds[os.path.join(vq_dir, "indirect")] = vq_image(
        3, {2: (0x400, 8, VQ_F_NEXT, 3), 3: (0x600, 32, VQ_F_INDIRECT, 0)}, [2],
        indirect=True,
        tables=[(0x600, [(0x480, 8, VQ_F_NEXT, 1), (0x1100, 16, VQ_F_WRITE, 0)])])
    # EVENT_IDX：第一轮之后驱动再放一个条目、改 used_event
    seeds[os.path.join(vq_dir, "event_idx_more")] = vq_image(
        2, {0: (0x400, 8, VQ_F_WRITE, 0), 1: (0x480, 8, VQ_F_WRITE, 0)}, [0],
        event_idx=True,
        ops=[(VQ_AVAIL + 4 + 2, 1), (VQ_AVAIL + 4 + 2 * 4, 1), (VQ_AVAIL + 2, 2)])
    # 一次放满整个队列，然后 avail idx 继续往前走
    seeds[os.path.join(vq_dir, "full_queue")] = vq_image(
        4, {i: (0x400 + 16 * i, 16, VQ_F_WRITE, 0) for i in range(16)},
        list(range(16)), ops=[(VQ_AVAIL + 2, 20)])

    # packed：out + in 两段的 chain，buffer ID 在最后一个描述符
    seeds[os.path.join(vq_dir, "packed_chain")] = vq_packed_image(
        5, {0: (0x400, 16, 0, VQ_P_AVAIL | VQ_F_NEXT),
            1: (0x1000, 64, 9, VQ_P_AVAIL | VQ_F_WRITE)})
    # packed indirect，表项的 flags 只认 WRITE
    seeds[os.path.join(vq_dir, "packed_indirect")] = vq_packed_image(
        3, {0: (0x600, 32, 4, VQ_P_AVAIL | VQ_F_INDIRECT)}, indirect=True,
        tables=[(0x600, [(0x480, 8, 0, 0), (0x1100, 16, 0, VQ_F_WRITE)])])
    # 填满大小为 7 的环后驱动翻转 wrap 再放一个：第二圈的 AVAIL 是 0、USED 是 1
    seeds[os.path.join(vq_dir, "packed_wrap")] = vq_packed_image(
        7, {i: (0x400 + 16 * i, 16, i, VQ_P_AVAIL | VQ_F_WRITE) for i in range(7)},
        event_idx=True,
        ops=[(VQ_DESC + 4, 16), (VQ_DESC + 12, VQ_P_USED | VQ_F_WRITE),
             (VQ_AVAIL, 1 | 1 << 15), (VQ_AVAIL + 2, 2)])

    # --- usernet ---
    seeds[os.path.join(un_dir, "arp_ping")] = un_arp(1) + un_ping()
    # 网关不知道 guest 的地址，回答先等着；一秒之后再 ping 一次，然后 guest 回答
    seeds[os.path.join(un_dir, "ping_first")] = (
        un_ping() + un_ping(flags=UN_FIX | UN_LATER) + un_arp(2))
    # 一分钟之后表项过期
    seeds[os.path.join(un_dir, "expired")] = (
        un_arp(1) + un_ping(flags=UN_FIX | UN_LATER | UN_MUCH) + un_arp(2))
    seeds[os.path.join(un_dir, "options_padding")] = (
        un_arp(1) + un_ping(data=b"x", options=b"\x01\x01\x01\x00", pad=20))
    seeds[os.path.join(un_dir, "table_full")] = (
        b"".join(un_arp(1, host=h) for h in range(20, 38)) + un_ping(host=20))
    select = un_opt_ip(54, 2) + un_opt_ip(50, 15)
    seeds[os.path.join(un_dir, "port_unreachable")] = un_arp(1) + un_udp(53, b"question")
    seeds[os.path.join(un_dir, "dhcp_lease")] = (
        un_dhcp(1, b"\x37\x04\x01\x03\x06\x0f") + un_dhcp(3, select) +
        un_dhcp(3, ciaddr=15, flags=UN_FIX | UN_LATER) + un_dhcp(7, un_opt_ip(54, 2), ciaddr=15))
    seeds[os.path.join(un_dir, "dhcp_nak_broadcast")] = (
        un_dhcp(1, bcast=True) + un_dhcp(3, un_opt_ip(50, 20)) + un_dhcp(4, select) +
        un_dhcp(8, ciaddr=99))
    seeds[os.path.join(un_dir, "dhcp_client_id")] = (
        un_dhcp(1, b"\x3d\x04\xff\x01\x02\x03\x33\x04\x00\x00\x00\x3c") +
        un_dhcp(1, un_opt_ip(50, 15), flags=UN_FIX | UN_LATER | UN_MUCH))
    seeds[os.path.join(un_dir, "dhcp_overload")] = un_dhcp(
        1, b"\x34\x01\x03", fields=b"\x33\x04\0\0\x01\0\xff".ljust(64, b"\0") +
        un_opt_ip(50, 20) + b"\xff")
    away = (192, 0, 2, 7)
    seeds[os.path.join(un_dir, "udp_away")] = (
        un_arp(1) + un_udp(9, b"question", dst=away) + un_host(0, b"answer") +
        un_host(0, b"x" * 3000) + un_host(0, b"question", kind=11) + un_host(0, b"", kind=3, code=4))
    seeds[os.path.join(un_dir, "udp_loopback_dns")] = (
        un_arp(1) + un_udp(9, b"question") + un_host(0, b"answer", addr=(127, 0, 0, 1)) +
        un_udp(53, b"query", dst=(10, 0, 2, 3)) +
        un_host(1, b"reply", addr=(203, 0, 113, 53), port=53))
    seeds[os.path.join(un_dir, "send_fails")] = un_arp(1) + b"".join(
        un_udp(9, b"q" * n, dst=away, flags=UN_FIX | UN_SEND_FAIL) for n in range(5)) + (
        un_udp(10, b"question", dst=away, host=16, src=(10, 0, 2, 16),
               flags=UN_FIX | UN_NO_SOCKET))
    whole = struct.pack(">HHHH", 68, 9, 64, 0) + bytes(range(56))
    seeds[os.path.join(un_dir, "fragments")] = (
        un_arp(1) + un_frag(40, whole[40:], False) + un_frag(0, whole[:24], True) +
        un_frag(16, whole[16:48], True) + un_frag(24, whole[24:32], True, ident=8) +
        un_ping(flags=UN_FIX | UN_LATER | UN_MUCH))
    echo = struct.pack(">BBHHH", 8, 0, 0xffff - 0x0800 - 0x1234 - 1, 0x1234, 1) + bytes(3000)
    seeds[os.path.join(un_dir, "long_ping")] = un_arp(1) + b"".join(
        un_frag(i, echo[i:i + 1480], i + 1480 < len(echo), proto=1, dst=(10, 0, 2, 2))
        for i in range(0, len(echo), 1480))
    seeds[os.path.join(un_dir, "ping_away")] = (
        un_arp(1) + un_ping(dst=away) +
        un_host(0, struct.pack(">BBHHH", 0, 0, 0, 1, 1) + b"ping", port=0))
    fin = TH_FIN | TH_ACK
    seeds[os.path.join(un_dir, "tcp_transfer")] = (
        un_arp(1) + un_connect(seq=0xfffffff0) + un_tcp(TH_ACK, data=1460) +
        un_tcp(TH_ACK, data=700) + un_tcp(TH_ACK, seq=-300, data=600) +
        un_tcp(TH_ACK, seq=100, data=100) + un_stream(UN_READABLE, 5000) + un_tcp(TH_ACK) +
        un_tcp(fin) + un_stream(UN_EOF) + un_tcp(TH_ACK) + un_tcp(TH_SYN, seq=99999))
    seeds[os.path.join(un_dir, "tcp_guest_waits")] = (
        un_arp(1) + un_connect(options=b"", room=3000) + un_stream(UN_EOF) + un_tcp(TH_ACK) +
        un_tcp(TH_ACK, data=9) + un_tcp(fin, ack=-1) + un_tcp(TH_ACK) +
        un_tcp(TH_ACK, flags=UN_FIX | UN_LATER | UN_MUCH))
    seeds[os.path.join(un_dir, "tcp_no_room")] = (
        un_arp(1) + un_connect(room=100, wnd=1) + un_tcp(TH_ACK, data=1000, wnd=0) +
        un_stream(UN_READABLE, 0xffff) + un_tcp(TH_ACK, wnd=3, flags=UN_FIX | UN_REFUSE) +
        un_tcp(TH_ACK, wnd=3, flags=UN_FIX | UN_LATER) + un_stream(UN_WRITABLE, 0xffff))
    # 比缓冲还多，让它绕过末尾
    seeds[os.path.join(un_dir, "tcp_long_answer")] = un_arp(1) + un_connect() + (
        un_tcp(TH_ACK) + un_stream(UN_READABLE, 0xffff)) * 4 + un_stream(UN_EOF) + un_tcp(TH_ACK)
    # 发给 guest 的丢了：第一次由 SACK 指出（不带、带时间戳），第二次等到超时，最后窗口是 0，要去问
    sack_ok = b"\x02\x04\x05\xb4\x01\x03\x03\x07\x04\x02"
    many = un_stream(UN_READABLE, 0xffff) + un_tcp(TH_ACK) + un_tcp(TH_ACK)
    for name, content in ipv6_seeds():
        seeds[os.path.join(un_dir, "ip6_" + name)] = content
    for name, stamps in ("tcp_lost", b""), ("tcp_lost_stamps", b"\x08\x0a" + bytes(8)):
        def back(ack, start, end, **kw):
            block = struct.pack(">BBII", 5, 10, start & 0xffffffff, end & 0xffffffff)
            return un_tcp(TH_ACK, ack=ack, options=stamps + block, **kw)
        plain = un_tcp(TH_ACK, options=stamps, wnd=0)
        seeds[os.path.join(un_dir, name)] = (
            un_arp(1) + un_tcp(TH_SYN, seq=5, options=sack_ok + stamps, relative=False) +
            un_stream(UN_CONNECTED, 0xffff) + un_tcp(TH_ACK, options=stamps) +
            many + un_stream(UN_READABLE, 0xffff) +
            back(-4380, -1460, 0) + back(-4380, -2920, 0) + back(-4380, -2920, 0, flags=UN_FIX | UN_MUCH) +
            un_tcp(TH_ACK, options=stamps) + un_stream(UN_READABLE, 0xffff) +
            un_tcp(TH_ACK, ack=-2000, options=stamps, flags=UN_FIX | UN_LATER) +
            un_tcp(TH_ACK, options=stamps, flags=UN_FIX | UN_LATER) + plain +
            un_stream(UN_EOF, flags=UN_LATER) + un_tcp(TH_ACK, options=stamps, flags=UN_FIX | UN_LATER))
    # guest 发的丢了：后面的先到，补上缺口，重叠
    seeds[os.path.join(un_dir, "tcp_early")] = (
        un_arp(1) + un_connect(seq=0xfffffff0, options=sack_ok) + un_tcp(TH_ACK, seq=1000, data=500) +
        un_tcp(TH_ACK, seq=3000, data=700) + un_tcp(TH_ACK, seq=1400, data=300) +
        un_tcp(fin, seq=3700) + un_tcp(TH_ACK, data=1200) + un_tcp(TH_ACK, data=1460) +
        un_tcp(TH_ACK, seq=0, data=600) + un_tcp(fin))
    seeds[os.path.join(un_dir, "tcp_broken")] = (
        un_arp(1) + un_connect() + un_connect(sport=40001) + un_tcp(TH_RST) +
        un_stream(UN_BROKEN, index=1) + un_tcp(TH_ACK, data=5, sport=40001) +
        un_tcp(TH_SYN, sport=40002, flags=UN_FIX | UN_SEND_FAIL) +
        un_tcp(TH_SYN, sport=40003, relative=False) + un_stream(UN_FAILED, 0x100) +
        un_tcp(TH_SYN, sport=40004, dst=(10, 0, 2, 2)) + un_stream(UN_FAILED, 0))
    # 外面连进来。guest 的段从 22 端口发往网关的 50000
    here = dict(sport=22, dport=50000, dst=(10, 0, 2, 2))
    mss_scale = b"\x02\x04\x05\xb4\x01\x03\x03\x07"
    seeds[os.path.join(un_dir, "tcp_accept")] = (
        un_arp(1) + un_outside(UN_ACCEPT) + un_tcp(TH_SYN | TH_ACK, seq=77, options=mss_scale, **here) +
        un_stream(UN_WRITABLE, 0xffff) + un_tcp(TH_ACK, data=700, **here) +
        un_stream(UN_READABLE, 5000) + un_tcp(TH_ACK, **here) + un_outside(UN_REPORT) +
        un_tcp(fin, **here) + un_stream(UN_EOF) + un_tcp(TH_ACK, **here))
    seeds[os.path.join(un_dir, "tcp_accept_both_open")] = (
        un_arp(1) + un_outside(UN_ACCEPT) + un_tcp(TH_SYN, seq=77, options=mss_scale, **here) +
        un_tcp(TH_SYN | TH_ACK, seq=-1, options=mss_scale, **here) + un_stream(UN_READABLE, 5000) +
        un_stream(UN_WRITABLE, 0xffff) + un_tcp(TH_ACK, data=9, **here))
    seeds[os.path.join(un_dir, "tcp_accept_refused")] = (
        un_outside(UN_ACCEPT) + un_outside(UN_REPORT, flags=UN_LATER) + un_arp(1) +
        un_tcp(TH_ACK, seq=5, ack=9, **here) + un_outside(UN_REPORT, flags=UN_LATER) +
        un_tcp(TH_RST | TH_ACK, **here) + un_outside(UN_ACCEPT, host=99) +
        b"".join(un_outside(UN_REPORT, flags=UN_LATER) for _ in range(6)))
    seeds[os.path.join(un_dir, "tcp_accept_same_port")] = un_arp(1) + b"".join(
        un_outside(UN_ACCEPT, addr=(127, 0, 0, i)) for i in range(1, 4)) + b"".join(
        un_tcp(TH_SYN | TH_ACK, seq=i, sport=22, dport=50000 + i, dst=(10, 0, 2, 2)) +
        un_stream(UN_READABLE, 3000, index=i) for i in range(3))
    seeds[os.path.join(un_dir, "udp_forward")] = (
        un_arp(1) + un_outside(UN_FORWARD, b"question", port=68, gport=68) +
        un_udp(68, b"answer") +
        un_outside(UN_FORWARD, b"question", index=1, port=9, gport=68, addr=(198, 51, 100, 1)) +
        un_udp(9, b"answer", dst=(198, 51, 100, 1)) + un_outside(UN_REPORT) +
        un_outside(UN_FORWARD_ERROR, b"answer", port=68, gport=68) +
        un_outside(UN_FORWARD_CLOSED, index=1) + un_udp(9, b"answer", dst=(198, 51, 100, 1)))
    seeds[os.path.join(un_dir, "no_loopback")] = (
        un_arp(1) + un_udp(9, b"question") + un_outside(UN_LOOPBACK, host=0) +
        un_udp(9, b"question") + un_tcp(TH_SYN, dst=(10, 0, 2, 2)) +
        un_outside(UN_LOOPBACK, host=1) + un_udp(9, b"question"))
    seeds[os.path.join(un_dir, "refused")] = un_arp(1) + un_ping(flags=UN_FIX | UN_REFUSE)

    # guest 不自己分段时，一帧里的数据比一个段多得多，窗口也一次给够
    seeds[os.path.join(un_dir, "tcp_large")] = un_offloaded(
        un_arp(1) + un_connect() + un_tcp(TH_ACK, data=16000) + un_tcp(TH_ACK, seq=100, data=16000) +
        un_tcp(fin, data=9000) + un_stream(UN_READABLE, 0xffff) + un_tcp(TH_ACK) +
        un_stream(UN_READABLE, 0xffff) + un_tcp(TH_ACK) + un_stream(UN_EOF) + un_tcp(TH_ACK))
    for path in [p for p in seeds if os.path.basename(p).startswith("tcp_") and p.startswith(un_dir)]:
        seeds[path + "_offload"] = un_offloaded(seeds[path])

    # frame_reader_fuzz：几个分段长度，然后是流。帧的长度取边界，分段落在前缀里、内容里和帧之间
    def frames(steps, *lengths, tail=b""):
        return (struct.pack("<B%dH" % len(steps), len(steps), *steps) +
                b"".join(struct.pack(">I", n) + bytes(i & 0xff for i in range(n)) for n in lengths) + tail)

    seeds[os.path.join(fr_dir, "bytewise")] = frames([1], 14, 60, 23)
    seeds[os.path.join(fr_dir, "uneven")] = frames([3, 200, 1, 4], 60, 1514, 14, tail=b"\0\0")
    seeds[os.path.join(fr_dir, "large")] = frames([65535, 7], 65553, 65553)
    for n in (0, 13, 65554, 0xffffffff):
        seeds[os.path.join(fr_dir, "length_%d" % n)] = frames([5], 60, tail=struct.pack(">I", n) + b"x" * 20)

    # 回归输入：真实找到过的缺陷的最小复现，让后续 fuzz 从这些点继续变异
    here = os.path.dirname(os.path.abspath(__file__))
    regress = os.path.join(here, "regress")
    n_regress = 0
    if os.path.isdir(regress):
        for fn in sorted(os.listdir(regress)):
            if not fn.endswith(".bin"):
                continue
            blob = head_of(os.path.join(regress, fn), 1 << 20)
            if blob is None:
                continue
            if fn.startswith("elf-"):
                sub = elf_dir
            elif fn.startswith("vq-"):
                sub = vq_dir
            elif fn.startswith("un-"):
                sub = un_dir
            elif fn.startswith("fr-"):
                sub = fr_dir
            else:
                sub = bz_dir
            seeds[os.path.join(sub, "regress_" + fn)] = blob
            n_regress += 1

    for path, blob in seeds.items():
        with open(path, "wb") as f:
            f.write(blob)

    print("seeds: %d in %s (elf=%d bzimage=%d virtqueue=%d usernet=%d frames=%d, regress=%d)" % (
        len(seeds), root, len(os.listdir(elf_dir)), len(os.listdir(bz_dir)),
        len(os.listdir(vq_dir)), len(os.listdir(un_dir)), len(os.listdir(fr_dir)), n_regress))
    return 0


if __name__ == "__main__":
    sys.exit(main())
