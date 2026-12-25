# tests/mutants/iothread-mq.py — 里程碑 iothread-mq 的源码变异体，由 tests/mutate.py
# 读取。判据见 tests/TEST_DESIGN.md 的 E63。

LOCK = "src/lock.c"
CORE = "src/virtio/virtio.c"
TRANSPORT = "src/virtio/pci_transport.c"
PCI = "src/pci/pci.c"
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
      "    if (queue_run(q))\n", "    if (queue_run(q) && !q->group)\n", THREADS),

    # ---- 停下数据面 ----
    m("reset-without-pause", "a reset returns after the requests in flight are done", CORE,
      "    virtio_pause(vd);\n    device_reset(vd);\n    vd->transport->reset(vd);\n"
      "    virtio_resume(vd);\n",
      "    device_reset(vd);\n    vd->transport->reset(vd);\n", THREADS),
    m("status-without-pause", "status changes are not seen half way through a batch", CORE,
      "    virtio_pause(vd);\n    status_advance(vd, val);\n    virtio_resume(vd);\n",
      "    status_advance(vd, val);\n", THREADS),
    m("disable-without-pause", "a disabled queue is not being processed", CORE,
      "    virtio_pause(vd);\n    vq_reset(&q->vq);\n    q->enabled = false;\n"
      "    virtio_resume(vd);\n",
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
      "    if (atomic_load(&vd->failure))\n        report_failure(vd);\n", "", THREADS),
    m("error-survives-reset", "an error from before a reset does not break the device after it",
      CORE, "    atomic_store(&vd->failure, NULL);\n", "", THREADS),
    m("work-goes-on-after-an-error", "no queue is processed once an error is known", CORE,
      " &&\n           !atomic_load(&vd->failure);", ";", THREADS),

    # ---- 中断 ----
    m("vector-read-unlocked", "an interrupt uses a consistent view of the vector", TRANSPORT,
      "    lock_take(&vp->pci.irq_lock);\n    *vector = v;\n    lock_release(&vp->pci.irq_lock);\n",
      "    *vector = v;\n", THREADS),
]
