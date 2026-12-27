# tests/mutants/vhost-user-net.py — 里程碑 vhost-user-net 的源码变异体，由 tests/mutate.py 读取
#
# 判据是 QEMU docs/interop/vhost-user.rst 的 Ring states 和 OASIS VirtIO 网卡一章。环交接的次序和出错
# 的分支由 vhost_user_net_test 挡住，只有真实的后端和驱动才看得出的后果由 e2e 挡住。

U = "src/vhost/user.c"
UN = "src/vhost/user_net.c"
N = "src/virtio/net.c"
NETDEV = "src/net/netdev.c"
VU = "src/net/vhost_user.c"
VIRTIO = "src/virtio/virtio.c"
T = ["vhost_user_net_test"]
E2E = "vhost-user-net"


def m(name, breaks, file, old, new, **how):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, **(how or {"tests": T}))


MUTANTS = [
    # ---- 打开和协商 ----
    m("offer-everything", "a feature the back end lacks must not be offered", UN,
      "    vd->dev_features &= ~FRAME_FEATURES | u->vu.features;\n", ""),
    m("offer-ring-features", "nor a ring feature it lacks", UN,
      "    vd->core_features_off = RING_FEATURES & ~u->vu.features;\n", ""),
    m("core-features-kept", "core_features_off hides features of the virtio core", VIRTIO,
      "& ~vd->core_features_off", ""),
    m("offer-guest-offloads", "offloads cannot change while the back end runs", UN,
      "    vd->dev_features &= ~BIT(VIRTIO_NET_F_CTRL_GUEST_OFFLOADS);\n", ""),
    m("ack-unknown-features", "the back end must not get features it did not offer", UN,
      "f & u->vu.features", "f"),
    m("pairs-unchecked", "more pairs than the back end has cannot work", UN,
      "    if (u->n->max_pairs <= max)\n", "    if (1)\n"),
    m("pairs-counted-as-queues", "GET_QUEUE_NUM of a NIC counts pairs", UN,
      "    if (u->n->max_pairs <= max)\n", "    if (2 * u->n->max_pairs <= max)\n"),
    m("queue-num-without-mq", "without VIRTIO_NET_F_MQ there is one pair", UN,
      "    uint64_t max = 1;\n\n    if ((u->vu.features & BIT(VIRTIO_NET_F_MQ)) &&\n        "
      "vhost_user_max_queues(&u->vu, &max) != VMM_OK)\n",
      "    uint64_t max = 128;\n\n    if ((u->vu.features & BIT(VIRTIO_NET_F_MQ)) &&\n        "
      "vhost_user_max_queues(&u->vu, &max) != VMM_OK)\n"),
    # ---- 环 ----
    m("all-receive-rings-on", "only the pairs in use receive", UN,
      "(qi & 1) || qi / 2 < rx_pairs", "true"),
    m("send-rings-off", "a disabled send ring drops the frames the driver already queued", UN,
      "(qi & 1) || qi / 2 < rx_pairs", "qi / 2 < rx_pairs"),
    m("pairs-off-by-one", "pair number rx_pairs does not receive", UN,
      "2 * p, p < rx_pairs)", "2 * p, p <= rx_pairs)"),
    m("rx-ring-number", "receive ring p has number 2p", UN,
      "vhost_user_ring_enable(&u->vu, 2 * p, p < rx_pairs)",
      "vhost_user_ring_enable(&u->vu, 2 * p + 1, p < rx_pairs)"),
    m("enable-repeated", "an enabled ring is not enabled again", U,
      "return vu->ring[qi].enabled == on ? VMM_OK : ring_enable(vu, qi, on);",
      "return ring_enable(vu, qi, on);"),
    m("half-the-rings-stopped", "every ring must stop before the guest reuses its memory", UN,
      "    for (qi = 0; qi < 2 * u->pairs; qi++) {\n", "    for (qi = 0; qi < u->pairs; qi++) {\n"),
    m("kicks-not-handed-over", "nobody but the back end reads the kicks", UN,
      "        virtio_queue_set_offloaded(vd, qi, true);\n", "        ;\n"),
    m("kicks-not-taken-back", "kicks come back when the rings stop", UN,
      "        virtio_queue_set_offloaded(&u->n->vd, qi, false);\n", ""),
    m("failed-start-goes-on", "a refused ring stops the others", UN,
      "    if (r != VMM_OK)\n        un_stop(h);\n    return r;\n", "    return r;\n"),
    m("stop-waits-for-buffers", "receive buffers do not complete, waiting would never end", UN,
      "    u->vu.lost = un_lost;\n", "    u->vu.lost = un_lost;\n    u->vu.completes = true;\n"),
    m("irq-routing-ignored", "a changed MSI-X route needs another eventfd", UN,
      "    vhost_user_irq_routing_changed(&to_net(h)->vu);\n", "    (void)h;\n"),
    m("late-kick-eaten", "a kick read after the hand-over still reaches the other process", VIRTIO,
      "    if (q->offloaded)\n        queue_signal(q);\n", "", tests=["vhost_net_test"]),
    # ---- 后端不在了 ----
    m("lost-silently", "a lost back end is an unplugged cable", UN,
      "    virtio_net_link_down((struct virtio_net *)vu->vd);\n", "    (void)vu;\n"),
    m("lost-fails-commands", "commands to an unplugged NIC succeed", UN,
      "    return u->vu.dead ? VMM_OK : r;\n", "    (void)u;\n    return r;\n"),
    m("link-down-untold", "the driver learns about the link from a config interrupt", N,
      "    n->cfg.status &= ~htole16(VIRTIO_NET_S_LINK_UP);\n    virtio_config_changed(&n->vd);\n",
      "    n->cfg.status &= ~htole16(VIRTIO_NET_S_LINK_UP);\n"),
    # ---- 命令行 ----
    m("pcap-accepted", "frames that do not pass this process cannot be recorded", NETDEV,
      '    if (netdev_is_outside(nd)) {\n        vmm_err("--netdev %s: pcap=',
      '    if (nd->vhost) {\n        vmm_err("--netdev %s: pcap='),
    m("any-frontend", "a NIC without virtqueues cannot use it", NETDEV,
      "    if (netdev_is_outside(nd) && !nd->fe.outside) {\n",
      "    if (nd->vhost && !nd->fe.outside) {\n"),
    m("empty-path", "path= must name a socket", VU, "!path[0] || ", ""),
    # ---- 真实的后端 ----
    m("e2e-one-pair-receives", "VQ_PAIRS_SET enables the other pairs", UN,
      "2 * p, p < rx_pairs)", "2 * p, p < 1)", suite=E2E,
      case="两对队列：CPU 1 发的帧经第 1 对来回"),
    m("e2e-no-offload", "segmentation reaches the other side undone", UN,
      "    vd->dev_features &= ~FRAME_FEATURES | u->vu.features;\n",
      "    vd->dev_features &= ~FRAME_FEATURES | (u->vu.features & ~BIT(VIRTIO_NET_F_HOST_TSO4));\n",
      suite=E2E, case="两台虚拟机经 testpmd 相连：内容对，一帧平均带着几个 MTU 的数据"),
    m("e2e-link-stays-up", "the guest sees that the back end is gone", UN,
      "    virtio_net_link_down((struct virtio_net *)vu->vd);\n", "    (void)vu;\n",
      suite=E2E, case="passt 被杀：VMM 说清丢了谁，guest 看到网线断开，磁盘照常，驱动能重新绑定"),
]
