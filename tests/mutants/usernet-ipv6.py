# tests/mutants/usernet-ipv6.py — 用户态协议栈的 IPv6：地址、扩展首部、分片、邻居发现、ICMPv6，以及 host 一侧 IPv6 socket 的源码变异体，由 tests/mutate.py 读取

ADDR = "src/usernet/addr.c"
IP = "src/usernet/ip.c"
IPV6 = "src/usernet/ipv6.c"
REASM = "src/usernet/reasm.c"
ICMP = "src/usernet/icmp.c"
NDP = "src/usernet/ndp.c"
NEIGH = "src/usernet/neigh.c"
ETH = "src/usernet/eth.c"
UDP = "src/usernet/udp.c"
FLOW = "src/usernet/flow.c"
TCPH = "include/usernet/tcp.h"
CORE = "src/usernet/usernet.c"
SOCK = "src/net/user_sockets.c"
RESOLVER = "src/net/resolver.c"


def unit(test):
    def make(name, breaks, file, old, new):
        return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=[test])
    return make


ip6 = unit("usernet_ipv6_test")
ndp = unit("usernet_ndp_test")
tcp = unit("usernet_tcp6_test")
sock = unit("user_sockets_test")
stream = unit("user_streams_test")


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, suite="usernet-ipv6",
                case=case)


MUTANTS = [
    # ---- 地址 ----
    ip6("mapped-accepted", "::ffff:127.0.0.1 would reach the host behind every check",
        IPV6, "    if (addr_is_v4(info.src) || addr_is_v4(info.dst)) {", "    if (0) {"),
    ip6("mapped-source-accepted", "nor may the source be an IPv4 address",
        IPV6, "    if (addr_is_v4(info.src) || addr_is_v4(info.dst)) {", "    if (addr_is_v4(info.dst)) {"),
    ip6("loopback-outside", "RFC 4291 2.5.3: ::1 never leaves a host",
        ADDR, "    return memcmp(&a, &low, 12) && ", "    (void)low;\n    return "),
    ip6("prefix-outside", "the hosts of this network are reached directly",
        ADDR, "!in_prefix6(a) && !un_is_link_local(a) &&\n", "!un_is_link_local(a) &&\n"),
    ip6("link-local-outside", "RFC 4291 2.5.6: a router never forwards them",
        ADDR, "!in_prefix6(a) && !un_is_link_local(a) &&\n", "!in_prefix6(a) &&\n"),
    ip6("group-outside", "a group is no host outside",
        ADDR, "!un_is_link_local(a) &&\n           !IN6_IS_ADDR_MULTICAST(&a);", "!un_is_link_local(a);"),
    ip6("router-anycast-peer", "RFC 4291 2.6.1: the prefix itself is no host",
        ADDR, "(in_prefix6(a) && !addr_equal(a, un_prefix6))", "in_prefix6(a)"),
    ip6("all-groups-taken", "only the groups joined are received",
        ADDR, "    return addr_equal(a, un_all_nodes6) || ", "    return un_is_group(a) || addr_equal(a, un_all_nodes6) || "),
    ip6("link-local-to-outside", "RFC 4007 9: the answer could not come back",
        IP, "    if (un_is_link_local(ip->src) && un_is_outside(ip->dst)) {", "    if (0) {"),
    ip6("link-local-answered-global", "the answer comes from an address of the same scope",
        ADDR, "    return un_is_link_local(a) ? un_link_local6 : un_gateway6;", "    return un_gateway6;"),

    # ---- 首部和扩展首部 ----
    ip6("any-version", "RFC 8200 3: the version is 6",
        IPV6, "    if (ip->ip6_vfc >> 4 != 6) {", "    if (0) {"),
    ip6("length-past-end", "the payload does not exceed what was received",
        IPV6, "    if (len > p->len) {", "    if (0) {"),
    ip6("padding-kept", "bytes after the payload are Ethernet padding",
        IPV6, "    rx_trim(p, len);", "    ;"),
    ip6("extension-length-short", "RFC 8200 4.2: the length does not count the first 8 bytes",
        IPV6, "rx_pull(p, 8 + e->ip6e_len * 8u)", "rx_pull(p, 8 + e->ip6e_len * 0u)"),
    ip6("hop-by-hop-anywhere", "RFC 8200 4.1: only directly after the IPv6 header",
        IPV6, "            if (p.data != first || whole) {", "            if (0 && first) {"),
    ip6("hop-by-hop-reassembled", "nor at the start of a reassembled packet",
        IPV6, "            if (p.data != first || whole) {", "            if (p.data != first) {"),
    ip6("nested-fragment", "every layer would cost another reassembly",
        IPV6, "    if (whole) {\n", "    if (0) {\n"),
    ip6("atomic-fragment-waits", "RFC 6946: a packet of one fragment is complete",
        IPV6, "    if (!f.first && !f.more)\n        return true;\n", ""),
    ip6("routing-followed", "RFC 8200 4.4: a type nobody knows with segments left",
        IPV6, "            if (r->ip6r_segleft) {", "            if (0 && r) {"),
    ip6("no-next-header-answered", "RFC 8200 4.7: nothing follows, nothing is wrong",
        IPV6, "            un_drop(un, IP_UNKNOWN_PROTO, \"no next header\");\n            return;",
        "            un_ip_deliver(un, p, ip);\n            return;"),
    ip6("options-ignored", "RFC 8200 4.2: the type says what to do",
        IPV6, "            if (!check_options(un, options, ip))\n                return;\n",
        "            (void)check_options;\n            (void)options;\n"),
    ip6("option-skip-dropped", "RFC 8200 4.2: 00 means skip",
        IPV6, "        case IP6OPT_TYPE_SKIP:\n            break;\n", "        case IP6OPT_TYPE_SKIP:\n"),
    ip6("option-discard-reported", "RFC 8200 4.2: 01 means silence",
        IPV6, "            un_drop(un, IPV6_BAD_EXTENSION, \"option 0x%02x\", *type);\n            return false;\n",
        "            bad_extension(un, ip, UN_ERR_OPTION, type);\n            return false;\n"),
    ip6("option-to-group-reported", "RFC 8200 4.2: 11 is silent about a group",
        IPV6, "            if (un_is_group(ip->dst)) {", "            if (0) {"),
    ip6("option-force-silent", "RFC 8200 4.2: 10 is reported even to a group",
        ICMP, "(un_is_group(ip->dst) && why != UN_ERR_OPTION)", "un_is_group(ip->dst)"),
    ip6("option-pad1-has-length", "RFC 8200 4.2: Pad1 is a single byte",
        IPV6, "        if (*type == IP6OPT_PAD1)\n            continue;\n", ""),
    ip6("pointer-not-followed", "RFC 4443 3.4: the pointer names the byte",
        IPV6, "        ip->protocol_at = offset_in(ip, &e->ip6e_nxt);\n", ""),
    ip6("admin-with-pointer", "RFC 4443 3.1: the unused field is zero",
        IP, "un_ip_error(un, ip, UN_ERR_PROHIBITED, 0);\n        else", "un_ip_error(un, ip, UN_ERR_PROHIBITED, ip->protocol_at);\n        else"),

    # ---- 分片 ----
    ip6("overlap-accepted", "RFC 8200 4.5: overlapping fragments discard the packet",
        REASM, "        (!addr_is_v4(r->dst) && !all_missing(", "        (0 && !all_missing("),
    ip6("key-has-protocol", "RFC 8200 4.5: only the first fragment says what follows",
        REASM, "(!addr_is_v4(r->dst) || r->protocol == f->ip.protocol)", "(r->protocol == f->ip.protocol)"),
    ip6("protocol-of-last", "RFC 8200 4.5: the first fragment says what follows",
        REASM, "        r->protocol = f->ip.protocol;\n    }\n", "    }\n    r->protocol = f->ip.protocol;\n"),
    ip6("bad-fragment-silent", "RFC 8200 4.5: the sender is told which field is wrong",
        REASM, "        un_ip_error(un, &f->ip, UN_ERR_HEADER, uneven ? IPV6_LENGTH_AT : f->first_at);\n", "        ;\n"),
    ip6("fragment-too-long", "the fragment header takes 8 bytes",
        IP, "(addr_is_v4(dst) ? 0 : FRAGMENT_HEADER_LEN)", "0"),
    ip6("fragment-more-missing", "the receiver must know that more follow",
        IPV6, "(first | (more ? FRAG_MORE : 0))", "(first)"),
    ip6("cut-refused-again", "who cuts a packet allows it to be cut",
        IPV6, "    ip->dont_fragment = false;\n", ""),

    # ---- ICMPv6 ----
    ip6("checksum-without-pseudo", "RFC 4443 2.3: the pseudo header is part of it",
        ICMP, "    uint16_t sum = addr_is_v4(dst) ? 0 : un_sum_pseudo(src, dst, IPPROTO_ICMPV6, len);",
        "    uint16_t sum = 0;"),
    ip6("reply-without-pseudo", "RFC 4443 2.3: the pseudo header is part of it",
        ICMP, "v4 ? 0 : un_sum_pseudo(src, dst, IPPROTO_ICMPV6, sizeof(icmp) + len)", "0"),
    ip6("group-ping-silent", "RFC 4443 4.2: a group ping is answered",
        ICMP, "    if (un_is_group(ip->dst) && (v4 || !un_is_peer(ip->src))) {", "    if (un_is_group(ip->dst)) {"),
    ip6("error-about-error-behind-extension", "RFC 4443 2.4 (e.1), however the error is wrapped",
        ICMP, "    if (ip->protocol_at == IPV6_NEXT_HEADER_AT)\n        return IPV6_HEADER_LEN;\n",
        "    if (ip->protocol_at)\n        return IPV6_HEADER_LEN;\n"),
    ip6("mtu-in-half-a-word", "RFC 4443 3.2: the MTU has 32 bits",
        ICMP, "    if (!addr_is_v4(dst))\n        icmp.un.gateway = htonl(info);", "    if (!addr_is_v4(dst))\n        icmp.un.gateway = htons((uint16_t)info);"),
    ip6("error-of-576", "RFC 4443 2.4 (c): as much as fits into the minimum MTU",
        ICMP, "#define ERROR_MAX_V6  1280", "#define ERROR_MAX_V6  576"),
    ip6("error-above-min-mtu", "RFC 4443 2.4 (c): as much as fits into the minimum MTU",
        ICMP, "#define ERROR_MAX_V6  1280", "#define ERROR_MAX_V6  1288"),

    # ---- UDP、流和 DNS ----
    ip6("udp-checksum-optional", "RFC 8200 8.1: UDP over IPv6 needs a checksum",
        UDP, "    if (!whole.unsummed && (udp->check || !addr_is_v4(ip->src)) &&\n", "    if (!whole.unsummed && udp->check &&\n"),
    ip6("gateway-is-v4-loopback", "each kind has its own loopback address",
        FLOW, "addr_is_v4(dst) ? addr_v4(INADDR_LOOPBACK) : in6addr_loopback", "addr_v4(INADDR_LOOPBACK)"),
    ip6("dns-reply-from-v4", "the answer comes from the address that was asked",
        FLOW, "        return v4 ? addr_v4(UN_DNS) : un_dns6;", "        return addr_v4(UN_DNS);"),
    ip6("resolver-kind-ignored", "a socket sends only one kind",
        FLOW, "addr_is_none(a) == addr_is_none(b) && addr_is_v4(a) == addr_is_v4(b)", "addr_is_none(a) == addr_is_none(b)"),
    ip6("dns-df-crosses", "the MTU of the other kind means nothing to the guest",
        FLOW, "ip->dont_fragment && addr_is_v4(d.addr) == addr_is_v4(ip->dst);", "ip->dont_fragment;"),
    ip6("error-of-other-kind", "numbers of ICMP mean something else in ICMPv6",
        FLOW, "    if (addr_is_v4(e->about.addr) != v4) {", "    if (0) {"),
    ip6("error-advice-passed", "only the types 1 to 4 are errors",
        FLOW, "type >= ICMP6_DST_UNREACH && type <= ICMP6_PARAM_PROB", "type >= ICMP6_DST_UNREACH"),

    # ---- 邻居发现 ----
    ndp("hop-limit-ignored", "RFC 4861 7.1.1: 255 proves that the sender is on the link",
        NDP, " || ip->ttl != NDP_HOP_LIMIT || ", " || "),
    ndp("code-ignored", "RFC 4861 7.1.1: the code is zero",
        NDP, "    if (!icmp || icmp->icmp6_code || ", "    if (!icmp || "),
    ndp("empty-option-accepted", "RFC 4861 4.6: a length of zero is an error",
        NDP, "        if (!len || !rx_pull(&options, len))\n            return false;",
        "        if (!len)\n            return true;\n        if (!rx_pull(&options, len))\n            return false;"),
    ndp("group-mac-learned", "a group address belongs to no host",
        NDP, "    return !*mac || !(**mac & 1);", "    return true;"),
    ndp("probe-with-mac", "RFC 4861 7.1.1: no address, no source link-layer address",
        NDP, "    if (addr_is_none(ip->src) && *mac)\n        return NULL;\n", ""),
    ndp("probe-to-one-host", "RFC 4861 7.1.1: a probe goes to the solicited-node group",
        NDP, "    if (addr_is_none(ip->src) && !addr_equal(ip->dst, un_solicited_node(ns->nd_ns_target)))\n        return false;\n", ""),
    ndp("answers-for-others", "an answer would take the address away from the guest",
        NDP, "    if (addr_is_v4(ns->nd_ns_target) || !un_is_local(ns->nd_ns_target))\n        return true;\n", ""),
    ndp("mapped-target-answered", "there are no IPv4 addresses here",
        NDP, "    if (addr_is_v4(ns->nd_ns_target) || !un_is_local", "    if (!un_is_local"),
    ndp("probe-answer-solicited", "RFC 4861 7.2.4: the flag is zero towards all nodes",
        NDP, "(probe ? 0 : ND_NA_FLAG_SOLICITED)", "ND_NA_FLAG_SOLICITED"),
    ndp("solicitor-not-learned", "RFC 4861 7.2.3: the request tells the MAC address",
        NDP, "    if (mac)\n        un_neigh_learn(un, ip->src, mac, true);\n    advertise_neighbor(", "    advertise_neighbor("),
    ndp("conflict-silent", "somebody else uses an address of this host",
        NDP, "    if (un_is_local(na->nd_na_target)) {", "    if (0) {"),
    ndp("override-ignored", "RFC 4861 7.2.5: without the flag nothing is replaced",
        NDP, "(e->resolved && !(flags & ND_NA_FLAG_OVERRIDE) && memcmp(mac, e->mac, ETH_ALEN))", "0"),
    ndp("advert-creates", "RFC 4861 7.2.5: an advertisement nobody asked for is no reason",
        NDP, "    if (!e)\n        return true;\n    /* 回答", "    if (!e) {\n        if (mac)\n            un_neigh_learn(un, na->nd_na_target, mac, true);\n        return true;\n    }\n    /* 回答"),
    ndp("confirmation-needs-mac", "RFC 4861 7.2.4: the option may be omitted",
        NDP, "    if (!mac && e->resolved && flags & ND_NA_FLAG_SOLICITED)\n        mac = e->mac;\n", ""),
    ndp("asks-everybody", "RFC 4861 7.3.3: a known neighbour is asked directly",
        NEIGH, "e->resolved ? e->mac : NULL", "NULL"),
    ndp("ask-all-nodes", "RFC 4861 7.2.2: the solicited-node group is asked",
        NDP, "mac ? ip : un_solicited_node(ip), mac);", "mac ? ip : un_all_nodes6, mac);"),
    ndp("advert-from-global", "RFC 4861 6.1.2: hosts discard any other source",
        NDP, "    ndp_send(un, &p, un_link_local6, to, NULL);", "    ndp_send(un, &p, un_gateway6, to, NULL);"),
    ndp("router-hop-limit-lost", "the value is the one every packet starts with",
        NDP, "    ra->nd_ra_curhoplimit = UN_DEFAULT_TTL;\n", ""),
    ndp("router-lifetime-lost", "RFC 4861 4.2: zero means that this is no default router",
        NDP, "    ra->nd_ra_router_lifetime = htons(RA_LIFETIME_S);\n", ""),
    ndp("router-advertises-once", "the default route would expire",
        NDP, "    un->ra_at_ms = un->now_ms + RA_INTERVAL_MS;\n    advertise_router(", "    un->ra_at_ms = 0;\n    advertise_router("),
    ndp("router-deadline-missing", "somebody must wake up for it",
        CORE, "        un_ndp_deadline(un), ", "        "),
    ndp("group-frames-ignored", "RFC 2464 7: a solicitation comes to 33:33:...",
        ETH, " && !is_multicast6(eth->h_dest)) {", ") {"),

    # ---- TCP ----
    tcp("mss-of-ipv4", "the header has 20 bytes more",
        TCPH, "un_ip_room(c->guest) - sizeof(struct tcphdr)", "UN_MTU - 40"),

    # ---- host 的 socket ----
    sock("resolver-v4-only", "a resolver with an IPv6 address counts",
         RESOLVER, " || inet_pton(AF_INET6, value, &v6) == 1) {", ") {"),
    sock("v6-origin-unknown", "ICMPv6 has an origin of its own",
         SOCK, "SO_EE_ORIGIN_ICMP6", "SO_EE_ORIGIN_ICMP"),
    sock("v6-hop-limit-lost", "traceroute needs the hop limit of the guest",
         SOCK, ".ttl = IPV6_HOPLIMIT", ".ttl = IPV6_TCLASS"),

    # ---- guest ----
    e2e("guest-no-address", "RFC 4862 5.5.3: the prefix is for autoconfiguration",
        NDP, "ND_OPT_PI_FLAG_ONLINK | ND_OPT_PI_FLAG_AUTO", "ND_OPT_PI_FLAG_ONLINK",
        "guest 不经 DHCP 得到地址、默认路由和 MTU，重复地址检测通过"),
    e2e("guest-conflict-silent", "the address of the gateway is taken",
        NDP, "probe ? un_all_nodes6 : to, NULL);", "to, NULL);", "协议栈说已经有人在用，guest 内核放弃它"),
    e2e("guest-mtu-lost", "Linux learns the path MTU from the message",
        ICMP, "        icmp.un.gateway = htonl(info);", "        ;", "guest 得知这条路的 MTU"),
    e2e("guest-no-route-silent", "a program falls back at once only when it is told",
        ICMP, "        un_ip_error(un, ip, UN_ERR_NO_ROUTE, 0);\n", "        ;\n", "guest 立刻得知没有路由"),
    e2e("guest-rdnss-lost", "RFC 8106: the name server comes with the advertisement",
        NDP, "        .type = ND_OPT_RDNSS, .len = 3,", "        .type = 200, .len = 3,",
        "Arch Linux 的默认配置得到 IPv6 地址、网关和域名服务器"),

    # ---- host 关掉了 IPv6 ----
    dict(name="disabled-silent", breaks="a host that disabled IPv6 has no address to send from",
         file=ICMP, old="    case -EADDRNOTAVAIL: ", new="    case -ENOTUNIQ: ", tests=["usernet_flow_test"]),
    tcp("disabled-prohibited", "nor does it forbid the connection",
        "src/usernet/tcp.c", " && err != -EADDRNOTAVAIL", ""),
    e2e("disabled-silent-e2e", "the program waits for its timeout instead of trying IPv4",
        ICMP, "    case -EADDRNOTAVAIL: ", "    case -ENOTUNIQ: ", "host 关掉了整个 IPv6"),
]
