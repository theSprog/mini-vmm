# tests/mutants/usernet-udp.py — 用户态协议栈的流、转发、ICMP 差错、分片和 host 一侧 socket 的源码变异体，由 tests/mutate.py 读取

ARP = "src/usernet/arp.c"
IP = "src/usernet/ipv4.c"
ICMP = "src/usernet/icmp.c"
UDP = "src/usernet/udp.c"
FLOW = "src/usernet/flow.c"
REASM = "src/usernet/reasm.c"
CORE = "src/usernet/usernet.c"
STACK = "include/usernet/stack.h"
SOCK = "src/net/user_sockets.c"
RESOLVER = "src/net/resolver.c"
USER = "src/net/user.c"


def unit(test):
    def make(name, breaks, file, old, new):
        return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=[test])
    return make


flow = unit("usernet_flow_test")
frag = unit("usernet_frag_test")
sock = unit("user_sockets_test")
timer = unit("netdev_user_test")
link = unit("usernet_test")
udp = unit("usernet_udp_test")


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, suite="usernet-udp",
                case=case)


MUTANTS = [
    # ---- 流的标识和地址 ----
    flow("flow-never-reused", "RFC 4787 REQ-1: one mapping whatever the destination",
         FLOW, "    f = flow_find(un, &key);\n    if (!f)\n        f = flow_new", "    f = NULL;\n    (void)flow_find;\n    if (!f)\n        f = flow_new"),
    flow("flow-port-ignored", "each port of the guest is an endpoint",
         FLOW, " && f->id == key->id &&", " &&"),
    flow("flow-guest-ignored", "each address of the guest is an endpoint",
         FLOW, "f->guest == key->guest && ", ""),
    flow("flow-protocol-ignored", "a ping id is no UDP port",
         FLOW, "f->protocol == key->protocol && ", ""),
    flow("flow-dns-shared", "an answer of the resolver must be told from one of the DNS address",
         FLOW, " && !f->resolver == !key->resolver)", ")"),
    flow("gateway-not-loopback", "10.0.2.2 stands for the host itself",
         FLOW, "dst == UN_GATEWAY ? INADDR_LOOPBACK : dst", "dst"),
    flow("loopback-not-translated", "the guest knows the host as 10.0.2.2",
         FLOW, "    if (addr >> 24 == 127)\n        return UN_GATEWAY;\n", ""),
    flow("dns-not-translated", "the guest asked 10.0.2.3",
         FLOW, "    if (f->resolver && addr == f->resolver)\n        return UN_DNS;\n", ""),
    flow("sender-in-this-net", "nobody outside has an address of this network",
         FLOW, "    return un_is_outside(addr) ? addr : 0;", "    return addr;"),
    flow("dns-from-anybody", "only the resolver answers a query",
         FLOW, "(f->resolver && (src != UN_DNS || d->port != DNS_PORT))", "0"),
    flow("dns-from-any-port", "the resolver answers from port 53",
         FLOW, "(src != UN_DNS || d->port != DNS_PORT)", "src != UN_DNS"),
    flow("resolver-kept", "the host may change its resolver",
         FLOW, "    if (dst == UN_DNS)          /* 每次都问，host 换了网络之后跟着换 */\n        return un->ops->resolver(un->opaque);\n",
         "    static uint32_t first;\n\n    if (dst == UN_DNS)\n        return first ? first : (first = un->ops->resolver(un->opaque));\n"),
    flow("resolver-missing-silent", "a host without a resolver says so",
         FLOW, "        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_PORT_UNREACH, 0);\n", ""),
    flow("ping-id-of-the-host", "RFC 792: the id of the request comes back",
         ICMP, ", .un.echo.id = htons(f->id) }", ", .un.echo.id = icmp ? icmp->un.echo.id : 0 }"),
    flow("ping-any-type", "only an echo reply is passed on",
         ICMP, "    if (!icmp || icmp->type != ICMP_ECHOREPLY) {", "    if (!icmp) {"),

    # ---- 流的时限和数目 ----
    flow("udp-idle-short", "RFC 4787 REQ-5: not less than two minutes, 5 recommended",
         FLOW, "#define UDP_IDLE_MS   300000", "#define UDP_IDLE_MS   100000"),
    flow("dns-idle-long", "a query needs its port for one answer",
         FLOW, "(f->resolver ? DNS_IDLE_MS : UDP_IDLE_MS)", "UDP_IDLE_MS"),
    flow("ping-idle-short", "RFC 5508 REQ-2: not less than 60 seconds",
         FLOW, "#define PING_IDLE_MS  60000", "#define PING_IDLE_MS  30000"),
    flow("outbound-no-refresh", "RFC 4787 REQ-6: a datagram out keeps the mapping",
         FLOW, "    f->resolver = key.resolver;\n    f->used_ms = un->now_ms;\n", "    f->resolver = key.resolver;\n"),
    flow("inbound-no-refresh", "a datagram in keeps the mapping",
         FLOW, "    f->used_ms = un->now_ms;\n    if (f->protocol", "    if (f->protocol"),
    flow("error-refreshes", "anybody can forge an error message",
         FLOW, "    un->counters[USERNET_FLOW_ERROR]++;\n", "    un->counters[USERNET_FLOW_ERROR]++;\n    f->used_ms = un->now_ms;\n"),
    flow("evicts-newest", "the flows in use stay",
         FLOW, "un->flows[i].used_ms < f->used_ms", "un->flows[i].used_ms > f->used_ms"),
    flow("evicted-not-closed", "the socket of a replaced flow is closed",
         FLOW, "        un->counters[USERNET_FLOW_EVICTED]++;\n        flow_close(un, f);\n", "        un->counters[USERNET_FLOW_EVICTED]++;\n"),
    flow("no-socket-silent", "RFC 5508 REQ-8: the guest is told",
         FLOW, "        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_PKT_FILTERED, 0); /* RFC 5508 REQ-8 */\n", ""),
    flow("deadline-latest", "the earliest flow decides when to wake up",
         FLOW, "expires_ms(&un->flows[i]) < d)", "(d == UINT64_MAX || expires_ms(&un->flows[i]) > d))"),

    # ---- 转发和差错 ----
    flow("ttl-not-decremented", "RFC 1812 5.3.1: a router takes one off",
         FLOW, "ip->ttl - 1 : UINT8_MAX", "ip->ttl : UINT8_MAX"),
    flow("ttl-one-forwarded", "RFC 1812 5.3.1: the packet ends when none is left",
         IP, "    if (outside && ip->ttl <= 1) {", "    if (outside && ip->ttl < 1) {"),
    flow("ttl-checked-at-home", "RFC 1122 3.2.1.7: a host accepts its own packets",
         IP, "    if (outside && ip->ttl <= 1) {", "    if (ip->ttl <= 1) {"),
    flow("error-about-error", "RFC 1122 3.2.2: no error about an error",
         ICMP, "un_is_broadcast(ip->dst) || is_icmp_error(ip)", "un_is_broadcast(ip->dst)"),
    flow("error-as-destination", "a router speaks for itself",
         ICMP, "un_is_outside(ip->dst) ? UN_GATEWAY : ip->dst, ip->src", "ip->dst, ip->src"),
    flow("df-not-passed", "RFC 4787 REQ-13: DF is honoured",
         FLOW, "        .dont_fragment = ip->dont_fragment,\n", ""),
    flow("mtu-lost", "RFC 1191: the message carries the MTU",
         ICMP, "        icmp.un.frag.mtu = htons(mtu);\n", "        ;\n"),
    flow("too-big-silent", "RFC 1191: the sender must learn",
         ICMP, "        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_FRAG_NEEDED, mtu);\n", ""),
    flow("filtered-silent", "a refusal of the host is reported",
         ICMP, "    case -EACCES:               /* 广播地址，或者路由表里写着 prohibit */\n", ""),
    flow("full-buffer-reported", "a full buffer is a lost packet, no unreachable host",
         ICMP, "    default:                    /*", "    case -EAGAIN:\n        un_icmp_error(un, ip, ICMP_DEST_UNREACH, ICMP_HOST_UNREACH, 0);\n        break;\n    default:                    /*"),
    flow("error-reporter-lost", "traceroute shows who reported",
         FLOW, "reporter ? reporter : UN_GATEWAY, f->guest", "UN_GATEWAY, f->guest"),
    flow("error-reporter-unchecked", "0.0.0.0 cannot send",
         FLOW, "reporter ? reporter : UN_GATEWAY, f->guest", "reporter, f->guest"),
    flow("error-quotes-host-id", "the guest's kernel looks for its own id",
         FLOW, "        echo->un.echo.id = htons(f->id);\n", ""),
    flow("error-short-ping", "the quoted data may be cut anywhere",
         FLOW, "        if (len < sizeof(*sent))\n            return false;\n", "        if (len < sizeof(*sent))\n            len = sizeof(*sent);\n"),
    flow("error-advice-passed", "a redirect is for the host",
         FLOW, "    if (e->type != ICMP_DEST_UNREACH && e->type != ICMP_TIME_EXCEEDED &&", "    if (0 && e->type != ICMP_TIME_EXCEEDED &&"),
    link("loopback-forwarded", "RFC 1122 3.2.1.3 (g): 127 never leaves a host",
         STACK, " && ip >> 24 != 127 && ip <", " && ip <"),
    udp("foreign-protocol-unreachable", "only the destination can say that",
        IP, "outside ? ICMP_PKT_FILTERED : ICMP_PROT_UNREACH", "ICMP_PROT_UNREACH"),

    # ---- 重组 ----
    frag("frag-past-the-end", "a packet has at most 65535 bytes",
         REASM, "end > UN_IP_DATA_MAX || ", "end > sizeof(((struct reasm *)0)->data) || "),
    frag("frag-odd-length", "RFC 791: only the last fragment may have any length",
         REASM, "(more && p.len % 8)", "(more && p.len % 4)"),
    frag("frag-empty", "an empty fragment fills nothing",
         REASM, "    if (!p.len || end >", "    if (end >"),
    frag("frag-two-ends", "unwritten memory must not be delivered",
         REASM, "    return r->total ? end == r->total : end >= r->min_total;", "    return r->total ? 1 : end >= r->min_total;"),
    frag("frag-end-too-early", "data beyond the end contradicts it",
         REASM, "end == r->total : end >= r->min_total;", "end == r->total : 1;"),
    frag("frag-after-the-end", "data beyond the end contradicts it",
         REASM, "        return !r->total || end < r->total;\n", "        return true;\n"),
    frag("hole-before-lost", "RFC 815: the part before the fragment is still missing",
         REASM, "        if (first > old.first) {", "        if (0) {"),
    frag("hole-after-lost", "RFC 815: the part after the fragment is still missing",
         REASM, "        if (end < old.end && more) {", "        if (0) {"),
    frag("hole-after-the-last", "RFC 815: nothing is missing after the last one",
         REASM, "        if (end < old.end && more) {", "        if (end < old.end && (more || end % 8 == 0)) {"),
    frag("holes-one-only", "a fragment may touch several holes",
         REASM, "            link = &tail->next;\n        }\n    }\n", "            link = &tail->next;\n        }\n        break;\n    }\n"),
    frag("frag-key-id", "RFC 791: the identification tells packets apart",
         REASM, "            r->id == ntohs(ip->id) && ", "            "),
    frag("frag-key-protocol", "RFC 791: so does the protocol",
         REASM, " && r->protocol == ip->protocol)", ")"),
    frag("frag-key-source", "RFC 791: so does the source",
         REASM, "r->src == ntohl(ip->saddr) && ", ""),
    frag("frag-key-destination", "RFC 791: so does the destination",
         REASM, "r->dst == ntohl(ip->daddr) &&\n", "\n"),
    frag("frag-ttl-of-last", "the header is the one of the first fragment",
         REASM, "    if (!first) {\n        r->first_len = (uint16_t)end;\n        r->ttl = ip->ttl;\n    }",
         "    if (!first)\n        r->first_len = (uint16_t)end;\n    r->ttl = ip->ttl;"),
    frag("frag-timer-restarts", "RFC 1122 3.3.2: a fixed time from the first arrival",
         REASM, "    if (!more)\n        r->total", "    r->deadline_ms = un->now_ms + REASM_TIMEOUT_MS;\n    if (!more)\n        r->total"),
    frag("frag-timeout-short", "RFC 1122 3.3.2: between 60 and 120 seconds",
         REASM, "#define REASM_TIMEOUT_MS  60000", "#define REASM_TIMEOUT_MS  30000"),
    frag("frag-timeout-silent", "RFC 1122 3.3.2: the sender is told",
         REASM, "            un_icmp_error(un, &info, ICMP_TIME_EXCEEDED, ICMP_EXC_FRAGTIME, 0);\n", "            (void)info;\n"),
    frag("frag-timeout-always-told", "RFC 1122 3.3.2: only if the first fragment came",
         REASM, "        if (r->first_len) {", "        if (1) {"),
    frag("frag-evicts-newest", "the oldest is the least likely to be completed",
         REASM, "un->reasm[i]->deadline_ms < un->reasm[slot]->deadline_ms", "un->reasm[i]->deadline_ms > un->reasm[slot]->deadline_ms"),
    frag("frag-deadline-missing", "somebody must wake up to give up",
         CORE, "un_flow_deadline(un), un_reasm_deadline(un),", "un_flow_deadline(un),"),

    # ---- 分片 ----
    frag("cut-not-multiple-of-8", "RFC 791: offsets count in units of 8 bytes",
         IP, "    const size_t max = (UN_MTU - sizeof(struct iphdr)) & ~(size_t)7;", "    const size_t max = UN_MTU - sizeof(struct iphdr) - 1;"),
    frag("cut-same-id", "fragments of two packets must not be mixed",
         IP, "    id = un->next_ip_id++;", "    id = un->next_ip_id;"),
    frag("cut-more-flag-missing", "the receiver must know that more follow",
         IP, "(last ? 0 : IP_MF)", "0"),
    frag("cut-with-df", "a fragment may be cut again",
         IP, "(uint16_t)(off / 8 | ", "(uint16_t)(IP_DF | off / 8 | "),

    # ---- ARP ----
    link("arp-stops-while-asking", "the pieces of a packet must not be lost while asking again",
         ARP, "    if (e->resolved && e->requested && un->now_ms - e->asked_ms >= ARP_GIVE_UP_MS)", "    if (e->resolved && un->now_ms - e->updated_ms >= ARP_LIFETIME_MS)"),
    link("arp-never-gives-up", "an address nobody confirms is given up",
         ARP, ">= ARP_GIVE_UP_MS)\n        e->resolved = false;", ">= ARP_GIVE_UP_MS)\n        ;"),

    # ---- host 的 socket ----
    sock("no-recverr", "without IP_RECVERR an unconnected socket learns nothing",
         SOCK, "setsockopt(s->fd, IPPROTO_IP, IP_RECVERR, &on, sizeof(on)) < 0 ||\n        ", "(void)on, "),
    sock("ttl-not-set", "traceroute needs the TTL of the guest",
         SOCK, "    c->cmsg_type = IP_TTL;\n", "    c->cmsg_type = IP_TOS;\n"),
    sock("df-always", "the guest allows fragments",
         SOCK, "d->dont_fragment ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT", "IP_PMTUDISC_DO"),
    sock("df-never", "the guest forbids fragments",
         SOCK, "d->dont_fragment ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT", "IP_PMTUDISC_DONT"),
    sock("df-set-once", "each datagram has its own DF",
         SOCK, "    if (pmtudisc != s->pmtudisc) {", "    if (s->pmtudisc < 0) {"),
    sock("mtu-not-asked", "the message must carry the MTU",
         SOCK, "        *mtu = path_mtu(&to);\n", "        ;\n"),
    sock("no-second-try", "a pending error is not the one of this datagram",
         SOCK, "    if (r < 0 && r != -EAGAIN)\n        r = send_once(s, &msg);\n", ""),
    sock("ping-warns-each-time", "one warning is enough",
         SOCK, "            us->ping_warned = true;\n", ""),
    sock("resolver-any-word", "a longer word is another keyword",
         RESOLVER, " ||\n            !strchr(\" \\t\", line[sizeof(keyword) - 1]))", ")"),
    sock("resolver-last", "the first one is asked first",
         RESOLVER, "            fclose(f);\n            return ntohl(a.s_addr);\n", "            any = ntohl(a.s_addr) != 0;\n"),
    sock("resolver-no-default", "resolv.conf(5): the local machine when none is given",
         RESOLVER, "return any ? 0 : INADDR_LOOPBACK;", "return 0;"),

    # ---- 定时器 ----
    timer("timer-not-armed", "nothing else wakes the stack up",
          USER, "        usernet_input(u->stack, start + u->hdr_len, (size_t)n - u->hdr_len);\n    }\n    user_flush(u);\n",
          "        usernet_input(u->stack, start + u->hdr_len, (size_t)n - u->hdr_len);\n    }\n    usernet_flush(u->stack);\n"),
    timer("timer-not-rearmed", "a moment that was put off still comes",
          USER, "    usernet_expire(u->stack);\n    user_arm_timer(u);\n", "    usernet_expire(u->stack);\n"),
    timer("timer-keeps-first", "an input may bring the moment forward",
          USER, "    if (t >= u->armed_ms)\n        return;\n", "    if (t == UINT64_MAX || u->armed_ms != UINT64_MAX)\n        return;\n"),

    # ---- 真实的 guest 和路由器 ----
    e2e("guest-dns-to-gateway", "the queries go to the resolver of the host",
        FLOW, "        return un->ops->resolver(un->opaque);\n", "        return un->ops->resolver(un->opaque) ? INADDR_LOOPBACK : 0;\n",
        "解析名字；host 换了域名服务器"),
    e2e("guest-ttl-not-passed", "a router on the way must see the TTL of the guest",
        SOCK, "    int pmtudisc = d->dont_fragment ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT, ttl = d->ttl, r;",
        "    int pmtudisc = d->dont_fragment ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT, ttl = d->ttl ? 64 : 0, r;",
        "每一跳都是真正的路由器"),
    e2e("guest-error-quotes-payload", "Linux finds the socket by the quoted ports",
        FLOW, "        un_udp_header(p, f->guest, f->id, dst, d->port);\n",
        "        un_udp_header(p, f->guest, f->id + 1, dst, d->port);\n",
        "外面报告的不可达到了 guest 的 socket"),
    e2e("guest-mtu-lost", "Linux learns the path MTU from the message",
        ICMP, "        icmp.un.frag.mtu = htons(mtu);\n", "        ;\n",
        "guest 得知这条路的 MTU"),
    e2e("guest-fragments-dropped", "Linux cuts what is longer than the MTU",
        IP, "        un_reasm_input(un, p, ip);\n", "        ;\n",
        "guest 自己切开的数据报重组后送出"),
    e2e("guest-host-fragments-refused", "a datagram without DF may be cut on the way",
        SOCK, "d->dont_fragment ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT", "IP_PMTUDISC_DO",
        "太大的数据报由路上的路由器切开"),
    e2e("guest-flows-unlimited", "the guest must not take all file descriptors",
        STACK, "#define FLOW_TABLE_SIZE 256", "#define FLOW_TABLE_SIZE 4096",
        "流的数目有上限"),
    e2e("guest-new-socket-each-time", "RFC 4787 REQ-1, seen from outside",
        FLOW, "    f = flow_find(un, &key);\n    if (!f)\n        f = flow_new", "    f = NULL;\n    (void)flow_find;\n    if (!f)\n        f = flow_new",
        "guest 的一个端口对外是一个端口"),
    e2e("guest-ping-denied-silent", "RFC 5508 REQ-8: a refusal is reported",
        SOCK, "            us->ping_warned = true;\n", "",
        "警告只有一次"),
]
