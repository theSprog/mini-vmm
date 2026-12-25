# tests/mutants/virtio-net-mq.py — 里程碑 virtio-net-mq 的源码变异体，由
# tests/mutate.py 读取
#
# 设备侧（队列编号、控制队列位置、VQ_PAIRS_SET、复位、收发对和 TAP 队列的
# 对应）由 virtio_net_test 挡住，判据是 OASIS VirtIO 的 Network Device 一节；
# 后端侧（多队列 TAP 的打开、挂摘、按队列收发）由 netdev_test 在真实的多队列
# TAP 上挡住，判据是 linux drivers/net/tun.c。
#
# e1000 拒绝多队列 netdev 只有整机启动时看得到，是 e2e mutant（suite=），只在
# 点名运行或带 --e2e 时跑：
#   tests/mutate.py virtio-net-mq

NET = "src/virtio/net.c"
NETDEV = "src/net/netdev.c"
TAP = "src/net/tap.c"
E1000 = "src/devices/pci/e1000.c"
TN = ["virtio_net_test"]
TD = ["netdev_test"]

MUTANTS = [
    # ---- 设备：feature 与配置空间 ----
    dict(
        name="mq-not-offered",
        breaks="5.1.3: a device with N > 1 pairs offers VIRTIO_NET_F_MQ",
        file=NET,
        old="    vd->dev_features = OFFERED | (n->max_pairs > 1 ? FEATURE(VIRTIO_NET_F_MQ) : 0);\n",
        new="    vd->dev_features = OFFERED;\n",
        tests=TN,
    ),
    dict(
        name="mq-offered-single",
        breaks="queues=1 keeps the guest view of a single-queue NIC",
        file=NET,
        old="    vd->dev_features = OFFERED | (n->max_pairs > 1 ? FEATURE(VIRTIO_NET_F_MQ) : 0);\n",
        new="    vd->dev_features = OFFERED | FEATURE(VIRTIO_NET_F_MQ);\n",
        tests=TN,
    ),
    dict(
        name="config-without-max-pairs",
        breaks="5.1.4: max_virtqueue_pairs exists when MQ is offered",
        file=NET,
        old="n->max_pairs > 1 ? VIRTIO_NET_CONFIG_LEN_MQ : VIRTIO_NET_CONFIG_LEN;\n",
        new="VIRTIO_NET_CONFIG_LEN;\n",
        tests=TN,
    ),
    dict(
        name="max-pairs-zero",
        breaks="5.1.4.1: the device sets max_virtqueue_pairs between 1 and 0x8000",
        file=NET,
        old="    n->cfg.max_virtqueue_pairs = htole16((uint16_t)n->max_pairs);\n",
        new="",
        tests=TN,
    ),
    dict(
        name="mq-without-ctrl-vq",
        breaks="5.1.3.1: VIRTIO_NET_F_MQ requires VIRTIO_NET_F_CTRL_VQ",
        file=NET,
        old="    { VIRTIO_NET_F_MQ,                   VIRTIO_NET_F_CTRL_VQ },\n",
        new="",
        tests=TN,
    ),
    dict(
        name="too-many-pairs-accepted",
        breaks="2N+1 queues must fit the transport's queue table",
        file=NET,
        old="    if (dev->net->nr_queues > VIRTIO_NET_MAX_PAIRS) {\n",
        new="    if (0) {\n",
        tests=TN,
    ),
    # ---- 设备：队列角色 ----
    dict(
        name="ctrl-queue-fixed",
        breaks="5.1.2: with MQ the control queue is 2N",
        file=NET,
        old="    return n->mq ? 2 * n->max_pairs : VIRTIO_NET_CTRLQ;\n",
        new="    return VIRTIO_NET_CTRLQ;\n",
        tests=TN,
    ),
    dict(
        name="tx-always-pair-0",
        breaks="transmit queue 2k+1 belongs to pair k",
        file=NET,
        old="        return tx_run(n, qi / 2);\n",
        new="        return tx_run(n, 0);\n",
        tests=TN,
    ),
    dict(
        name="tx-tap-queue-0",
        breaks="frames of pair k leave on TAP queue k, so the kernel steers the replies back to k",
        file=NET,
        old="        netdev_send(n->net, k, p->iov, cnt + 1);\n",
        new="        netdev_send(n->net, 0, p->iov, cnt + 1);\n",
        tests=TN,
    ),
    dict(
        name="rx-into-queue-0",
        breaks="frames from TAP queue k go to receive queue k",
        file=NET,
        old="    r = rx_put(n, qi, &h, data, len);\n    /*",
        new="    r = rx_put(n, 0, &h, data, len);\n    /*",
        tests=TN,
    ),
    dict(
        name="batch-end-flushes-queue-0",
        breaks="the batch end publishes and signals the receive queue the batch went to",
        file=NET,
        old="        vq_flush(queue(n, 2 * qi));\n        virtio_queue_notify(&n->vd, 2 * qi);\n",
        new="        vq_flush(queue(n, 0));\n        virtio_queue_notify(&n->vd, 0);\n",
        tests=TN,
    ),
    dict(
        name="refill-resumes-tap-queue-0",
        breaks="a refill of receive queue 2k resumes TAP queue k",
        file=NET,
        old="    netdev_rx_resume(n->net, qi / 2);\n",
        new="    netdev_rx_resume(n->net, 0);\n",
        tests=TN,
    ),
    dict(
        name="rx-on-unused-pairs",
        breaks="5.1.6.5.6.1: no packets on receive queues beyond virtqueue_pairs",
        file=NET,
        old="    if (qi >= n->pairs) {\n",
        new="    if (0) {\n",
        tests=TN,
    ),
    # ---- 设备：VQ_PAIRS_SET 与复位 ----
    dict(
        name="pairs-set-above-max",
        breaks="5.1.6.5.6.1: virtqueue_pairs above max_virtqueue_pairs is refused",
        file=NET,
        old="    if (v < VIRTIO_NET_CTRL_MQ_VQ_PAIRS_MIN || v > n->max_pairs)\n",
        new="    if (v < VIRTIO_NET_CTRL_MQ_VQ_PAIRS_MIN || v > VIRTIO_NET_CTRL_MQ_VQ_PAIRS_MAX)\n",
        tests=TN,
    ),
    dict(
        name="pairs-set-zero",
        breaks="5.1.6.5.6.1: virtqueue_pairs 0 is refused",
        file=NET,
        old="    if (v < VIRTIO_NET_CTRL_MQ_VQ_PAIRS_MIN || v > n->max_pairs)\n",
        new="    if (v > n->max_pairs)\n",
        tests=TN,
    ),
    dict(
        name="pairs-set-tap-ignored",
        breaks="VQ_PAIRS_SET attaches or detaches the TAP queues",
        file=NET,
        old="    r = netdev_set_queues(n->net, v);\n",
        new="    r = VMM_OK;\n",
        tests=TN,
    ),
    dict(
        name="pairs-set-no-rollback",
        breaks="a refused VQ_PAIRS_SET leaves the TAP at the old count",
        file=NET,
        old="    else\n        netdev_set_queues(n->net, n->pairs);\n",
        new="",
        tests=TN,
    ),
    dict(
        name="pairs-set-not-applied",
        breaks="VQ_PAIRS_SET changes the pairs in use",
        file=NET,
        old="    if (r == VMM_OK)\n        n->pairs = v;\n    else\n",
        new="    if (r != VMM_OK)\n",
        tests=TN,
    ),
    dict(
        name="reset-keeps-pairs",
        breaks="5.1.6.5.6.1: after reset only the first pair is used",
        file=NET,
        old="    n->pairs = 1;\n    netdev_set_queues(n->net, 1);\n",
        new="    netdev_set_queues(n->net, 1);\n",
        tests=TN,
    ),
    dict(
        name="reset-keeps-tap-queues",
        breaks="after reset the TAP keeps only its first queue attached",
        file=NET,
        old="    n->pairs = 1;\n    netdev_set_queues(n->net, 1);\n",
        new="    n->pairs = 1;\n",
        tests=TN,
    ),
    # ---- 后端：多队列 TAP ----
    dict(
        name="tap-not-multi-queue",
        breaks="tun_set_iff: every queue of a multi-queue TAP opens with IFF_MULTI_QUEUE",
        file=TAP,
        old="                    (multi ? IFF_MULTI_QUEUE : 0);\n",
        new="                    0;\n",
        tests=TD,
    ),
    dict(
        name="open-attaches-all",
        breaks="netdev_open leaves only the queues set by netdev_set_queues attached",
        file=NETDEV,
        old="    r = netdev_set_queues(nd, want);\n",
        new="    r = VMM_OK;\n",
        tests=TD,
    ),
    dict(
        name="detach-not-issued",
        breaks="a detached queue gets no more frames (TUNSETQUEUE IFF_DETACH_QUEUE)",
        file=NETDEV,
        old="        if (tap_set_queue(nd->id, nd->ifname, nd->q[nd->nr_attached - 1].fd, false) != VMM_OK)\n",
        new="        if (0)\n",
        tests=TD,
    ),
    dict(
        name="attach-not-issued",
        breaks="an attached queue shares the flows (TUNSETQUEUE IFF_ATTACH_QUEUE)",
        file=NETDEV,
        old="        if (tap_set_queue(nd->id, nd->ifname, nd->q[nd->nr_attached].fd, true) != VMM_OK)\n",
        new="        if (0)\n",
        tests=TD,
    ),
    dict(
        name="send-on-queue-0",
        breaks="tun_flow_update records the queue a flow was written on",
        file=NETDEV,
        old="    struct netdev_queue *q = &nd->q[qi];\n    size_t want = 0;\n",
        new="    struct netdev_queue *q = &nd->q[0];\n    size_t want = 0;\n",
        tests=TD,
    ),
    dict(
        name="rx-reports-queue-0",
        breaks="the frontend learns which TAP queue a frame came from",
        file=NETDEV,
        old="nd->fe.receive(nd->opaque, q->index, q->rxbuf, len);\n",
        new="nd->fe.receive(nd->opaque, 0, q->rxbuf, len);\n",
        tests=TD,
    ),
    dict(
        name="no-per-queue-stats",
        breaks="per-queue frame counts at close show where the kernel steered the flows",
        file=NETDEV,
        old="    for (i = 0; nd->nr_queues > 1 && i < nd->nr_queues; i++)\n",
        new="    for (i = 0; 0 && i < nd->nr_queues; i++)\n",
        tests=TD,
    ),
    # ---- e2e ----
    dict(
        name="e1000-takes-queues",
        breaks="the 82540EM has one queue pair, a multi-queue netdev is refused",
        file=E1000,
        old="    if (d->net->nr_queues > 1) {\n",
        new="    if (0) {\n",
        suite="virtio-net-mq",
        case="e1000 拒绝 queues>1 的 netdev",
    ),
]
