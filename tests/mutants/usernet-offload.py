# tests/mutants/usernet-offload.py — 用户态协议栈和网卡之间的校验和与分段的分工的源码变异体，由 tests/mutate.py 读取

ETH = "src/usernet/eth.c"
INPUT = "src/usernet/tcp_input.c"
OUTPUT = "src/usernet/tcp_output.c"
UDP = "src/usernet/udp.c"
CORE = "src/usernet/usernet.c"
NEIGH = "src/usernet/neigh.c"
USER = "src/net/user.c"
WIRE = "src/net/wire.c"


def unit(test):
    def make(name, breaks, file, old, new):
        return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=[test])
    return make


stack = unit("usernet_offload_test")
recovery = unit("usernet_tcp_recovery_test")
link = unit("netdev_user_test")


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, suite="usernet-offload",
                case=case)


FORWARD = "Arch guest 把大段转发出去：内核切得开，另一端逐段检查，没有一段的校验和是错的"

MUTANTS = [
    # ---- 发出的帧 ----
    stack("checksum-left-unasked", "a NIC that did not offer it gets complete segments",
          OUTPUT, "    if (!p->gso_size && !(un->offload & USERNET_CSUM)) {", "    if (0) {"),
    stack("checksum-done-anyway", "work the guest offered to do is not done here",
          OUTPUT, "    if (!p->gso_size && !(un->offload & USERNET_CSUM)) {", "    if (!p->gso_size) {"),
    stack("pseudo-sum-inverted", "VirtIO 5.1.6.2: the field holds the sum of the pseudo header",
          OUTPUT, "    t->check = sum;\n", "    t->check = (uint16_t)~sum;\n"),
    stack("pseudo-sum-missing", "VirtIO 5.1.6.2: the field holds the sum of the pseudo header",
          OUTPUT, "    t->check = sum;\n", "    t->check = 0;\n"),
    stack("checksum-offset", "the result goes into the field of TCP",
          OUTPUT, "offsetof(struct tcphdr, check);", "offsetof(struct tcphdr, urg_ptr);"),
    stack("header-without-options", "every segment gets the options too",
          OUTPUT, "    p->gso_hdr_len = (uint16_t)(t->doff * 4u);", "    p->gso_hdr_len = sizeof(*t);"),
    stack("start-before-the-ethernet-header", "positions count from the start of the frame",
          ETH, "    struct ethhdr *eth = tx_push(p, sizeof(*eth));\n    const struct usernet_offload todo = frame_offload(p);",
          "    const struct usernet_offload todo = frame_offload(p);\n    struct ethhdr *eth = tx_push(p, sizeof(*eth));"),
    stack("header-length-from-tcp", "positions count from the start of the frame",
          ETH, "p->gso_size ? start + p->gso_hdr_len : 0", "p->gso_size ? p->gso_hdr_len : 0"),
    stack("waiting-loses-the-offload", "a frame that waited for the MAC is still unfinished",
          CORE, "    if (from->unsummed)\n        to->unsummed = to->buf + (from->unsummed - from->buf);\n", ""),
    stack("waiting-points-into-the-original", "the original is gone when the frame leaves",
          CORE, "to->unsummed = to->buf + (from->unsummed - from->buf);", "to->unsummed = from->unsummed;"),

    # ---- 大段有多长 ----
    stack("segments-unasked", "a NIC that did not offer it gets no large frame",
          OUTPUT, "    if (!(un->offload & tso))\n        return c->snd_mss;\n", ""),
    stack("wrong-ip-asked", "IPv4 and IPv6 are offered separately",
          OUTPUT, "addr_is_v4(c->guest) ? USERNET_TSO4 : USERNET_TSO6;", "addr_is_v4(c->guest) ? USERNET_TSO6 : USERNET_TSO4;"),
    stack("large-without-its-headers", "the length field of IP has 16 bits",
          OUTPUT, "    return UINT16_MAX - headers;", "    return UINT16_MAX;"),
    stack("part-segment-at-the-window", "RFC 9293 3.8.6.2.1: a short segment only at the end",
          OUTPUT, "        n -= n % c->snd_mss;                    /* (1) 能装满一个段 */\n", "        ;\n"),
    recovery("cwnd-ignored-by-large", "RFC 5681: not more than cwnd in flight",
             OUTPUT, "        n = room - room % c->snd_mss;\n", "        ;\n"),
    recovery("round-trip-of-the-last-segment", "the first segment brings the first ACK",
             OUTPUT, "first_end = seq_min(end, c->snd_nxt + c->snd_mss);", "first_end = end;"),
    recovery("restart-after-the-length", "RFC 5681 4.1: cwnd restarts before the first segment",
             OUTPUT, "    if (c->snd_una == c->snd_nxt && un->now_ms - c->sent_ms > tcp_rto(c))\n        tcp_cc_restart(&c->cc);\n    for (;;) {",
             "    for (;;) {"),

    # ---- 收到的帧 ----
    stack("unsummed-tcp-checked", "the guest left the checksum to us",
          INPUT, "    if (!whole.unsummed && un_sum(", "    if (un_sum("),
    stack("unsummed-udp-checked", "the guest left the checksum to us",
          UDP, "    if (!whole.unsummed && (udp->check", "    if ((udp->check"),
    stack("never-checked", "a frame that claims to be complete is checked",
          CORE, ".unsummed = todo->csum_start };", ".unsummed = true };"),
    stack("large-refused", "a frame with several segments may exceed the MTU",
          CORE, "todo->gso_size ? USERNET_LARGE_MAX : USERNET_FRAME_MAX", "USERNET_FRAME_MAX"),
    stack("long-accepted", "a frame without segments may not exceed the MTU",
          CORE, "todo->gso_size ? USERNET_LARGE_MAX : USERNET_FRAME_MAX", "USERNET_LARGE_MAX"),

    # ---- 和 virtio 网络头的换算 ----
    link("header-no-checksum-flag", "without the flag the guest checks an unfinished checksum",
         USER, "todo->csum_start ? VIRTIO_NET_HDR_F_NEEDS_CSUM : 0", "0"),
    link("header-one-gso-type", "the type says which IP it is",
         USER, "v4 ? VIRTIO_NET_HDR_GSO_TCPV4 : VIRTIO_NET_HDR_GSO_TCPV6", "VIRTIO_NET_HDR_GSO_TCPV4"),
    link("header-no-segment-size", "the guest cannot cut without it",
         USER, "        .gso_size = htole16(todo->gso_size),\n", ""),
    link("header-no-length", "VirtIO 5.1.6.2: hdr_len is the length of the headers",
         USER, "        .hdr_len = htole16(todo->hdr_len),\n", ""),
    link("header-in-checksum-lost", "the guest's unfinished checksum looks wrong",
         USER, "        todo.csum_start = le16toh(h->csum_start);\n", ""),
    link("header-in-size-lost", "the guest's large frame looks too long",
         USER, "        todo.gso_size = le16toh(h->gso_size);\n", ""),
    link("wire-too-short", "a window that does not fit loses whole large frames",
         WIRE, "    const int size = WIRE_BYTES;", "    const int size = 65536;"),
    link("wire-short-one-way", "a window that does not fit loses whole large frames",
         WIRE, "setsockopt(fds[0], SOL_SOCKET", "setsockopt(fds[1], SOL_SOCKET"),
    link("tso6-follows-tso4", "each feature is its own",
         USER, "(tun_flags & TUN_F_TSO6 ? USERNET_TSO6 : 0)", "(tun_flags & TUN_F_TSO4 ? USERNET_TSO6 : 0)"),

    # ---- 在 guest 里 ----
    e2e("guest-pseudo-sum-wrong", "a guest that keeps the data never looks at it, one that forwards does",
        OUTPUT, "    t->check = sum;\n", "    t->check = (uint16_t)~sum;\n", FORWARD),
    e2e("guest-segment-size-wrong", "a guest that keeps the data never cuts, one that forwards does",
        USER, "        .gso_size = htole16(todo->gso_size),\n",
        "        .gso_size = htole16(todo->gso_size ? todo->gso_size + 100 : 0),\n", FORWARD),
    e2e("guest-no-large-frames", "both directions use large frames",
        USER, "(tun_flags & TUN_F_TSO4 ? USERNET_TSO4 : 0)", "0",
        "打开时两个方向都有超过 MTU 的帧，IPv4 和 IPv6 都有"),
    e2e("guest-switch-ignored", "the guest may change its mind",
        OUTPUT, "    if (!(un->offload & tso))\n        return c->snd_mss;\n", "", "关闭之后没有一帧超过 MTU"),
    e2e("guest-e1000-unfinished", "a NIC without offloads gets complete segments",
        OUTPUT, "    if (!p->gso_size && !(un->offload & USERNET_CSUM)) {", "    if (0) {",
        "e1000：内容都对，没有一帧超过 MTU，协议栈自己算的校验和都对"),
]
