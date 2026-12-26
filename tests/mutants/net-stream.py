# tests/mutants/net-stream.py — --netdev stream 和 dgram、发送方向的流控的源码变异体，由 tests/mutate.py 读取

READER = "src/net/frame_reader.c"
STREAM = "src/net/stream.c"
DGRAM = "src/net/dgram.c"
WIRE = "src/net/wire.c"
ADDR = "src/net/sock_addr.c"
NETDEV = "src/net/netdev.c"
NET = "src/virtio/net.c"


def unit(test):
    def mutant(name, breaks, file, old, new):
        return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=[test])
    return mutant


stream = unit("netdev_stream_test")
dgram = unit("netdev_dgram_test")
nic = unit("virtio_net_test")


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, suite="net-stream", case=case)


MUTANTS = [
    # ---- 帧的边界 ----
    stream("length-host-order", "the length is big endian",
           READER, "    *len = be32toh(prefix);", "    *len = prefix;"),
    stream("length-includes-itself", "the length does not count its own 4 bytes",
           READER, "    if (have - FRAME_PREFIX_LEN < *len)", "    if (have < *len)"),
    stream("prefix-cut", "the length itself may arrive in pieces",
           READER, "    if (have < FRAME_PREFIX_LEN)", "    if (!have)"),
    stream("length-too-long", "a length no frame can have is an error",
           READER, " || *len > FRAME_LEN_MAX)", ")"),
    stream("length-too-short", "a frame has at least an Ethernet header",
           READER, "*len < FRAME_LEN_MIN || ", ""),
    stream("never-moved", "a frame at the end of the buffer needs the room at its start",
           READER, "    if (sizeof(r->buf) - r->start < RECORD_MAX || r->start == r->end) {",
           "    if (r->start == r->end) {"),
    stream("sent-host-order", "the length is big endian",
           STREAM, "        prefix = htobe32((uint32_t)n);", "        prefix = (uint32_t)n;"),

    # ---- 网络头 ----
    stream("header-leaks-out", "the virtio net header stays on this side",
           WIRE, "struct iovec iov[2] = { { hdr, hdr_len }, { frame, size } };",
           "struct iovec iov[2] = { { hdr, 0 }, { frame, size } };"),
    stream("header-missing", "a NIC that wants a header gets one",
           WIRE, "{ (void *)no_offload, hdr_len }", "{ (void *)no_offload, 0 }"),

    # ---- 流控 ----
    stream("rx-dropped", "a frame the wire cannot take waits",
           STREAM, "            s->rx_blocked = true;\n            return;\n", "            ;\n"),
    stream("rx-reads-on", "a blocked receiver does not read, so the sender slows down",
           STREAM, "(s->rx_blocked ? EPOLLRDHUP : EPOLLIN) | (tx_pending", "EPOLLIN | (tx_pending"),
    stream("tx-reads-on", "a blocked sender leaves the frames in the wire",
           STREAM, "(tx_pending ? 0 : EPOLLIN) | (s->rx_blocked", "EPOLLIN | (s->rx_blocked"),
    stream("rx-never-goes-on", "reading goes on when the wire has room again",
           STREAM, "(tx_pending ? 0 : EPOLLIN) | (s->rx_blocked ? EPOLLOUT : 0)", "(tx_pending ? 0 : EPOLLIN)"),
    stream("tx-never-goes-on", "the rest is written when the connection has room again",
           STREAM, "(s->rx_blocked ? EPOLLRDHUP : EPOLLIN) | (tx_pending ? EPOLLOUT : 0)",
           "(s->rx_blocked ? EPOLLRDHUP : EPOLLIN)"),
    stream("tx-part-forgotten", "a partial write goes on where it stopped",
           STREAM, "        s->tx_start += (size_t)n;", "        s->tx_start = s->tx_end;"),
    stream("tx-refusal-is-an-error", "a full wire is no error for a NIC that waits",
           NETDEV, "written < 0 && errno == EAGAIN && nd->fe.tx_ready;", "written < 0 && 0;"),
    stream("tx-room-not-announced", "the NIC is told when there is room again",
           NETDEV, "        set_polling(q, EPOLLOUT, true);\n", ""),
    nic("tx-refused-lost", "a frame the back end refused goes back into the ring",
        NET, "            vq_rewind(q, &e->ref);\n", ""),
    nic("tx-refused-spins", "the NIC waits until it is told",
        NET, "        if (vq_broken(q) || r == TX_FULL)\n            return false;", "        if (vq_broken(q) || r == TX_FULL)\n            return r == TX_FULL;"),
    nic("tx-ready-ignored", "the NIC goes on when it is told",
        NET, "    virtio_queue_rerun(&n->vd, 2 * qi + 1);\n", "    (void)n;\n    (void)qi;\n"),
    stream("refused-recorded", "a frame that was not sent is not in the capture",
           NETDEV, "    if (!is_refusal(nd, n))\n        pcap_frame_locked", "    pcap_frame_locked"),
    nic("tx-ready-wrong-queue", "the transmit queue of the pair is the odd one",
        NET, "    virtio_queue_rerun(&n->vd, 2 * qi + 1);\n", "    virtio_queue_rerun(&n->vd, 2 * qi);\n"),

    # ---- 连接 ----
    stream("rx-half-kept", "a new connection starts with a new frame",
           STREAM, "    frame_reader_reset(&s->rx);\n", ""),
    stream("tx-half-kept", "a new connection starts with a new frame",
           STREAM, "    s->rx_blocked = false;\n    s->tx_start = s->tx_end = 0;\n", "    s->rx_blocked = false;\n"),
    stream("no-second-attempt", "every failed attempt is followed by another",
           STREAM, "strerror(err));\n    arm_timer(s);\n}", "strerror(err));\n}"),
    stream("no-attempt-after-loss", "a lost connection is made again",
           STREAM, "    else\n        arm_timer(s);\n", ""),
    stream("server-serves-one", "a server waits for the next client",
           STREAM, "        evl_mod(s->loop, s->listen_fd, EPOLLIN);\n", "        ;\n"),
    stream("server-takes-two", "a wire has two ends",
           STREAM, "    evl_mod(s->loop, fd, 0);\n", ""),
    stream("hangup-while-blocked", "a hangup counts when the server does not read",
           STREAM, "s->rx_blocked && (events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR))", "0"),
    stream("close-while-blocked", "a TCP peer that closes only ends one direction",
           STREAM, "s->rx_blocked ? EPOLLRDHUP : EPOLLIN", "s->rx_blocked ? 0 : EPOLLIN"),
    stream("old-frames-for-next", "the next client does not get the frames for the one before",
           STREAM, "    while (wire_recv(s->wire.fd, s->hdr_len, s->tx, sizeof(s->tx)) >= 0)\n        s->discarded++;\n", ""),
    stream("alone-tx-stops", "frames are thrown away while nobody is connected",
           STREAM, "        if (s->conn.fd < 0 || s->connecting) {", "        if (0) {"),
    stream("talks-to-itself", "TCP can connect a port to itself",
           STREAM, "    if (!err && is_self(s->conn.fd)) {", "    if (0) {"),
    stream("reconnect-for-server", "a server has nothing to connect to",
           STREAM, "    if (s->server && opts_get(o, \"reconnect-ms\")) {", "    if (0) {"),
    stream("socket-left-behind", "the socket file is removed at the end",
           STREAM, "    if (s->created)\n        unlink(s->addr.un.sun_path);\n", ""),

    # ---- 地址 ----
    stream("address-mixed", "a unix address has no port",
           ADDR, " ||\n        get(o, prefix, \"host\") || get(o, prefix, \"port\")) {", ") {"),
    stream("address-resolved", "a name would stop the VMM until a server answers",
           ADDR, "AI_NUMERICHOST | AI_NUMERICSERV", "AI_NUMERICSERV"),

    stream("port-wraps", "a port has 16 bits",
           ADDR, "1, 65535, 0, &nr)", "1, 99999, 0, &nr)"),
    stream("port-zero", "port 0 is no address, the kernel would pick one nobody knows",
           ADDR, "1, 65535, 0, &nr)", "0, 65535, 0, &nr)"),

    # ---- 数据报 ----
    dgram("waits-for-peer", "a slow peer loses frames, it does not stop the NIC",
          DGRAM, "        if (d->lost++ == 0)\n", "        if (errno == EAGAIN)\n            i--;\n        else if (d->lost++ == 0)\n"),
    dgram("held-lost", "a frame the wire cannot take waits",
          DGRAM, "            hold(d, (size_t)n);\n            return;\n", "            return;\n"),
    dgram("held-forever", "the peer goes on when the wire has room again",
          DGRAM, "    evl_mod(d->loop, d->fd, len ? 0 : EPOLLIN);\n", "    evl_mod(d->loop, d->fd, 0);\n"),
    dgram("strangers", "only the peer can put frames into the guest",
          DGRAM, "        connect(d->fd, &d->remote.sa, d->remote.len) < 0) {", "        0) {"),
    dgram("kinds-mixed", "both ends are of the same kind",
          DGRAM, "    if (d->local.sa.sa_family != d->remote.sa.sa_family) {", "    if (0) {"),
    dgram("runt", "a datagram without an Ethernet header is no frame",
          DGRAM, "n < ETH_HLEN || ", ""),

    # ---- 在 guest 里 ----
    e2e("guest-length-host-order", "QEMU and passt read the length as big endian",
        STREAM, "        prefix = htobe32((uint32_t)n);", "        prefix = (uint32_t)n;",
        "stream，unix：和另一台 mini-vmm 直接相连"),
    e2e("guest-no-reconnect", "a restarted peer is found again",
        STREAM, "    else\n        arm_timer(s);\n", "", "passt 中途退出时 guest 照常运行"),
    e2e("guest-tx-refusal-lost", "a full wire makes the guest wait",
        NETDEV, "written < 0 && errno == EAGAIN && nd->fe.tx_ready;", "written < 0 && 0;", "经 passt 的 TCP 和 UDP"),
]
