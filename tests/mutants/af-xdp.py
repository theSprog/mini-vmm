# tests/mutants/af-xdp.py — 里程碑 af-xdp 的源码变异体，由 tests/mutate.py 读取
#
# 判据是 linux Documentation/networking/af_xdp.rst 和块的归属。环和归属由 xsk_test 扮演内核来挡住，
# 真的内核才看得出的后果由 netdev_af_xdp_test 和 e2e 挡住，后两种要先运行 tools/setup_privileges.sh。
# 没有 xdp_prog.c 里那段 XDP 程序的变异体：普通用户跑测试时，程序由装进系统的那一份装载器装载，改了
# 这里的源码也不会生效。

XSK = "src/net/xsk.c"
AF = "src/net/af_xdp.c"
NETDEV = "src/net/netdev.c"
NET = "src/virtio/net.c"
E1000 = "src/devices/pci/e1000.c"
E2E = "af-xdp"


def on(*tests):
    def m(name, breaks, file, old, new, **how):
        return dict(name=name, breaks=breaks, file=file, old=old, new=new, **(how or {"tests": list(tests)}))
    return m


ring = on("xsk_test")
real = on("netdev_af_xdp_test")

MUTANTS = [
    # ---- 块的归属 ----
    ring("held-returned-early", "the frame stays valid until the next call", XSK,
         "        x->rx_held = c;\n", "        give_to_fill(x, c);\n"),
    ring("held-never-returned", "a frame that has been read gives its chunk back", XSK,
         "        give_to_fill(x, x->rx_held);\n", "        ;\n"),
    ring("sent-not-reclaimed", "chunks come back on the completion ring", XSK,
         "    reclaim_sent(x);\n    if (!x->nr_tx_free)", "    if (!x->nr_tx_free)"),
    ring("completion-not-consumed", "every entry is taken from the ring once", XSK,
         "        advance(x->completion.consumer);\n        if (c != XSK_CHUNKS)",
         "        if (c == XSK_CHUNKS || *x->completion.consumer + 1 != end)\n"
         "            advance(x->completion.consumer);\n        else\n            break;\n"
         "        if (c != XSK_CHUNKS)"),
    ring("foreign-chunk", "a chunk that was not lent has no second owner", XSK,
         " && x->lent[c])", ")"),
    ring("directions-mixed", "receiving gets its own chunks back only", XSK,
         "take_back(x, d.addr, 0, \"rx\")", "take_back(x, d.addr, d.addr / x->chunk >= XSK_RING ? XSK_RING : 0, \"rx\")"),
    ring("tx-takes-rx-chunks", "sending does not use the chunks for receiving", XSK,
         "    for (c = XSK_CHUNKS; c > XSK_RING; c--)", "    for (c = XSK_RING; c > 0; c--)"),
    # ---- 环 ----
    ring("ring-index-unmasked", "indices run past the ring and wrap at 2^32", XSK,
         "x->tx.desc)[*x->tx.producer & MASK]", "x->tx.desc)[*x->tx.producer % (XSK_RING + 1)]"),
    ring("fill-kick-missing", "a NIC that ran out of chunks waits for a call", XSK,
         "    if (needs_wakeup(&x->fill))\n", "    if (0)\n"),
    ring("fill-kick-always", "no call when the kernel looks by itself", XSK,
         "    if (needs_wakeup(&x->fill))\n", "    if (1)\n"),
    ring("tx-flag-ignored", "no call while the NIC polls the ring", XSK,
         "!is_empty(&x->tx) && needs_wakeup(&x->tx)", "!is_empty(&x->tx)"),
    ring("one-call-per-batch", "one call sends a limited number of frames", XSK,
         "        if (load(x->tx.consumer) == before)\n            return EAGAIN;", "        return EAGAIN;"),
    ring("down-is-full", "an interface that is down is no reason to wait", XSK,
         "        if (errno == ENETDOWN || errno == ENXIO)\n            return errno;\n", ""),
    # ---- 帧 ----
    ring("skip-in-every-part", "the header is skipped once", XSK, "        skip -= from;\n", ""),
    ring("too-long-accepted", "a frame does not run into the next chunk", XSK,
         " || len - skip > xsk_frame_max(x->chunk)", ""),
    ring("vlan-tag-forgotten", "a tagged frame is four bytes longer", XSK, "mtu + 14 + 4;", "mtu + 14;"),
    # ---- 前端和公共部分 ----
    on("virtio_net_test")("virtio-no-end", "the end of a batch sends the frames", NET,
                          "        netdev_send_end(n->net, k);\n", ""),
    on("e1000_test")("e1000-no-end", "the end of a batch sends the frames", E1000,
                     "    netdev_send_end(s->net, 0);\n", ""),
    real("bad-link-accepted", "the bad link cannot read frames from this back end", NETDEV,
         " || nd->ops->recv)) {", ")) {"),
    # ---- 真的内核 ----
    real("no-bind-retry", "the kernel gives a queue back some time after its socket is closed", XSK,
         " &&\n                i < BIND_RETRIES; i++)", " &&\n                i < 0; i++)"),
    real("header-not-cleared", "the kernel left its own bytes where the header goes", AF,
         "    memset(p - hdr, 0, hdr);\n", ""),
    real("no-kick-when-full", "a long batch goes out when the chunks run out", AF,
         "        xsk_kick(&a->xsk);\n", ""),
    real("retry-without-kick", "what was left goes out when the socket is writable again", NETDEV,
         "    netdev_send_end(nd, qi);\n    if (nd->fe.tx_ready)", "    if (nd->fe.tx_ready)"),
    real("link-not-watched", "the socket never says that the interface went down", AF,
         "    if (update_link(nd->priv))\n        netdev_retry_send(nd, 0);\n", ""),
    real("sender-left-waiting", "a guest that waits to send is released when the interface goes away", AF,
         "        netdev_retry_send(nd, 0);\n", "        ;\n"),
    real("down-not-asked-at-start", "an interface may be down from the start", AF,
         "             chunk);\n    update_link(a);\n", "             chunk);\n"),
    real("gone-is-down", "a deleted interface does not come back", AF, "    if (down == ENXIO)\n", "    if (0)\n"),
    real("drops-untold", "frames the kernel dropped are reported", AF, "s.rx_dropped + s.rx_ring_full", "s.rx_ring_full"),
    # ---- 整台虚拟机 ----
    real("e2e-no-send-end", "the last frames of a batch leave", NET, "        netdev_send_end(n->net, k);\n", "",
         suite=E2E, case="VMM 没有任何权限，经 virtio-net 两个方向的内容都对，guest 不用卸载"),
    real("e2e-stuck-after-delete", "sending goes on without an interface", AF,
         "        errno = down;\n", "        errno = EAGAIN;\n",
         suite=E2E, case="接口被删除：VMM 报告原因，guest 继续运行，发送不会卡住"),
]
