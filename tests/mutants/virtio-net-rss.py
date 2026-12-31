# tests/mutants/virtio-net-rss.py — 里程碑 virtio-net-rss 的源码变异体，由 tests/mutate.py 读取
#
# 哈希和挑队列（取哪些字段、Toeplitz、间接表）由 rss_test 挡住，判据是 OASIS VirtIO 的 Hash
# calculation for incoming packets 和 Microsoft 公布的验证数据；规则怎样交给 TAP 上的程序由
# rss_steer_test 挡住，它跑的是入库的 eBPF 指令，所以只在内核里执行的代码（rss_queue）没有源码变异
# 体；命令的解析、协商和网络头由 virtio_net_test 挡住。命令行和 VMM 之间的接线
# 只有整机启动时看得到，是 e2e mutant（suite=），只在点名运行或带 --e2e 时跑：
#   tests/mutate.py virtio-net-rss

CLASSIFY = "include/net/rss_classify.h"
RSS = "src/net/rss.c"
STEER = "src/net/rss_steer.c"
TAP = "src/net/tap.c"
NET = "src/virtio/net.c"
NETDEVICE = "src/virtio/net_device.c"
TR = ["rss_test"]
TS = ["rss_steer_test"]
TN = ["virtio_net_test"]


def unit(name, breaks, file, old, new, tests):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=tests)


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new,
                suite="virtio-net-rss", case=case)


MUTANTS = [
    # ---- 取哪些字段 ----
    unit("fragments-use-ports", "only the first fragment has ports, all of them must hash alike",
         CLASSIFY, "(h[6] & 0x3F) || h[7] ? IPPROTO_NONE : h[9]", "h[9]", TR),
    unit("ipv4-options-ignored", "the transport header follows the IPv4 options",
         CLASSIFY, "        off += (uint32_t)(h[0] & 15) * 4;\n", "        off += 20;\n", TR),
    unit("vlan-not-skipped", "a tagged frame is classified by the IP header behind the tag",
         CLASSIFY, "type != ETH_P_8021Q && type != ETH_P_8021AD", "1", TR),
    unit("ah-length-in-8-bytes", "the length of an authentication header counts 4 byte words",
         CLASSIFY, "((uint32_t)h[1] + 2) * 4", "((uint32_t)h[1] + 1) * 8", TR),
    unit("ipv6-fragment-has-ports", "a fragment header ends the search for ports",
         CLASSIFY, "if (proto == IPPROTO_FRAGMENT || RSS_LOAD", "if (RSS_LOAD", TR),
    unit("tcp-type-ignored", "ports take part only when the driver enabled the type",
         CLASSIFY, "(proto == IPPROTO_TCP && (types & tcp_type))", "(proto == IPPROTO_TCP)", TR),
    unit("no-fallback-to-addresses", "without a TCP or UDP type the IP type applies",
         CLASSIFY, "    } else if (types & ip_type) {", "    } else if (0) {", TR),
    # ---- Toeplitz ----
    unit("key-window-short", "the window of 32 key bits moves on by one bit per input bit",
         RSS, "window << 1 | ((k[i + 4] >> (7 - bit)) & 1)", "window << 1", TR),
    unit("key-not-padded", "a key longer than the device keeps is cut, a shorter one ends in zeros",
         RSS, "uint8_t k[RSS_KEY_LEN + 1] = { 0 };", "uint8_t k[RSS_KEY_LEN + 1]; memset(k, 1, sizeof(k));", TR),
    unit("ports-hashed-at-ipv6-offset", "IPv4 ports follow 8 bytes of addresses",
         CLASSIFY, "c->toeplitz[addr_len + i][in->port[i]]", "c->toeplitz[32 + i][in->port[i]]", TR),
    # ---- 规则交给内核 ----
    unit("rules-written-in-place", "the program must not see half of new rules",
         STEER, "    uint32_t next = !(s->shared->active & 1);\n",
         "    uint32_t next = s->shared->active & 1;\n", TS),
    unit("rules-not-switched", "new rules take effect", STEER,
         "    __atomic_store_n(&s->shared->active, next, __ATOMIC_RELEASE);\n", "", TS),
    unit("program-stays-on-the-tap", "without rules the TAP steers by its flow table again",
         TAP, "c ? nd->tap.steer.prog_fd : -1", "nd->tap.steer.prog_fd", TS),
    unit("old-program-not-removed", "a persistent TAP keeps the program of its last user",
         TAP, "ioctl(fd, TUNSETSTEERINGEBPF, &none) < 0 && errno != EINVAL", "none != -1", TS),
    unit("rss-fds-negative", "rss-fds= takes two file numbers",
         TAP, " == 2 && fds[0] >= 0 && fds[1] >= 0", " >= 1", TS),
    # ---- 命令 ----
    unit("types-not-checked", "RSS_CONFIG: hash types must be a subset of the offered ones",
         NET, "    if (c->hash_types & ~VIRTIO_NET_HASH_TYPES)\n        return ctrl_err(n, \"RSS_CONFIG",
         "    if (0)\n        return ctrl_err(n, \"RSS_CONFIG", TN),
    unit("mask-not-power-of-two", "the table length is a power of two",
         NET, " || (c->table_mask & (c->table_mask + 1))", "", TN),
    unit("table-entry-not-checked", "an entry must name an existing receive queue",
         NET, "    if (last >= n->max_pairs)\n", "    if (0)\n", TN),
    unit("unclassified-not-counted", "the queue for frames without a hash must be attached too",
         NET, "    last = c->unclassified;\n", "    last = 0;\n", TN),
    unit("max-tx-not-checked", "max_tx_vq is between 1 and max_virtqueue_pairs",
         NET, "    if (!max_tx || le16toh(max_tx) > n->max_pairs)\n", "    if (0)\n", TN),
    unit("padding-refused", "Linux sends its commands with the padding of the structure",
         NET, "len > sizeof(key) || r->left < len", "len > sizeof(key) || r->left != len", TN),
    unit("rules-before-queues", "the program may only choose queues that are attached",
         NET, "int r = pairs > old ? set_pairs(n, pairs) : VMM_OK;", "int r = VMM_OK;", TN),
    unit("failure-leaves-new-rules", "a refused command changes nothing",
         NET, "        netdev_set_rss(n->net, n->rss_on ? &n->rss : NULL);\n", "", TN),
    unit("pairs-set-keeps-rss", "after VQ_PAIRS_SET the device steers automatically",
         NET, "set_steering(n, NULL, v)", "set_steering(n, n->rss_on ? &n->rss : NULL, v)", TN),
    unit("reset-keeps-rss", "a reset ends RSS", NET,
         "    netdev_set_rss(n->net, NULL);\n    n->rss_on = false;\n", "", TN),
    unit("reset-keeps-hash-types", "after a reset all hash types are disabled",
         NET, "    n->rss.hash_types = 0;\n", "", TN),
    unit("rss-without-negotiation", "RSS_CONFIG needs VIRTIO_NET_F_RSS",
         NET, "cmd == VIRTIO_NET_CTRL_MQ_RSS_CONFIG && negotiated(n, VIRTIO_NET_F_RSS)",
         "cmd == VIRTIO_NET_CTRL_MQ_RSS_CONFIG", TN),
    unit("ctrlq-ignores-rss", "with RSS alone the control queue is behind all pairs",
         NET, "f & (FEATURE(VIRTIO_NET_F_MQ) | FEATURE(VIRTIO_NET_F_RSS))",
         "f & FEATURE(VIRTIO_NET_F_MQ)", TN),
    # ---- 网络头 ----
    unit("header-stays-12-bytes", "with HASH_REPORT the header is 20 bytes",
         NET, "n->hash_report ? sizeof(struct virtio_net_rx_hdr) : HDR_LEN", "HDR_LEN", TN),
    unit("hash-value-without-type", "the header carries the type of the hash",
         NET, "    h->hash_report = htole16(rss_hash_frame(&n->rss, data, len, &v));\n",
         "    rss_hash_frame(&n->rss, data, len, &v);\n", TN),
    # ---- 命令行和接线 ----
    unit("hash-with-vhost", "vhost-net does not fill in the hash",
         NETDEVICE, "    if (outside && d->hash) {", "    if (0) {", TN),
    e2e("rss-fds-dropped", "rss-fds= lets a VMM without privileges use the program",
        TAP, "    return parse_rss_fds(o, nd->arg, nd->tap.rss_fds);\n",
        "    int fds[2];\n    nd->tap.rss_fds[0] = nd->tap.rss_fds[1] = -1;\n"
        "    return parse_rss_fds(o, nd->arg, fds);\n", "驱动协商 RSS，默认的间接表"),
    e2e("rss-not-offered", "rss=on offers VIRTIO_NET_F_RSS",
        NETDEVICE, "virtio_net_offer_rss(&d->net, d->rss, d->hash)",
        "virtio_net_offer_rss(&d->net, false, d->hash)", "收发不经过 VMM"),
    e2e("hash-not-offered", "hash=on offers VIRTIO_NET_F_HASH_REPORT",
        NETDEVICE, "virtio_net_offer_rss(&d->net, d->rss, d->hash)",
        "virtio_net_offer_rss(&d->net, d->rss, false)", "驱动协商 HASH_REPORT"),
]
