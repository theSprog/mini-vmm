# tests/mutants/iothread-mq.py — 里程碑 iothread-mq 的源码变异体，由 tests/mutate.py 读取

LOCK = "src/lock.c"
CORE = "src/virtio/virtio.c"
TRANSPORT = "src/virtio/pci_transport.c"
PCI = "src/pci/pci.c"
IOTHREAD = "src/io/iothread.c"
BLK = "src/virtio/blk.c"
NET = "src/virtio/net.c"
NETDEVICE = "src/virtio/net_device.c"
NETDEV = "src/net/netdev.c"
SCSI = "src/virtio/scsi.c"
THREADS = "virtio_threads_test"


def m(name, breaks, file, old, new, tests):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=[tests])


MUTANTS = [
    # ---- 锁 ----
    m("order-not-checked", "an outer lock must not be taken while holding an inner one", LOCK,
      "    if (top && l->rank <= top->rank) {", "    if (0) {", "lock_test"),
    m("same-rank-allowed", "two locks of one rank must not nest", LOCK,
      "l->rank <= top->rank", "l->rank < top->rank", "lock_test"),
    m("forget-pops-the-top", "releasing an outer lock first keeps the inner one", LOCK,
      "    for (; i < t_nr_held; i++)\n        t_held[i - 1] = t_held[i];\n", "", "lock_test"),
    m("release-unchecked", "only the holder releases a lock", LOCK,
      "    if (i == 0) {", "    if (0) {", "lock_test"),
    m("yield-noop", "a waiting thread uses the lock before lock_yield returns", LOCK,
      "    if (atomic_load(&l->waiting) == 0)\n", "    if (1)\n", "lock_test"),
    m("yield-without-waiter", "lock_yield does not sleep when nobody waits", LOCK,
      "    if (atomic_load(&l->waiting) == 0)\n        return;\n", "", "lock_test"),
    m("release-wakes-nobody", "a release wakes the threads that yielded", LOCK,
      "        pthread_cond_broadcast(&l->served_cond);\n", "        ;\n", "lock_test"),

    # ---- 队列的组 ----
    m("groups-share-the-io-lock", "a group is processed without the I/O lock", CORE,
      "    return q->group ? &q->group->lock : &q->vd->vm->io_lock;",
      "    return &q->vd->vm->io_lock;", THREADS),
    m("groups-share-the-main-loop", "a group is processed on its own event loop", CORE,
      "    return q->group && q->group->loop ? q->group->loop : q->vd->loop;",
      "    return q->vd->loop;", THREADS),
    m("yield-skipped-with-a-group", "a thread waiting for a group gets in between batches", CORE,
      "    if (!exclusive && queue_run(q))\n",
      "    if (!exclusive && queue_run(q) && !q->group)\n", THREADS),

    # ---- 停下数据面 ----
    m("reset-without-pause", "a reset returns after the requests in flight are done", CORE,
      "    virtio_pause(vd);\n    device_reset(vd);\n    vd->transport->reset(vd);\n"
      "    virtio_resume(vd);\n",
      "    device_reset(vd);\n    vd->transport->reset(vd);\n", THREADS),
    m("status-without-pause", "status changes are not seen half way through a batch", CORE,
      "    virtio_pause(vd);\n    status_advance(vd, val);\n    virtio_resume(vd);\n",
      "    status_advance(vd, val);\n", THREADS),
    m("disable-without-pause", "a disabled queue is not being processed", CORE,
      "    virtio_pause(vd);\n    if (vd->hooks)\n        vd->hooks->queue_disabled(vd, qi);\n"
      "    vq_reset(&q->vq);\n    q->enabled = false;\n    virtio_resume(vd);\n",
      "    vq_reset(&q->vq);\n    q->enabled = false;\n", THREADS),
    m("error-without-pause", "NEEDS_RESET stops the other groups", CORE,
      "    virtio_pause(vd);\n    set_needs_reset(vd);\n    virtio_resume(vd);\n",
      "    set_needs_reset(vd);\n", THREADS),
    m("offload-without-pause", "a queue that was handed over is not being processed here", CORE,
      "    virtio_pause(vd);\n    q->offloaded = on;\n    virtio_resume(vd);\n",
      "    q->offloaded = on;\n", THREADS),
    m("dma-without-pause", "clearing Bus Master waits for the accesses in flight", CORE,
      "    virtio_pause(vd);\n    vd->dma_blocked = !allowed;\n    virtio_resume(vd);\n",
      "    vd->dma_blocked = !allowed;\n", THREADS),
    m("only-the-first-group-paused", "a pause stops every group", CORE,
      "    for (i = 0; i < vd->nr_groups; i++)\n        lock_take(&vd->groups[i].lock);\n}\n\n"
      "void virtio_resume(struct virtio_dev *vd)\n{\n    unsigned i;\n\n"
      "    if (--vd->pause_depth)\n        return;\n    for (i = 0; i < vd->nr_groups; i++)\n",
      "    for (i = 0; i < 1 && i < vd->nr_groups; i++)\n        lock_take(&vd->groups[i].lock);\n}\n\n"
      "void virtio_resume(struct virtio_dev *vd)\n{\n    unsigned i;\n\n"
      "    if (--vd->pause_depth)\n        return;\n    for (i = 0; i < 1 && i < vd->nr_groups; i++)\n",
      THREADS),
    m("bus-master-write-not-forwarded", "the device follows the Bus Master bit", PCI,
      "    if (d->bus_master_changed && pci_bus_master_enabled(d) != master)\n"
      "        d->bus_master_changed(d, !master);\n", "    (void)master;\n",
      THREADS),
    m("bus-master-reset-not-forwarded", "a system reset turns Bus Master off", PCI,
      "        if (d->bus_master_changed && pci_bus_master_enabled(d))\n"
      "            d->bus_master_changed(d, false);\n", "", THREADS),

    # ---- 数据面的错误 ----
    m("data-error-not-reported", "the driver sees NEEDS_RESET", CORE,
      "    lock_release(queue_lock(&vd->queues[qi]));\n    if (atomic_load(&vd->failure))\n"
      "        report_failure(vd);\n",
      "    lock_release(queue_lock(&vd->queues[qi]));\n", THREADS),
    m("error-survives-reset", "an error from before a reset does not break the device after it",
      CORE, "    atomic_store(&vd->failure, NULL);\n", "", THREADS),
    m("work-goes-on-after-an-error", "no queue is processed once an error is known", CORE,
      " &&\n           !atomic_load(&vd->failure);", ";", THREADS),

    # ---- 中断 ----
    m("vector-read-unlocked", "an interrupt uses a consistent view of the vector", TRANSPORT,
      "    lock_take(&vp->pci.irq_lock);\n    *vector = v;\n    lock_release(&vp->pci.irq_lock);\n",
      "    *vector = v;\n", THREADS),

    # ---- --iothread 与 iothreads= ----
    m("id-prefix-matches", "a reference names the whole id", IOTHREAD,
      "strlen(its[i]->id) == len && ", "", "iothread_test"),
    m("duplicate-id", "two threads with one id are refused", IOTHREAD,
      "        if (find(its, i, its[i]->id, strlen(its[i]->id))) {", "        if (0) {",
      "iothread_test"),
    m("thread-listed-twice", "a device lists a thread at most once", IOTHREAD,
      "        if (listed(d, &t->loop)) {", "        if (0) {", "iothread_test"),
    m("first-mistake-only", "every device with a wrong list is reported", IOTHREAD,
      "    for (i = 0; i < nr_devs; i++)\n        if (devs[i]",
      "    for (i = 0; i < nr_devs && r == VMM_OK; i++)\n        if (devs[i]", "iothread_test"),
    m("threads-unnamed", "a thread carries the id in its name", IOTHREAD,
      "        r = evl_start(&its[i]->loop, name);", "        r = evl_start(&its[i]->loop, \"io\");",
      "iothread_test"),
    m("all-groups-on-the-first-thread", "groups take the listed threads in turn", CORE,
      "        vd->groups[i].loop = loops[i % nr];", "        vd->groups[i].loop = loops[0];",
      "virtio_blk_test"),

    # ---- 设备 ----
    m("blk-one-group", "every queue of a disk has a lock of its own", BLK,
      "        vd->queues[i].group = &vd->groups[i];", "        vd->queues[i].group = &vd->groups[0];",
      "virtio_blk_test"),
    m("blk-shared-scratch", "queues do not share the arrays of a request", BLK,
      ".iov = b->scratch[qi].iov,", ".iov = b->scratch[0].iov,", "virtio_blk_test"),
    m("net-one-group", "every queue pair has a lock of its own", NET,
      "        vd->queues[i].group = &vd->groups[i / 2];", "        vd->queues[i].group = &vd->groups[0];",
      "virtio_net_test"),
    m("net-shared-scratch", "pairs do not share the arrays of a frame", NET,
      "    struct vq_elem e = { .seg = n->pair[k].seg,", "    struct vq_elem e = { .seg = n->pair[0].seg,",
      "virtio_net_test"),
    m("ctrl-not-exclusive", "a control command does not run next to the data queues", NET,
      "    return qi == ctrl_index((struct virtio_net *)vd);", "    return (void)vd, (void)qi, false;",
      "virtio_net_test"),
    m("exclusive-without-pause", "an exclusive queue runs while the device is stopped", CORE,
      "    virtio_pause(vd);\n    virtio_settle(vd);\n    more = queue_run(q);\n    virtio_resume(vd);\n",
      "    virtio_settle(vd);\n    more = queue_run(q);\n", "virtio_net_test"),
    m("vhost-with-iothreads", "iothreads= is refused when this process does not process the queues", NETDEVICE,
      "    if (outside && dev->nr_iothreads) {", "    if (0) {", "virtio_net_test"),
    m("more-threads-than-groups", "a thread without work is refused", CORE,
      "    if (nr > vd->nr_groups) {", "    if (0) {", "virtio_blk_test"),
    m("one-group-misses-queues", "queues that share state are all in the group", CORE,
      "    vd->nr_groups = 1;\n    for (i = 0; i < vd->nr_queues; i++)",
      "    vd->nr_groups = 1;\n    for (i = 1; i < vd->nr_queues; i++)", "virtio_scsi_test"),
    m("scsi-sizes-change-while-busy", "cdb_size does not change under a command", SCSI,
      "    virtio_pause(vd);\n    memcpy((uint8_t *)&s->cfg + off, buf, len);\n    virtio_resume(vd);\n",
      "    memcpy((uint8_t *)&s->cfg + off, buf, len);\n", "virtio_scsi_test"),
    m("tap-on-one-loop", "TAP queue k is read on the thread of pair k", NETDEV,
      "        nd->q[i].loop = loops[i % nr];", "        nd->q[i].loop = loops[0];", "netdev_test"),
    # ---- 真实 guest 里整个设备交给一个线程 ----
    dict(
        name="e2e-fs-on-main-loop",
        breaks="iothreads= moves a virtio-fs device to the thread it names",
        file="src/virtio/fs_device.c",
        old="        r = virtio_spread_groups(vd, dev->iothreads, dev->nr_iothreads);\n",
        new="        ;\n",
        suite="iothread-mq",
        case="共享目录（virtio-fs）",
    ),
    dict(
        name="e2e-p9-on-main-loop",
        breaks="iothreads= moves a virtio-9p device to the thread it names",
        file="src/virtio/p9_device.c",
        old="        r = virtio_spread_groups(&d->p9.vd, dev->iothreads, dev->nr_iothreads);\n",
        new="        ;\n",
        suite="iothread-mq",
        case="共享目录（virtio-9p）",
    ),
    dict(
        name="e2e-pmem-on-main-loop",
        breaks="iothreads= moves a virtio-pmem device to the thread it names",
        file="src/virtio/pmem.c",
        old="    r = virtio_spread_groups(&d->pmem.vd, dev->iothreads, dev->nr_iothreads);\n",
        new="    ;\n",
        suite="iothread-mq",
        case="持久内存：flush 请求由线程 io-io3 处理",
    ),
]
