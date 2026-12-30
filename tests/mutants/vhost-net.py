# tests/mutants/vhost-net.py — 里程碑 vhost-net 的源码变异体，由 tests/mutate.py
# 读取
#
# 交给 vhost 的参数和各个动作的次序由 vhost_net_test 挡住（判据是 linux
# drivers/vhost/net.c、OASIS VirtIO 的 Network Device 一节）；TAP 的过滤、排空和
# 关闭次序由 netdev_test 在真实 TAP 上挡住；evl_mod 跨线程由 event_loop_test 挡住。

VN = "src/vhost/net.c"
VHOST = "src/vhost/vhost.c"
NET = "src/virtio/net.c"
VIO = "src/virtio/virtio.c"
NETDEV = "src/net/netdev.c"
TAP = "src/net/tap.c"
EVL = "src/io/event_loop.c"
TV = ["vhost_net_test"]
TD = ["netdev_test"]

MUTANTS = [
    # 数据照样能到达，只有整机里数线程和中断才看得出是谁在处理。
    dict(
        name="tap-ignores-vhost",
        breaks="vhost=on creates one kernel worker per queue pair",
        file=TAP,
        old="    return parse_rss_fds(o, nd->arg, nd->tap.rss_fds);\n",
        new="    nd->vhost = false;\n    return parse_rss_fds(o, nd->arg, nd->tap.rss_fds);\n",
        suite="vhost-net",
        case="每对队列一个 vhost 线程",
    ),
    dict(
        name="pci-always-relays",
        breaks="a routed MSI-X vector lets vhost signal KVM without the I/O thread",
        file="src/virtio/pci_transport.c",
        old="    return pci_msix_irqfd(&vp->pci, v);\n",
        new="    (void)v;\n    return -1;\n",
        suite="vhost-net",
        case="中断由 vhost 经 irqfd 直接进 KVM",
    ),
    # ---- 打开 ----
    dict(
        name="no-owner",
        breaks="vhost refuses every request before VHOST_SET_OWNER",
        file=VHOST,
        old="    if (vhost_ioctl(fd, VHOST_SET_OWNER, NULL, name, \"VHOST_SET_OWNER\") ||\n        vhost_ioctl(",
        new="    if (vhost_ioctl(",
        tests=TV,
    ),
    dict(
        name="features-not-checked",
        breaks="a feature offered to the guest must be implemented by vhost-net",
        file=VHOST,
        old="    if ((f & need) != need) {\n",
        new="    if (0) {\n",
        tests=TV,
    ),
    dict(
        name="mem-table-first-slot-only",
        breaks="buffers may be in any RAM slot, the table needs all of them",
        file=VHOST,
        old="        m->regions[m->nregions++] = (struct",
        new="        m->regions[m->nregions = 0, m->nregions++] = (struct",
        tests=TV,
    ),
    # ---- 启动 ----
    dict(
        name="vhost-adds-header",
        breaks="the TAP supplies the virtio-net header, vhost must only get the negotiated ring features",
        file=VN,
        old="    uint64_t f = vn->vd->driver_features & VQ_FEATURES;\n",
        new="    uint64_t f = (vn->vd->driver_features & VQ_FEATURES) | BIT(VHOST_NET_F_VIRTIO_NET_HDR);\n",
        tests=TV,
    ),
    dict(
        name="start-without-drain",
        breaks="frames that arrived before DRIVER_OK may use offloads the guest did not negotiate",
        file=VN,
        old="    if (netdev_rx_drain(vn->nd) != VMM_OK)\n        return VMM_ERR_SYS;\n",
        new="",
        tests=TV,
    ),
    dict(
        name="kick-stays-polled",
        breaks="the I/O thread must not consume kicks of a queue vhost processes",
        file=VIO,
        old="    evl_mod(queue_loop(q), q->kick_fd, on ? 0 : EPOLLIN);\n",
        new="",
        tests=TV,
    ),
    dict(
        name="receive-on-all-pairs",
        breaks="after DRIVER_OK only the first pair receives until VQ_PAIRS_SET",
        file=VN,
        old="p < rx_pairs) != VMM_OK)",
        new="true) != VMM_OK)",
        tests=TV,
    ),
    dict(
        name="ctrl-queue-to-vhost",
        breaks="without MQ queue 2 is the control queue and stays in this process",
        file=NET,
        old="n->mq ? n->max_pairs : 1, n->pairs)",
        new="n->max_pairs, n->pairs)",
        tests=TV,
    ),
    dict(
        name="start-failure-ignored",
        breaks="a device whose queues vhost refused needs a reset",
        file=NET,
        old="        virtio_device_error(vd, \"whoever processes the queues did not take them\");\n",
        new="        (void)vd;\n",
        tests=TV,
    ),
    dict(
        name="start-failure-keeps-running",
        breaks="a failed start leaves no queue with vhost",
        file=VN,
        old="    if (r != VMM_OK) {\n        vn_stop(h);\n        return r;",
        new="    if (r != VMM_OK) {\n        return r;",
        tests=TV,
    ),
    # ---- 停止 ----
    dict(
        name="reset-keeps-vhost",
        breaks="after a reset the kernel must not touch guest memory",
        file=NET,
        old="    if (n->handler)\n        n->handler->ops->stop(n->handler);\n",
        new="",
        tests=TV,
    ),
    dict(
        name="kick-not-returned",
        breaks="after a reset the kick belongs to this process again",
        file=VHOST,
        old="    virtio_queue_set_offloaded(q->call.vd, q->call.qi, false);\n",
        new="",
        tests=TV,
    ),
    dict(
        name="kick-not-unbound",
        breaks="vhost lets go of a kick that may belong to the control queue next time",
        file=VHOST,
        old="        vq_ioctl(q, VHOST_SET_VRING_KICK, &kick, \"VHOST_SET_VRING_KICK\");\n",
        new="        (void)kick;\n",
        tests=TV,
    ),
    dict(
        name="stale-error-kept",
        breaks="an error from before the reset must not hit the restarted device",
        file=VHOST,
        old="        vhost_eventfd_read(q->err_fd, q->call.vd->name);\n",
        new="",
        tests=TV,
    ),
    # ---- 控制命令 ----
    dict(
        name="pairs-detach-while-receiving",
        breaks="vhost may still hold prefetched frames, so it stops before the TAP queue is detached",
        file=NET,
        old="    if (v < n->pairs && outside_set_rx(n, v) != VMM_OK) {\n",
        new="    if (0) {\n",
        tests=TV,
    ),
    dict(
        name="pairs-no-receive",
        breaks="VQ_PAIRS_SET with more pairs starts receiving on them",
        file=NET,
        old="    n->pairs = v;\n    return outside_set_rx(n, v);\n",
        new="    n->pairs = v;\n    return VMM_OK;\n",
        tests=TV,
    ),
    dict(
        name="offloads-without-drain",
        breaks="frames queued before an offload is turned off must not reach the guest",
        file=NET,
        old="                 (n->guest_offloads & ~offloads);\n",
        new="                 false;\n",
        tests=TV,
    ),
    dict(
        name="undrained-silent",
        breaks="a card that stopped receiving for good must tell the driver",
        file=NET,
        old='        virtio_data_error(&n->vd, "frames queued in the TAP cannot be dropped");\n',
        new="",
        tests=TV,
    ),
    dict(
        name="rx-lost-silent",
        breaks="receiving that cannot be resumed must be reported to the driver",
        file=NET,
        old='    virtio_data_error(&n->vd, "receiving cannot be resumed");\n',
        new="",
        tests=TV,
    ),
    dict(
        name="filter-without-own-mac",
        breaks="frames to the device's own address pass the filter",
        file=NET,
        old="        memcpy(a[c++], mac, ETH_ALEN);\n",
        new="",
        tests=TV,
    ),
    dict(
        name="filter-without-broadcast",
        breaks="broadcast frames pass the filter, the TAP only knows listed addresses",
        file=NET,
        old="        memset(a[c++], 0xFF, ETH_ALEN);\n",
        new="",
        tests=TV,
    ),
    dict(
        name="filter-overflow-ignored",
        breaks="a unicast table that does not fit must widen the filter",
        file=NET,
        old="    if (!f->promisc && !f->uni_overflow) {\n        memcpy(a[c++]",
        new="    if (!f->promisc) {\n        memcpy(a[c++]",
        tests=TV,
    ),
    # ---- 中断和错误 ----
    dict(
        name="call-not-synced",
        breaks="the call eventfd follows the transport's interrupt routing",
        file=NET,
        old="        n->handler->ops->irq_routing_changed(n->handler);\n",
        new="        (void)n;\n",
        tests=TV,
    ),
    dict(
        name="call-relay-swallowed",
        breaks="without an irqfd the I/O thread relays vhost's interrupts",
        file=VHOST,
        old="    virtio_queue_raise(c->vd, c->qi);\n",
        new="",
        tests=TV,
    ),
    dict(
        name="vring-err-ignored",
        breaks="a queue vhost cannot process makes the device need a reset",
        file=VN,
        old="    virtio_device_error(vd, \"vhost-net reported an error\");\n",
        new="",
        tests=TV,
    ),
    dict(
        name="vring-err-not-registered",
        breaks="vhost gets the error eventfd of every queue",
        file=VHOST,
        old="        vq_ioctl(q, VHOST_SET_VRING_ERR, &err, \"VHOST_SET_VRING_ERR\") != VMM_OK ||\n",
        new="        err.fd < 0 ||\n",
        tests=TV,
    ),
    # ---- 后端 ----
    dict(
        name="vhost-tap-still-polled",
        breaks="with vhost=on only vhost-net reads the TAP",
        file=NETDEV,
        old="    for (i = 0; i < nd->nr_queues && !nd->vhost; i++) {\n        r = register_queue(",
        new="    for (i = 0; i < nd->nr_queues; i++) {\n        r = register_queue(",
        tests=TD,
    ),
    dict(
        name="vhost-any-frontend",
        breaks="a NIC without virtqueues cannot use vhost=on",
        file=NETDEV,
        old="    if (netdev_is_outside(nd) && !nd->fe.outside) {\n",
        new="    if (0) {\n",
        tests=TD,
    ),
    dict(
        name="allmulti-lost",
        breaks="allmulti lets every multicast frame pass the TAP filter",
        file=TAP,
        old="    f->flags = allmulti ? TUN_FLT_ALLMULTI : 0;\n",
        new="    f->flags = 0;\n",
        tests=TD,
    ),
    dict(
        name="drain-nothing",
        breaks="netdev_rx_drain removes the frames queued so far",
        file=TAP,
        old="        for (left = len; left > 0; left--, dropped++) {\n",
        new="        for (left = 0; left > 0; left--, dropped++) {\n",
        tests=TD,
    ),
    dict(
        name="close-fd-first",
        breaks="the frontend stops vhost-net before the queue fds are closed",
        file=NETDEV,
        old="    if (nd->fe.close)\n        nd->fe.close(nd->opaque);\n",
        new="",
        tests=TD,
    ),
    dict(
        name="stale-tap-filter",
        breaks="a persistent TAP keeps the filter of its previous user, opening clears it",
        file=TAP,
        old="    if (ioctl(fd, TUNSETTXFILTER, &accept_all) < 0) {\n",
        new="    (void)accept_all;\n    if (0) {\n",
        tests=TD,
    ),
    dict(
        name="evl-mod-never-off",
        breaks="evl_mod with events=0 stops dispatching the fd",
        file=EVL,
        old="    ev.events = events;\n    pthread_mutex_lock(",
        new="    ev.events = events ? events : EPOLLIN;\n    pthread_mutex_lock(",
        tests=["event_loop_test"],
    ),
]
