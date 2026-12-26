# tests/mutants/usernet-tcp.py — 用户态协议栈的 TCP 和 host 一侧流 socket 的源码变异体，由 tests/mutate.py 读取

TCP = "src/usernet/tcp.c"
INPUT = "src/usernet/tcp_input.c"
OUTPUT = "src/usernet/tcp_output.c"
HDR = "include/usernet/tcp.h"
ARP = "src/usernet/arp.c"
CORE = "src/usernet/usernet.c"
STREAMS = "src/net/user_streams.c"
USER = "src/net/user.c"


def unit(test):
    def make(name, breaks, file, old, new):
        return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=[test])
    return make


tcp = unit("usernet_tcp_test")
stream = unit("user_streams_test")
link = unit("netdev_user_test")


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, suite="usernet-tcp",
                case=case)


MUTANTS = [
    # ---- 序号和环形缓冲 ----
    tcp("seq-lt-plain", "RFC 9293 3.4: sequence numbers compare modulo 2^32",
        HDR, "    return (int32_t)(a - b) < 0;", "    return a < b;"),
    tcp("seq-le-plain", "RFC 9293 3.4: sequence numbers compare modulo 2^32",
        HDR, "    return (int32_t)(a - b) <= 0;", "    return a <= b;"),
    tcp("ring-second-part", "the part past the end starts at the beginning",
        HDR, "(struct iovec){ r->mem, n - first }", "(struct iovec){ r->mem + 1, n - first }"),

    # ---- 首部和选项 ----
    tcp("header-too-short", "RFC 9293 3.1: the header has at least 5 words",
        INPUT, "    if (hdr_len < sizeof(*t) || ", "    if (hdr_len < 4 || "),
    tcp("header-past-the-end", "the header lies inside the segment",
        INPUT, " || hdr_len > whole.len) {", " || hdr_len > 60) {"),
    tcp("checksum-ignored", "RFC 9293 MUST-3: the receiver checks it",
        INPUT, "        0xffff) {\n        un_drop(un, TCP_BAD_CHECKSUM", "        0xffff && 0) {\n        un_drop(un, TCP_BAD_CHECKSUM"),
    tcp("broadcast-accepted", "RFC 9293 MUST-57: no connection with a group",
        INPUT, "    if (un_is_broadcast(ip->dst)) {", "    if (0) {"),
    tcp("mss-default", "RFC 9293 MUST-15: 536 without the option",
        INPUT, "#define DEFAULT_MSS  536", "#define DEFAULT_MSS  1460"),
    tcp("mss-zero", "a guest that says 0 would never get a byte",
        INPUT, "    if (seg->mss < MIN_MSS)\n        seg->mss = MIN_MSS;\n", ""),
    tcp("mss-above-the-mtu", "a segment must fit into a frame",
        TCP, "seg->mss < TCP_MAX_MSS ? seg->mss : TCP_MAX_MSS", "seg->mss < TCP_MAX_MSS ? seg->mss : TCP_MAX_MSS + 4"),
    tcp("unknown-option-stops", "RFC 9293 MUST-6: unknown options are skipped",
        INPUT, "            seg->wscale = value[0] < MAX_WSCALE ? value[0] : MAX_WSCALE;\n        }",
        "            seg->wscale = value[0] < MAX_WSCALE ? value[0] : MAX_WSCALE;\n        } else {\n            return;\n        }"),
    tcp("wscale-unlimited", "RFC 7323 2.3: not more than 14",
        INPUT, "value[0] < MAX_WSCALE ? value[0] : MAX_WSCALE", "value[0] & 31"),
    tcp("wscale-always-offered", "RFC 7323 2.2: only when the SYN had it",
        OUTPUT, "c->rcv_shift ? sizeof(opt) : 4", "sizeof(opt)"),
    tcp("wscale-always-used", "a guest without the option reads the field as it is",
        TCP, "seg->has_wscale ? TCP_WND_SHIFT : 0", "TCP_WND_SHIFT"),
    tcp("syn-ack-window-scaled", "RFC 7323 2.2: the window of a SYN is never scaled",
        OUTPUT, "SYN | ACK, c->rcv_wnd, opt_len", "SYN | ACK, c->rcv_wnd >> c->rcv_shift, opt_len"),
    tcp("window-not-scaled", "the guest multiplies what it reads",
        OUTPUT, "flags & RST ? 0 : c->rcv_wnd >> c->rcv_shift", "flags & RST ? 0 : c->rcv_wnd"),
    tcp("guest-window-not-scaled", "the guest has shifted what it says",
        INPUT, "(uint32_t)seg->wnd << c->snd_shift", "(uint32_t)seg->wnd"),

    # ---- 没有连接的段 ----
    tcp("reset-answered", "RFC 9293 3.10.7.1: a reset is never answered",
        INPUT, "    if (seg->rst)\n        return;\n    if (seg->has_ack)", "    if (seg->has_ack)"),
    tcp("reset-ack-wrong", "the sender accepts it only if it acknowledges the SYN",
        INPUT, "    uint32_t ack = seg->seq + seg_len(seg);", "    uint32_t ack = seg->seq + seg->len;"),
    tcp("reset-seq-zero", "a reset for an ACK takes its number",
        INPUT, "ip->src, ntohs(t->source), seg->ack, NULL);", "ip->src, ntohs(t->source), 0, NULL);"),

    # ---- 打开 ----
    tcp("syn-ack-too-early", "nobody answers for the outside before it has answered",
        TCP, "    c->stream = un->ops->connect(un->opaque, addr, dport, c, &err);\n",
        "    c->stream = un->ops->connect(un->opaque, addr, dport, c, &err);\n    c->snd_nxt = c->iss;\n    c->state = TCPS_SYN_RECEIVED;\n    c->dirty = true;\n"),
    tcp("retried-syn-opens-again", "the same SYN again means the guest is waiting",
        INPUT, "        return seg->seq != c->irs;", "        return true;"),
    tcp("new-syn-ignored", "another number means another connection",
        INPUT, "        return seg->seq != c->irs;", "        return false;"),
    tcp("time-wait-any-syn", "RFC 9293 3.6.1: only with a larger number",
        INPUT, "c->state == TCPS_TIME_WAIT && seq_lt(c->rcv_nxt, seg->seq)", "c->state == TCPS_TIME_WAIT"),
    tcp("time-wait-same-iss", "the new numbers do not overlap the old",
        TCP, "    return old && seq_lt(iss, old->snd_nxt + ISS_GAP) ? old->snd_nxt + ISS_GAP : iss;",
        "    (void)old;\n    return iss;"),
    tcp("iss-constant", "RFC 9293 MUST-8: the numbers come from a clock",
        TCP, "(uint32_t)(un->now_ms * ISS_PER_MS)", "(uint32_t)(un->now_ms * 0 + ISS_PER_MS)"),
    tcp("refused-silent", "a refused connection is a reset",
        TCP, "    tcp_abort(un, c, err == -ECONNREFUSED || err == -ECONNRESET);", "    tcp_abort(un, c, false);"),
    tcp("timeout-told", "a host that does not answer says nothing",
        TCP, " || err == -ECONNRESET || err == -ETIMEDOUT)\n        return;", " || err == -ECONNRESET)\n        return;"),
    tcp("unreachable-as-filtered", "the guest gets the same reason as the host",
        TCP, "    if (err != -ENETUNREACH && err != -EHOSTUNREACH)\n", "    if (err != -ENETUNREACH)\n"),
    tcp("own-error-silent", "a host without file descriptors says so",
        TCP, "        err = -EACCES;\n", "        ;\n"),
    tcp("quoted-seq-missing", "RFC 5927 4.1: the guest checks the number in the message",
        TCP, ".seq = htonl(c->irs),", ".seq = 0,"),
    tcp("dns-any-port", "the name server has one service",
        TCP, "ip->dst == UN_DNS && dport != DNS_PORT ? 0 : ", ""),
    tcp("table-full-evicts", "a connection in use is not touched",
        TCP, "        if (c->state == TCPS_TIME_WAIT && !c->stream &&\n            (!oldest", "        if ((!oldest"),
    tcp("table-full-newest", "the oldest makes way",
        TCP, "c->used_ms < (*oldest)->used_ms", "c->used_ms > (*oldest)->used_ms"),
    tcp("table-full-silent", "the program learns at once",
        TCP, "        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_PKT_FILTERED, 0);\n", ""),

    # ---- 哪些段可以接受 ----
    tcp("window-left-edge", "a segment from rcv_nxt on is always looked at",
        INPUT, "    if (seg->seq == c->rcv_nxt)\n        return true;\n", ""),
    tcp("window-right-edge", "RFC 9293 3.4: the end itself is outside",
        INPUT, "seq_lt(c->rcv_nxt, seg->seq) && seq_lt(seg->seq, end)", "seq_lt(c->rcv_nxt, seg->seq) && seq_le(seg->seq, end)"),
    tcp("overlap-refused", "the new part of a repeated segment counts",
        INPUT, "    return seg_len(seg) && seq_le(c->rcv_nxt, last) && seq_lt(last, end);", "    (void)last;\n    return false;"),
    tcp("unacceptable-silent", "RFC 9293 3.10.7.4: answered with an ACK",
        INPUT, "        if (seg.rst)\n            return;\n        c->ack_now = true;\n", "        if (seg.rst)\n            return;\n"),
    tcp("unacceptable-reset-answered", "a reset is never answered",
        INPUT, "        if (seg.rst)\n            return;\n        c->ack_now = true;\n", "        c->ack_now = true;\n"),
    tcp("old-data-twice", "what was received is cut off",
        INPUT, "    seg->data += old;\n", ""),
    tcp("past-the-window", "what has no room is cut off",
        INPUT, "        seg->len = room;\n        seg->fin = false;\n", "        seg->len = room;\n"),
    tcp("probe-silent", "RFC 9293 MUST-37: a probe of a closed window gets an answer",
        INPUT, "        seg->fin = false;\n        c->ack_now = true;\n", "        seg->fin = false;\n"),
    tcp("reset-anywhere", "RFC 5961 3.2: a reset has to hit the exact number",
        INPUT, "    if (seg->seq != c->rcv_nxt) {\n        c->ack_now = true;\n        return;\n    }\n    un->counters", "    un->counters"),
    tcp("reset-near-silent", "RFC 5961 3.2: a near miss gets a challenge",
        INPUT, "    if (seg->seq != c->rcv_nxt) {\n        c->ack_now = true;\n", "    if (seg->seq != c->rcv_nxt) {\n"),
    tcp("syn-resets", "RFC 5961 4.2: a SYN on a live connection gets a challenge",
        INPUT, "        c->ack_now = true;\n        return;\n    }\n    if (!seg.has_ack", "        tcp_abort(un, c, true);\n        return;\n    }\n    if (!seg.has_ack"),
    tcp("no-ack-accepted", "RFC 9293 3.10.7.4: without ACK it is dropped",
        INPUT, "    if (!seg.has_ack || !check_ack", "    if (!check_ack"),
    tcp("handshake-any-ack", "the ACK must be for the SYN",
        INPUT, "seq_lt(c->snd_una, seg->ack) && seq_le(seg->ack, c->snd_nxt)", "seq_le(seg->ack, c->snd_nxt)"),
    tcp("ack-too-old", "RFC 5961 5.2: an ACK from long ago is forged",
        INPUT, "seq_le(c->snd_una - c->snd_wnd_max, seg->ack) && ", ""),
    tcp("ack-of-the-future", "RFC 9293 3.10.7.4: nothing was sent there",
        INPUT, "c->snd_wnd_max, seg->ack) && seq_le(seg->ack, c->snd_nxt)", "c->snd_wnd_max, seg->ack) && seq_le(seg->ack, c->snd_nxt + 1)"),
    tcp("ack-of-the-future-silent", "the guest gets the right number",
        INPUT, "seg->ack, c->snd_una, c->snd_nxt);\n    c->ack_now = true;\n", "seg->ack, c->snd_una, c->snd_nxt);\n"),
    tcp("out-of-order-taken", "data after a gap must not be put in its place",
        INPUT, "    if ((seg.len || seg.fin) && seg.seq != c->rcv_nxt) {", "    if (0) {"),
    tcp("out-of-order-silent", "RFC 5681 4.2: the guest learns of the gap at once",
        INPUT, "        un_drop(un, TCP_OUT_OF_ORDER, \"seq %u, want %u\", seg.seq, c->rcv_nxt);\n        c->ack_now = true;\n",
        "        un_drop(un, TCP_OUT_OF_ORDER, \"seq %u, want %u\", seg.seq, c->rcv_nxt);\n"),

    # ---- 状态 ----
    tcp("fin-not-counted", "a FIN takes one number",
        INPUT, "    c->fin_received = true;\n    c->rcv_nxt++;\n", "    c->fin_received = true;\n"),
    tcp("fin-ack-ignored", "FIN-WAIT-1 ends with the ACK of the FIN",
        INPUT, "        tcp_set_state(un, c, TCPS_FIN_WAIT_2);\n", "        ;\n"),
    tcp("closing-as-time-wait", "both closed at once, the FIN here is not acknowledged",
        INPUT, "        tcp_set_state(un, c, TCPS_CLOSING);\n", "        tcp_set_state(un, c, TCPS_TIME_WAIT);\n"),
    tcp("closing-forever", "CLOSING ends with the ACK of the FIN",
        INPUT, "    else if (c->state == TCPS_CLOSING)\n        tcp_set_state(un, c, TCPS_TIME_WAIT);\n", ""),
    tcp("last-ack-forever", "LAST-ACK ends with the ACK of the FIN",
        INPUT, "        tcp_set_state(un, c, TCPS_CLOSED);\n", "        ;\n"),
    tcp("last-ack-any-ack", "only the ACK of the FIN ends it",
        INPUT, "    bool fin = c->fin_sent && seg->ack == c->snd_nxt;", "    bool fin = c->fin_sent;"),
    tcp("close-wait-fin-wait", "the side that closes second waits for the last ACK only",
        OUTPUT, "c->state == TCPS_ESTABLISHED ? TCPS_FIN_WAIT_1 : TCPS_LAST_ACK", "TCPS_FIN_WAIT_1"),
    tcp("time-wait-not-restarted", "RFC 9293 3.10.7.4: a repeated FIN restarts the 2 MSL",
        INPUT, "        if (c->state == TCPS_TIME_WAIT && seg.fin)\n            c->used_ms = un->now_ms;\n", ""),
    tcp("time-wait-short", "2 MSL",
        TCP, "#define TIME_WAIT_MS     60000", "#define TIME_WAIT_MS     6000"),

    # ---- 接收窗口 ----
    tcp("window-stays-open", "the outside does not read, the guest must stop",
        INPUT, "    c->rcv_wnd -= seg->len;\n", "    c->rcv_wnd -= seg->len / 2;\n"),
    tcp("window-never-reopens", "the outside reads again",
        OUTPUT, "        c->rcv_wnd = space;\n        c->ack_now = true;\n", "        c->ack_now = false;\n"),
    tcp("window-update-silent", "the guest waits for the news",
        OUTPUT, "        c->rcv_wnd = space;\n        c->ack_now = true;\n", "        c->rcv_wnd = space;\n"),
    tcp("window-silly", "RFC 9293 MUST-39: the window moves by a segment",
        OUTPUT, "    if (space - c->rcv_wnd >= c->snd_mss || ", "    if (space > c->rcv_wnd || "),
    tcp("ack-per-segment", "RFC 9293 MUST-58: one ACK for a batch",
        INPUT, "        process_text(c, &seg);\n", "        process_text(c, &seg), tcp_output(un, c);\n"),

    # ---- 发送窗口 ----
    tcp("window-of-the-guest-ignored", "RFC 9293 3.8.6: not beyond the window",
        OUTPUT, "    uint32_t n = unsent < usable ? unsent : usable;", "    uint32_t n = usable ? unsent : 0;"),
    tcp("window-shrinks-underflow", "a window may shrink below what is in flight",
        OUTPUT, "c->snd_wnd > in_flight ? c->snd_wnd - in_flight : 0", "c->snd_wnd - in_flight"),
    tcp("old-window-used", "RFC 9293 3.10.7.4: SND.WL1 and SND.WL2 guard it",
        INPUT, "    if (seq_lt(seg->ack, c->snd_una) ||\n        !(", "    if (seq_lt(seg->ack, c->snd_una - (1u << 30)) ||\n        !(1 || "),
    tcp("small-window-used", "RFC 9293 MUST-38: sender side silly window avoidance",
        OUTPUT, "    if (n == unsent)  ", "    if (n)  "),
    tcp("small-buffer-waits", "rule (3): half of the largest window is enough",
        OUTPUT, "    if (n && n >= c->snd_wnd_max / 2) ", "    if (0) "),
    tcp("override-missing", "rule (4): somebody has to move at last",
        OUTPUT, "        c->override_ms = un->now_ms + OVERRIDE_MS;\n", "        ;\n"),
    tcp("override-deadline-missing", "nobody would wake up",
        TCP, "            d = c->override_ms;\n", "            ;\n"),
    tcp("fin-past-the-window", "a FIN needs room in the window too",
        OUTPUT, "end == c->tx.len && end < c->snd_wnd", "end == c->tx.len"),
    tcp("fin-before-the-data", "the FIN is the last thing",
        OUTPUT, "c->eof && end == c->tx.len && ", "c->eof && "),
    tcp("push-missing", "RFC 9293 MUST-61: the last segment carries PSH",
        OUTPUT, "len && off + len == c->tx.len ? PSH : 0", "0"),

    # ---- 网线满了 ----
    tcp("refused-counts-as-sent", "a segment that did not leave was not sent",
        OUTPUT, "        if (!send_segment(un, c, flags, off, len))\n            return false;\n", "        send_segment(un, c, flags, off, len);\n"),
    tcp("refused-ack-forgotten", "the guest waits for this ACK",
        OUTPUT, "    if (!transmit(un, &p, &e, c->snd_nxt, c->rcv_nxt, flags | ACK,", "    c->ack_now = false;\n    if (!transmit(un, &p, &e, c->snd_nxt, c->rcv_nxt, flags | ACK,"),
    tcp("refused-reset-forgotten", "a reset waits for the link too",
        OUTPUT, "        if (!send_segment(un, c, RST, 0, 0))\n            return false;\n", "        send_segment(un, c, RST, 0, 0);\n"),
    tcp("full-link-unfair", "every connection gets its turn",
        TCP, "        if (un->link_full)\n            return;\n", "        if (un->link_full) {\n            un->next_conn = i;\n            return;\n        }\n"),
    tcp("unresolved-counts-as-sent", "only one packet waits for ARP",
        ARP, "        arp_refresh(un, e);\n    return e->resolved;", "        arp_refresh(un, e);\n    return true;"),
    tcp("unresolved-not-asked", "nobody else asks for the MAC",
        ARP, "    if (!e->resolved)\n        arp_refresh(un, e);\n", ""),

    # ---- 和 host 之间 ----
    tcp("shutdown-before-the-data", "the FIN of the guest is behind its data",
        TCP, "    if (c->fin_received && !c->rx.len && !c->shut) {", "    if (c->fin_received && !c->shut) {"),
    tcp("half-close-ends-both", "after its FIN the guest still receives",
        TCP, "        un->ops->shutdown(c->stream);\n        c->shut = true;\n", "        un->ops->shutdown(c->stream);\n        c->shut = c->eof = true;\n"),
    tcp("error-as-the-end", "truncated content must not look complete",
        TCP, "            return false;\n        else if (n == 0)", "            c->eof = true;\n        else if (n == 0)"),
    tcp("guest-reset-as-the-end", "the outside learns that the guest gave up",
        TCP, "    hang_up(un, c, true);\n    tcp_set_state", "    hang_up(un, c, false);\n    tcp_set_state"),
    tcp("read-before-the-handshake", "the guest may have lost interest",
        TCP, " && c->state != TCPS_SYN_RECEIVED) {\n        c->used_ms", ") {\n        c->used_ms"),
    tcp("socket-kept", "both ends are over, the socket goes back",
        TCP, "    if (c->stream && c->eof && c->shut)\n        hang_up(un, c, false);\n", ""),

    # ---- 时限 ----
    tcp("idle-short", "RFC 5382 REQ-5: not less than 2 hours and 4 minutes",
        TCP, "(124ull * 60 * 1000)", "(60ull * 60 * 1000)"),
    tcp("connecting-as-idle", "RFC 5382 REQ-5: 4 minutes for one that is not open",
        TCP, "    if (c->state == TCPS_LISTEN || c->state == TCPS_SYN_RECEIVED)\n        return c->used_ms + CONNECTING_MS;\n", ""),
    tcp("idle-guest-not-told", "both ends learn of it",
        TCP, "tcp_abort(un, c, c->state != TCPS_LISTEN && c->state != TCPS_CLOSED);", "tcp_abort(un, c, false);"),
    tcp("deadline-missing", "somebody must wake up for TIME-WAIT",
        CORE, "un_reasm_deadline(un), un_tcp_deadline(un) }", "un_reasm_deadline(un) }"),
    tcp("destroy-as-the-end", "what was not finished must not look finished",
        TCP, "        hang_up(un, un->conns[i], true);", "        hang_up(un, un->conns[i], false);"),

    # ---- host 的流 socket ----
    stream("stream-error-ignored", "a failed connect is not a connection",
           STREAMS, "        s->connected = !err;\n        usernet_conn_connected(us->stack, s->conn, -err);", "        s->connected = true;\n        usernet_conn_connected(us->stack, s->conn, 0);"),
    stream("stream-registered-first", "a socket that is not connecting reports EPOLLHUP",
           STREAMS, "EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET", "EPOLLIN | EPOLLRDHUP | EPOLLET"),
    stream("stream-no-sigpipe-guard", "a broken connection must not end the VMM",
           STREAMS, "&msg, MSG_NOSIGNAL", "&msg, 0"),
    stream("stream-shutdown-both", "the other direction stays open",
           STREAMS, "SHUT_WR", "SHUT_RDWR"),
    stream("stream-reset-as-fin", "the outside sees that it was cut off",
           STREAMS, "    if (reset && setsockopt", "    if (0 && reset && setsockopt"),
    link("full-link-not-watched", "the stack goes on when there is room",
         USER, "    else if (!u->full && evl_mod(u->loop, u->fd, EPOLLIN | EPOLLOUT) == VMM_OK)\n        u->full = true;\n", ""),

    # ---- 在 guest 里 ----
    e2e("guest-half-close-lost", "the outside waits for the end",
        STREAMS, "    shutdown(s->fd, SHUT_WR);\n", "    (void)s;\n", "一个字节也不发就关闭，外面读到头"),
    e2e("guest-reset-lost", "the outside learns that nobody reads any more",
        TCP, "    hang_up(un, c, true);\n    tcp_set_state", "    tcp_set_state", "外面用 RST 断开，guest 得知；guest 中途不要了，外面也得知"),
    e2e("guest-refused-as-unreachable", "the same error as without the VMM",
        TCP, "    if (err == -ECONNREFUSED || err == -ECONNRESET || err == -ETIMEDOUT)\n        return;\n", "", "连不上时 guest 看到的错误和 VMM 所在的主机直接连接时一样"),
    e2e("guest-answered-too-early", "nobody answers for the outside",
        STREAMS, "    if (evl_add(us->loop, s->fd,", "    usernet_conn_connected(us->stack, c, 0);\n    if (evl_add(us->loop, s->fd,", "外面没有回应时，协议栈没有替它答应"),
    e2e("guest-socket-kept", "a finished connection gives its socket back",
        TCP, "    if (c->stream && c->eof && c->shut)\n        hang_up(un, c, false);\n", "", "都关闭之后 host 的 socket 一个不剩"),
    e2e("guest-checksum-wrong", "Linux drops what does not add up",
        OUTPUT, "    t->check = (uint16_t)~un_sum(sum, t, p->len);", "    t->check = (uint16_t)(~un_sum(sum, t, p->len) + (p->len > 1000));", "tcpdump 读得懂每一段，协议栈算的校验和都对"),
    e2e("guest-edge-lost", "an event is reported once, nobody may forget it",
        TCP, "    c->readable = c->writable = c->dirty = true;\n}\n\n/* 读写", "    c->dirty = true;\n}\n\n/* 读写", "条连接同时下载，每一条的内容都对"),
]
