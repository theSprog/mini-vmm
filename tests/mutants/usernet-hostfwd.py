# tests/mutants/usernet-hostfwd.py — 端口转发：协议栈主动打开的连接、外面先来的 UDP 流、监听的 socket、规则和 monitor 命令的源码变异体，由 tests/mutate.py 读取

TCP = "src/usernet/tcp.c"
INPUT = "src/usernet/tcp_input.c"
OUTPUT = "src/usernet/tcp_output.c"
RECOVERY = "src/usernet/tcp_recovery.c"
FLOW = "src/usernet/flow.c"
ARP = "src/usernet/arp.c"
STACK = "include/usernet/stack.h"
FORWARD = "src/net/user_forward.c"
STREAMS = "src/net/user_streams.c"
SOCK = "src/net/user_sockets.c"
USER = "src/net/user.c"
MONITOR = "src/net/user_monitor.c"
OPTS = "src/opts.c"
LOOP = "src/io/event_loop.c"
NEIGH = "src/usernet/neigh.c"


def unit(test):
    def make(name, breaks, file, old, new):
        return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=[test])
    return make


acc = unit("usernet_accept_test")
fwd = unit("usernet_forward_test")
port = unit("user_forward_test")
user = unit("netdev_user_test")
netdev = unit("netdev_test")
opts = unit("opts_test")
loop = unit("event_loop_test")


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new,
                suite="usernet-hostfwd", case=case)


MUTANTS = [
    # ---- SYN-SENT ----
    acc("syn-with-ack-bit", "RFC 9293 3.10.7.3: the first segment has no ACK",
        OUTPUT, "c->state == TCPS_SYN_SENT ? SYN : SYN | ACK;", "SYN | ACK;"),
    acc("syn-offers-nothing", "only what the SYN offers can be used",
        TCP, "    c->sack_ok = c->ts_ok = true;\n", ""),
    acc("syn-without-scale", "RFC 7323 2.2: both SYNs must have the option",
        TCP, "    c->rcv_shift = TCP_WND_SHIFT;\n    c->sack_ok", "    c->sack_ok"),
    acc("answer-not-taken", "what the guest does not offer must not be used",
        INPUT, "    tcp_take_syn(c, seg);\n    if (seg->has_ack) {", "    c->irs = seg->seq;\n    c->rcv_nxt = seg->seq + 1;\n    if (seg->has_ack) {"),
    acc("syn-ack-window-shifted", "RFC 7323 2.2: the window of a SYN is never scaled",
        INPUT, "    if (seg->syn)\n        return seg->wnd;\n", ""),
    acc("answer-not-acknowledged", "RFC 9293 3.10.7.3: ESTABLISHED sends an ACK",
        INPUT, "        establish(un, c, seg);\n        c->ack_now = true;\n", "        establish(un, c, seg);\n"),
    acc("syn-ack-data-counted", "bytes nobody stored must not be acknowledged",
        INPUT, "        c->ack_now = true;\n    } else {                            /*", "        c->ack_now = true;\n        c->rcv_nxt += seg->len;\n    } else {                            /*"),
    acc("old-ack-accepted", "RFC 9293 3.10.7.3: SEG.ACK =< ISS is not acceptable",
        INPUT, "!(seq_lt(c->iss, seg->ack) && seq_le(seg->ack, c->snd_nxt))", "!seq_le(seg->ack, c->snd_nxt)"),
    acc("future-ack-accepted", "RFC 9293 3.10.7.3: SEG.ACK > SND.NXT is not acceptable",
        INPUT, "!(seq_lt(c->iss, seg->ack) && seq_le(seg->ack, c->snd_nxt))", "!seq_lt(c->iss, seg->ack)"),
    acc("old-connection-not-reset", "RFC 9293 3.5.1 figure 9: the guest must forget it",
        INPUT, "        if (!seg->rst)\n            tcp_send_rst(un, c->peer", "        if (0)\n            tcp_send_rst(un, c->peer"),
    acc("reset-answered", "RFC 9293 3.10.7.3: never a RST for a RST",
        INPUT, "        if (!seg->rst)\n            tcp_send_rst(un, c->peer", "        if (1)\n            tcp_send_rst(un, c->peer"),
    acc("refusal-ignored", "the client must not wait for nobody",
        INPUT, "        tcp_abort(un, c, false);\n        return;\n    }\n    if (seg->rst || !seg->syn) {", "        return;\n    }\n    if (seg->rst || !seg->syn) {"),
    acc("blind-reset-taken", "RFC 9293 3.10.7.3: a RST needs an ACK here",
        INPUT, "    if (seg->rst && seg->has_ack) {     /*", "    if (seg->rst) {     /*"),
    acc("simultaneous-open-as-answer", "a SYN alone does not acknowledge ours",
        INPUT, "        tcp_set_state(un, c, TCPS_SYN_RECEIVED);\n        c->rxt_now = true;\n", "        establish(un, c, seg);\n"),
    acc("simultaneous-open-silent", "the guest waits for the SYN,ACK",
        INPUT, "        tcp_set_state(un, c, TCPS_SYN_RECEIVED);\n        c->rxt_now = true;\n", "        tcp_set_state(un, c, TCPS_SYN_RECEIVED);\n"),
    acc("simultaneous-syn-ack-ignored", "its SYN,ACK carries the ACK we wait for",
        INPUT, "        if (!seg.has_ack) {\n", "        if (1) {\n"),
    acc("simultaneous-syn-ack-shifted", "the window of a SYN,ACK is not scaled",
        INPUT, "        seg.wnd = (uint16_t)(seg.wnd >> c->snd_shift);\n", ""),
    acc("not-counted-as-inbound", "the report tells who started it",
        TCP, "    c->inbound = true;\n", ""),

    # ---- SYN 丢了，guest 不回答 ----
    acc("syn-sent-once", "a lost SYN is sent again",
        OUTPUT, "        return (c->snd_nxt != c->iss && !c->rxt_now) || send_syn(un, c);", "        return (c->snd_nxt != c->iss && (!c->rxt_now || c->state == TCPS_SYN_SENT)) || send_syn(un, c);"),
    acc("ambiguous-sample", "RFC 6298 3: which SYN was answered is unknown",
        RECOVERY, "    if (c->syn_lost && !c->ts_ok)\n        c->rtt_timing = false;\n", ""),
    acc("silence-remembered", "the answer ends the silence",
        RECOVERY, "    c->silent_since_ms = 0;\n    c->high_rxt", "    c->high_rxt"),
    acc("silent-guest-told", "there is nobody to tell",
        TCP, "c->state != TCPS_SYN_SENT &&\n", "1 &&\n"),
    acc("waits-like-an-open-one", "a guest that never answers is given up after 4 minutes",
        "include/usernet/tcp.h", "c->state == TCPS_LISTEN || c->state == TCPS_SYN_SENT || ", "c->state == TCPS_LISTEN || "),

    # ---- 不知道 guest 的 MAC ----
    acc("mac-asked-once", "nothing else reminds us to ask again",
        TCP, "        if (c && c->mac_at_ms && c->mac_at_ms < d)\n            d = c->mac_at_ms;\n", ""),
    acc("mac-never-given-up", "nobody has that address",
        OUTPUT, "        if (un_neigh_failed(un, c->guest))\n            tcp_abort(un, c, false);\n",
        ""),
    acc("mac-given-up-at-once", "the guest has 5 seconds to answer",
        NEIGH, "e->requested && un->now_ms - e->asked_ms >= NEIGH_GIVE_UP_MS;", "e->requested;"),
    acc("mac-failure-remembered", "the next client gets 5 seconds of its own",
        NEIGH, "    if (!e->requested || (!e->resolved && un->now_ms - e->requested_ms >= NEIGH_GIVE_UP_MS))",
        "    if (!e->requested)"),
    acc("mac-timer-busy", "a deadline that has passed must move",
        TCP, "        if (ask_mac)                    /* 还要不要再等，由接下来的 usernet_flush 决定 */\n            c->mac_at_ms = 0;\n", ""),
    acc("reset-waits-for-mac", "nobody has to be told",
        OUTPUT, "c->rst_now = un_neigh_ready(un, c->guest) && !send_segment",
        "c->rst_now = !send_segment"),

    # ---- 接受一条连接 ----
    acc("client-loopback-shown", "127.0.0.1 is the guest itself",
        STACK, "    return un_is_outside(addr) ? addr : un_gateway_for(addr);", "    return addr;"),
    acc("client-always-gateway", "the guest may want to know who it is",
        STACK, "    return un_is_outside(addr) ? addr : un_gateway_for(addr);",
        "    return un_gateway_for(addr);"),
    acc("same-tuple-twice", "the guest tells connections apart by it",
        TCP, "    while (tuple_used(un, c))\n        c->peer_port = un_next_port(c->peer_port);\n", ""),
    acc("next-port-is-zero", "0 is no port",
        STACK, "port < 1024 || port == UINT16_MAX ? 1024 : port + 1", "port + 1"),
    acc("read-early", "the guest may refuse, the bytes would be lost",
        TCP, "    if (c->stream && !tcp_opening(c)) {", "    if (c->stream && c->state != TCPS_LISTEN && c->state != TCPS_SYN_RECEIVED) {"),

    # ---- UDP ----
    fwd("clients-mixed-up", "each client has its own port in the guest's eyes",
        FLOW, "f->outside_port == port && addr_equal(f->outside, addr))",
        "addr_equal(f->outside, addr))"),
    fwd("client-address-ignored", "two hosts may use the same port",
        FLOW, "f->outside_port == port && addr_equal(f->outside, addr))",
        "f->outside_port == port)"),
    fwd("two-forwards-mixed-up", "a client may talk to two forwarded ports",
        FLOW, "        if (f->socket == s && f->inbound && f->outside", "        if (f->socket && f->inbound && f->outside"),
    fwd("answer-through-new-socket", "the client would not recognise it",
        FLOW, "ip->protocol == IPPROTO_UDP ? flow_find_inbound(un, ip->src, id, ip->dst, port) : NULL;",
        "NULL;\n    (void)flow_find_inbound;"),
    fwd("answer-to-wrong-port", "the port the guest sees may be another one",
        FLOW, "        d->port = f->outside_port;\n", "        d->port = port;\n"),
    fwd("answer-from-any-address", "the client asked a certain address of the host",
        FLOW, "        d->local = f->local;\n", ""),
    fwd("same-peer-twice", "the guest's answers could not be told apart",
        FLOW, "            peer_port = un_next_port(peer_port);\n", "            break;\n"),
    fwd("wrong-port-shown", "the guest answers to what it saw",
        FLOW, "    seen.port = f->peer_port;\n", ""),
    fwd("guests-own-flow-inbound", "what the guest starts has a mapping of its own",
        FLOW, "        if (f->socket && !f->inbound && f->id == key->id",
        "        if (f->socket && f->id == key->id"),
    fwd("error-about-anybody", "only a client that asked can be gone",
        FLOW, "    if (!f) {\n        un_drop(un, FLOW_BAD_DATA, \"an error about nothing the guest sent\");\n        return;\n    }\n",
        "    if (!f)\n        f = &un->flows[0];\n"),
    fwd("error-wrong-port", "the guest looks for the port it knows",
        FLOW, "    seen.about.port = f->peer_port;\n", ""),
    fwd("expiry-closes-the-port", "the next client comes to the same port",
        FLOW, "    if (!f->inbound)\n        un->ops->close(f->socket);", "    un->ops->close(f->socket);"),
    fwd("closed-port-remembered", "the socket does not exist any more",
        FLOW, "        if (un->flows[i].inbound && un->flows[i].socket == s)\n            flow_close(un, &un->flows[i]);\n", "        (void)s;\n"),
    fwd("loopback-always", "host-loopback=off protects services of the host",
        FLOW, "un_is_gateway(dst) && un->host_loopback", "un_is_gateway(dst)"),
    fwd("loopback-blocks-answers", "an answer to a client is not a new connection",
        FLOW, "        d->addr = f->outside;\n",
        "        d->addr = un->host_loopback ? f->outside : nobody;\n"),

    # ---- 规则 ----
    port("rule-default-everybody", "a forward is open to this host only unless asked for",
         FORWARD, "{ .addr = INADDR_LOOPBACK, .guest", "{ .addr = INADDR_ANY, .guest"),
    port("rule-port-too-big", "65536 is no port",
         FORWARD, "v < 1 || v > UINT16_MAX || *stop", "v < 1 || *stop"),
    port("rule-port-zero", "0 is no port",
         FORWARD, "v < 1 || v > UINT16_MAX", "v > UINT16_MAX"),
    port("rule-port-signed", "strtoul takes signs and spaces",
         FORWARD, "    if (colon[1] < '0' || colon[1] > '9')\n        return false;\n", ""),
    port("rule-rest-ignored", "what follows a port is a mistake",
         FORWARD, " || *stop != end)", ")"),
    port("rule-any-guest", "the guest has an address of the user network",
         FORWARD, "        if (usernet_is_guest(addr_v4(r->guest)))\n", "        if (1)\n"),

    # ---- 监听的 socket ----
    port("no-reuse", "the port is free although old connections are in TIME-WAIT",
         FORWARD, "        setsockopt(f->listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0 ||\n", "        !on ||\n"),
    port("full-table-hangs", "a client nobody serves is cut off",
         STREAMS, "        if (!s->conn)\n            user_stream_hangup(s, true);\n", ""),
    port("out-of-descriptors-busy", "epoll would report the waiting client all the time",
         FORWARD, "            evl_mod(f->us->loop, fd, 0);\n", ""),
    port("never-resumed", "a descriptor is free again",
         STREAMS, "    close(s->fd);\n    user_forward_resume(s->us);\n", "    close(s->fd);\n"),
    port("remove-by-port-only", "two addresses may have the same port",
         FORWARD, "f->rule.protocol != r->protocol || f->rule.addr != r->addr || ", "f->rule.protocol != r->protocol || "),
    port("remove-any-protocol", "TCP and UDP ports are different things",
         FORWARD, "f->rule.protocol != r->protocol || f->rule.addr", "f->rule.addr"),
    port("remove-keeps-listening", "nobody can connect any more",
         FORWARD, "            evl_del(f->us->loop, f->listen_fd);\n        close(f->listen_fd);\n", "            evl_del(f->us->loop, f->listen_fd);\n"),
    port("udp-source-lost", "the answer leaves from where the question went",
         SOCK, "    d.local = local_address(&msg);\n", "    (void)local_address;\n"),
    port("udp-source-not-set", "the kernel would choose another address",
         SOCK, "    if (!addr_is_none(d->local))\n        put_cmsg(",
         "    if (0)\n        put_cmsg("),
    port("udp-errors-off", "a client that is gone is reported",
         SOCK, "s->fd >= 0 && setsockopt(s->fd, IPPROTO_IP, IP_RECVERR, &on, sizeof(on)) == 0 &&\n        setsockopt(s->fd, IPPROTO_IP, IP_PKTINFO", "s->fd >= 0 &&\n        setsockopt(s->fd, IPPROTO_IP, IP_PKTINFO"),

    # ---- 启动选项和别的线程 ----
    user("job-not-announced", "the thread of the stack sleeps in epoll_wait",
         USER, "    if (write(u->job_fd, &one, sizeof(one)) != sizeof(one))", "    if (!one)"),
    user("jobs-reversed", "remove after add must stay in this order",
         USER, "    for (tail = &u->jobs; *tail; tail = &(*tail)->next)\n        ;\n    *tail = j;\n", "    tail = &u->jobs;\n    j->next = *tail;\n    *tail = j;\n"),
    user("jobs-dropped-at-the-end", "somebody waits for each of them",
         USER, "    for (u = g_users; u; u = u->next)\n        run_jobs(u);\n", "    (void)u;\n"),
    user("job-without-flush", "what it changed may need a segment or a timer",
         USER, "    run_jobs(u);\n    user_flush(u);\n", "    run_jobs(u);\n"),
    user("any-of-several", "a command without a name must not pick one",
         USER, "        return g_users && !g_users->next ? g_users : NULL;", "        return g_users;"),
    user("forward-failure-ignored", "the user asked for that port",
         USER, "    r = open_forwards(u, nd);\n", "    r = open_forwards(u, nd);\n    r = VMM_OK;\n"),
    user("loopback-option-ignored", "the user asked for protection",
         USER, "    usernet_set_host_loopback(u->stack, nd->user_opts.host_loopback);\n", ""),
    netdev("too-many-forwards", "the array has an end",
           USER, "        if (i == NETDEV_MAX_FORWARDS) {", "        if (i == NETDEV_MAX_FORWARDS + 1) {"),
    opts("every-key-repeats", "the second one would be ignored silently",
         OPTS, "            if (!repeats && opts_get_nth", "            if (0 && opts_get_nth"),
    opts("no-key-repeats", "one property for each forward",
         OPTS, "            if (!repeats && opts_get_nth", "            if (opts_get_nth"),
    opts("literal-dots", "the mark is not part of the key",
         OPTS, "    if (*repeats)\n        n -= 3;\n", "    if (*repeats && strcmp(allowed, key))\n        n -= 3;\n"),
    loop("stop-remembered", "a loop started again must run",
         LOOP, "    if (read(l->stop_fd, &one, sizeof(one)) != sizeof(one))", "    if (0)"),

    # ---- 真的 guest ----
    e2e("guest-wrong-client", "the guest sees the address of the client",
        TCP, "    c->peer = un_outside_address(from);\n", "    c->peer = addr_v4(UN_GATEWAY);\n    (void)from;\n",
        "guest 看到的客户端：host 自己是 "),
    e2e("guest-open-to-all", "a forward is open to this host only unless asked for",
        FORWARD, "{ .addr = INADDR_LOOPBACK, .guest", "{ .addr = INADDR_ANY, .guest",
        "没有写监听地址的转发只对本机开放，别的机器被拒绝"),
    e2e("guest-refusal-hidden", "a client of a port nobody listens on is cut off",
        INPUT, "        tcp_abort(un, c, false);\n        return;\n    }\n    if (seg->rst || !seg->syn) {", "        return;\n    }\n    if (seg->rst || !seg->syn) {",
        "guest 里没有人监听：host 的内核先替我们接受了连接，随后它被断开"),
    e2e("guest-udp-one-client", "each client gets its own answer",
        FLOW, "f->outside_port == port && addr_equal(f->outside, addr))",
        "addr_equal(f->outside, addr))",
        "UDP：三个客户端同时发问，各自得到自己的回答；回答从客户端用的那个地址发出"),
    e2e("guest-remove-does-nothing", "hostfwd_remove closes the port",
        MONITOR, "user_forward_parse_host, netdev_user_forward_remove);", "user_forward_parse_host, netdev_user_forward_add);",
        "撤掉转发：新的连接被拒绝，已经建立的那一条继续把话说完"),
    e2e("guest-add-reason-lost", "the reply says why it failed",
        MONITOR, "    c->ok = c->forward(u, &c->rule) == VMM_OK;\n", "    c->ok = c->forward(u, &c->rule) == VMM_OK;\n    c->why[0] = '\\0';\n",
        "运行时加一条转发马上能用；端口已被占用、写错的规则报告原因"),
    e2e("guest-sockets-kept", "a client that left gives its socket back",
        STREAMS, "    close(s->fd);\n    user_forward_resume(s->us);\n", "    if (!s->connected || !s->conn)\n        close(s->fd);\n    user_forward_resume(s->us);\n",
        "客户端都走了之后，host 的 socket 一个不多，协议栈没有收到坏包"),
    e2e("guest-reaches-loopback", "host-loopback=off protects services of the host",
        FLOW, "un_is_gateway(dst) && un->host_loopback", "un_is_gateway(dst)",
        "host-loopback=off：guest 碰不到只在回环地址上的服务，host 网卡地址上的服务和端口转发照常"),
    e2e("guest-syn-options-lost", "the SYN offers what the stack can do",
        TCP, "    c->sack_ok = c->ts_ok = true;\n", "",
        "tcpdump 读得懂协议栈主动发出的 SYN 和之后的每一段，校验和都对"),
]
