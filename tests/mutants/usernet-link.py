# tests/mutants/usernet-link.py — 用户态协议栈（以太网、ARP、IPv4、ICMP echo）、--netdev user 和 pcap 的源码变异体，由 tests/mutate.py 读取

ETH = "src/usernet/eth.c"
ARP = "src/usernet/arp.c"
IP = "src/usernet/ip.c"
ICMP = "src/usernet/icmp.c"
CORE = "src/usernet/usernet.c"
USER = "src/net/user.c"
PCAP = "src/net/pcap.c"
NETDEV = "src/net/netdev.c"
NEIGH = "src/usernet/neigh.c"
IPV4 = "src/usernet/ipv4.c"


def stack(name, breaks, file, old, new):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=["usernet_test"])


def frag(name, breaks, file, old, new):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=["usernet_frag_test"])


def netdev(name, breaks, file, old, new):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=["netdev_test"])


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, suite="usernet-link",
                case=case)


MUTANTS = [
    # ---- 校验和和包缓冲 ----
    stack("carry-lost", "RFC 1071: carries out of the top bit are added back",
          CORE, "    while (sum >> 16)\n        sum = (sum & 0xffff) + (sum >> 16);\n", ""),
    stack("odd-byte-ignored", "RFC 1071: an odd last byte is padded with zero",
          CORE, "    if (len) {  ", "    if (0) {  "),

    # ---- 以太网 ----
    stack("too-long-accepted", "a frame longer than the MTU allows is dropped",
          ETH, "!eth || frame_len > USERNET_FRAME_MAX", "!eth"),
    stack("any-destination", "a frame to another address is not for the gateway",
          ETH, "    if (memcmp(eth->h_dest, un_gateway_mac, ETH_ALEN) &&\n", "    if (0 &&\n"),
    stack("broadcast-ignored", "ARP requests come as broadcasts",
          ETH, "        memcmp(eth->h_dest, un_broadcast_mac, ETH_ALEN) && !is", "        !is"),
    stack("group-source", "a group address is no source",
          ETH, "    if (is_multicast(eth->h_source)) {", "    if (0) {"),
    stack("not-padded", "a frame has at least 60 bytes",
          ETH, "    if (p->len < ETH_ZLEN) {", "    if (0) {"),
    stack("full-not-counted", "a frame the guest did not take is counted",
          ETH, "    if (un->link_full)\n        un_drop", "    if (0)\n        un_drop"),

    # ---- ARP ----
    stack("arp-any-hardware", "RFC 826: do I have the hardware type",
          ARP, "ntohs(a->hdr.ar_hrd) != ARPHRD_ETHER || ", ""),
    stack("arp-any-protocol", "RFC 826: do I speak the protocol",
          ARP, " || ntohs(a->hdr.ar_pro) != ETH_P_IP ||", " ||"),
    stack("arp-hlen", "the hardware address has 6 bytes",
          ARP, "a->hdr.ar_hln != ETH_ALEN || ", ""),
    stack("arp-plen", "the protocol address has 4 bytes",
          ARP, " || a->hdr.ar_pln != 4) {", ") {"),
    stack("arp-group-sender", "a group address must not enter the table",
          ARP, "    if (a->sender_mac[0] & 1) {", "    if (0) {"),
    stack("arp-gateway-taken", "nobody else may claim the address of the gateway",
          ARP, "    if (un_is_local(sender)) {", "    if (0) {"),
    stack("arp-foreign-sender", "only hosts of this network enter the table",
          ARP, "    if (has_address && !un_is_peer(sender)) {", "    if (0) {"),
    stack("arp-answers-for-others", "RFC 826: am I the target protocol address",
          ARP, "    if (un_is_local(target) && ntohs(a->hdr.ar_op)", "    if (ntohs(a->hdr.ar_op)"),
    stack("arp-answers-replies", "RFC 826: only a request is answered",
          ARP, "    if (un_is_local(target) && ntohs(a->hdr.ar_op) == ARPOP_REQUEST)",
          "    if (un_is_local(target))"),
    stack("arp-no-update", "RFC 826: a known sender is updated whoever the target is",
          ARP, "    if (has_address)\n        un_neigh_learn(",
          "    if (has_address && un_is_local(target))\n        un_neigh_learn("),
    stack("arp-learns-everybody", "RFC 826: an unknown sender is added only if it asks for me",
          ARP, "a->sender_mac, un_is_local(target));", "a->sender_mac, true);"),
    stack("arp-learns-probe", "RFC 5227: a probe has no address to learn",
          ARP, "    if (has_address)\n        un_neigh_learn(",
          "    if (1)\n        un_neigh_learn("),
    stack("arp-waiting-lost", "RFC 1122 2.3.2.2: the saved packet goes out with the answer",
          NEIGH, "        send_to(un, e, &e->waiting);\n", ""),
    stack("arp-waiting-twice", "a saved packet goes out once",
          NEIGH, "        e->has_waiting = false;\n        send_to", "        send_to"),
    stack("arp-keeps-oldest", "RFC 1122 2.3.2.2: the latest packet is the one to keep",
          NEIGH, "    if (e->has_waiting)\n        un_drop(un, NEIGH_UNRESOLVED, \"a newer packet to %s waits\", ADDR_TEXT(e->ip));\n",
          "    if (e->has_waiting) {\n        un_drop(un, NEIGH_UNRESOLVED, \"kept\");\n        return;\n    }\n"),
    stack("arp-flood", "RFC 1122 2.3.2.1: at most one request per second",
          NEIGH, "    if (e->requested && un->now_ms - e->requested_ms < NEIGH_ASK_EVERY_MS)\n        return;\n",
          ""),
    stack("arp-asks-once", "an unanswered request is repeated",
          NEIGH, "e->requested && un->now_ms - e->requested_ms < NEIGH_ASK_EVERY_MS", "e->requested"),
    stack("arp-never-expires", "RFC 1122 2.3.2.1: old entries are flushed",
          NEIGH, "e->resolved && un->now_ms - e->updated_ms < NEIGH_LIFETIME_MS", "e->resolved"),
    stack("arp-evicts-newest", "the host heard from longest ago is forgotten",
          NEIGH, "last_used(&un->neigh[i]) < last_used(e)",
          "last_used(&un->neigh[i]) > last_used(e)"),
    stack("arp-evicts-first", "a full table does not always give up the same entry",
          NEIGH, "        if (addr_is_none(un->neigh[i].ip) || last_used(&un->neigh[i]) < last_used(e))\n",
          "        if (addr_is_none(un->neigh[i].ip))\n"),

    # ---- IPv4 ----
    stack("ip-any-version", "RFC 1122 3.2.1.1: a version other than 4 is discarded",
          IPV4, "    if (ip->version != 4) {", "    if (0) {"),
    stack("ip-short-header", "a header has at least 20 bytes",
          IPV4, "hdr_len < sizeof(*ip) || ", ""),
    stack("ip-header-past-end", "the header is part of the packet",
          IPV4, " || hdr_len > total) {", ") {"),
    stack("ip-length-past-end", "the total length does not exceed what was received",
          IPV4, "    if (total > whole.len) {", "    if (0) {"),
    stack("ip-checksum-ignored", "RFC 1122 3.2.1.2: the header checksum is verified",
          IPV4, "    if (un_checksum(ip, hdr_len) != 0) {", "    if (0) {"),
    stack("ip-options-not-skipped", "the payload starts after the options",
          IPV4, "    rx_pull(p, hdr_len - sizeof(*ip));\n", ""),
    stack("ip-padding-kept", "bytes after the total length are Ethernet padding",
          IPV4, "    rx_trim(p, total - hdr_len);\n", ""),
    stack("ip-any-source", "RFC 1122 3.2.1.3: the source is a host",
          IP, "    if (!un_is_peer(ip->src) && !(", "    if (0 && !("),
    stack("ip-any-destination", "RFC 1122 3.2.1.3: other destinations are discarded",
          IP, "    if (!un_is_local(ip->dst) && !un_in_group(ip->dst) && !un_is_outside(ip->dst)) {",
          "    if (0) {"),
    frag("ip-first-fragment", "a fragment is not a packet",
          IPV4, "    if (f.first || f.more)", "    if (f.first)"),
    frag("ip-last-fragment", "a fragment is not a packet",
          IPV4, "    if (f.first || f.more)", "    if (f.more)"),
    stack("ip-may-fragment", "a packet with id 0 must not be fragmented",
          IP, "&ip, 0, IPV4_DF, len);", "&ip, 0, 0, len);"),

    # ---- ICMP ----
    stack("icmp-checksum-header-only", "the checksum covers the data",
          ICMP, "un_icmp_checksum(ip->src, ip->dst, whole.data, whole.len) != 0",
          "un_icmp_checksum(ip->src, ip->dst, whole.data, 8) * 0"),
    stack("icmp-answers-replies", "only an echo request is answered",
          ICMP, "icmp->type != (v4 ? ICMP_ECHO : ICMP6_ECHO_REQUEST) || icmp->code", "icmp->code"),
    stack("icmp-answers-broadcast", "a broadcast ping must not multiply",
          ICMP, "    if (un_is_group(ip->dst) && (v4 || !un_is_peer(ip->src))) {",
          "    if (un_is_group(ip->dst) && !un_is_peer(ip->src)) {"),
    stack("icmp-id-lost", "identifier and sequence number are returned",
          ICMP, ",\n                                  .un.echo = icmp->un.echo }", " }"),

    # ---- user 后端 ----
    netdev("header-passed-to-stack", "the stack sees the frame without the virtio header",
           USER, "usernet_input(u->stack, start + u->hdr_len, (size_t)n - u->hdr_len);",
           "usernet_input(u->stack, start, (size_t)n);"),
    netdev("header-not-added", "a front end with vnet_hdr expects the header",
           USER, "        { (void *)&no_offload, u->hdr_len },\n", "        { (void *)&no_offload, 0 },\n"),
    netdev("counters-not-reported", "the reason of a drop is visible at the end",
           USER, "t.s[0] ? t.s : \" no frames\"", "\" no frames\""),
    netdev("open-failure-leaks-back-end", "nothing stays open when the capture cannot start",
           NETDEV, "    if (nd->pcap_path[0] && pcap_open(&nd->pcap, nd->id, nd->pcap_path) != VMM_OK)\n        return VMM_ERR_SYS;\n    r = nd->ops->open(nd, fds);\n",
           "    r = nd->ops->open(nd, fds);\n    if (nd->pcap_path[0] && pcap_open(&nd->pcap, nd->id, nd->pcap_path) != VMM_OK)\n        return VMM_ERR_SYS;\n"),
    dict(name="offloads-always-offered",
         breaks="a back end without offloads cannot finish partial checksums",
         file="src/virtio/net.c", old="(netdev_has_offload(net) ? OFFERED_OFFLOADS : 0)",
         new="OFFERED_OFFLOADS", tests=["virtio_net_test"]),

    # ---- pcap ----
    netdev("pcap-with-virtio-header", "the file holds Ethernet frames",
           PCAP, "        size_t cut = skip < iov[i].iov_len ? skip : iov[i].iov_len;\n",
           "        size_t cut = 0;\n"),
    netdev("pcap-reply-first", "a request is recorded before anybody can answer it",
           NETDEV, "    if (nd->pcap_path[0])\n        pcap_frame(&nd->pcap, iov, iovcnt, hdr_len(nd));\n", ""),
    netdev("pcap-rx-missing", "received frames are recorded",
           NETDEV, "                pcap_frame(&nd->pcap, &(struct iovec){ q->rxbuf, (size_t)n }, 1, hdr_len(nd));\n",
           "                ;\n"),
    netdev("pcap-readable-by-all", "frames may hold secrets",
           PCAP, "O_CLOEXEC, 0600)", "O_CLOEXEC, 0644)"),
    netdev("pcap-goes-on-after-error", "after a torn record nothing can be appended",
           PCAP, "    close(p->fd);\n    p->fd = -1;\n}\n\nvoid pcap_frame", "}\n\nvoid pcap_frame"),
    netdev("pcap-with-vhost", "vhost=on takes the frames out of this process",
           NETDEV, "    if (nd->vhost) {\n        vmm_err(\"--netdev %s: pcap=", "    if (0) {\n        vmm_err(\"--netdev %s: pcap="),
    netdev("pcap-microseconds", "the magic number tells the unit of the timestamps",
           PCAP, "0xa1b23c4d", "0xa1b2c3d4"),

    # ---- 真实的 guest ----
    e2e("guest-offloads-offered", "a guest with offloads sends partial checksums",
        "src/virtio/net.c", "(netdev_has_offload(net) ? OFFERED_OFFLOADS : 0)", "OFFERED_OFFLOADS",
        "：ping 通网关，MAC 是"),
    e2e("guest-mac-fixed", "Linux only takes frames for its own MAC address",
        NEIGH, "    memmove(e->mac, mac, ETH_ALEN);     /* mac 可能就是 e 里的 */\n",
        "    if (!e->resolved)\n        memmove(e->mac, mac, ETH_ALEN);\n",
        "guest 改了 MAC 之后照常通信"),
    e2e("guest-static-neighbour", "the gateway asks when the guest never did",
        NEIGH, "        un_arp_ask(un, e->ip);", "        ;", "网关自己去问 guest 的"),
    e2e("guest-bad-icmp-checksum", "Linux verifies the checksum of the reply",
        ICMP, "(uint16_t)~un_sum(un_sum(sum, &icmp", "(uint16_t)un_sum(un_sum(sum, &icmp", "guest 没有看到任何错误"),
    e2e("guest-tx-after-write", "the file is in the order of the events",
        NETDEV, "    if (nd->pcap_path[0])\n        pcap_frame(&nd->pcap, iov, iovcnt, hdr_len(nd));\n\n    /* 一次 write 就是一帧，不存在“写了一半再补” */\n    n = writev(q->fd, iov, iovcnt);\n",
        "    n = writev(q->fd, iov, iovcnt);\n    usleep(2000);\n    if (nd->pcap_path[0])\n        pcap_frame(&nd->pcap, iov, iovcnt, hdr_len(nd));\n",
        "echo request 都在它的 reply 之前"),
    e2e("guest-long-ping-dropped", "a full-sized packet fits",
        "include/usernet/usernet.h", "#define USERNET_FRAME_MAX   ETH_FRAME_LEN",
        "#define USERNET_FRAME_MAX   ETH_DATA_LEN", "正好填满 MTU 的 ping 都通"),
]
