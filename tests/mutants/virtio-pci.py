# tests/mutants/virtio-pci.py — 里程碑 virtio-pci 的源码变异体，由 tests/mutate.py
# 读取
#
# 中断映射、复位、kick 与复位的次序由单元测试 virtio_pci_test
# 挡住（tests=），默认的 negctl 会跑。只有真实 vCPU 看得出来的错误（驱动的错误
# 有没有被拒绝、复位时设备是否真的停下、批与批之间是否让出锁）由裸 payload
# 挡住，是 e2e mutant（suite=），要跑它们：
#   tests/mutate.py virtio-pci
# 判据见 tests/TEST_DESIGN.md 的 E41。

VIO = "src/virtio/virtio.c"
TRN = "src/virtio/pci_transport.c"
RNG = "src/virtio/rng.c"
VQ = "src/virtio/virtqueue.c"
T = ["virtio_pci_test"]

MUTANTS = [
    # ---- 单元测试 ----
    dict(
        name="queue-vector-shared",
        breaks="4.1.5.1.2: each virtqueue uses the vector the driver mapped to it",
        file=TRN,
        old="        vector_notify(vp, vp->queue_vector[qi]);\n",
        new="        vector_notify(vp, vp->queue_vector[0]);\n",
        tests=T,
    ),
    dict(
        name="isr-queue-bit-with-msix",
        breaks="4.1.4.5: the queue interrupt bit is only for INTx",
        file=TRN,
        old="        vector_notify(vp, vp->queue_vector[qi]);\n    else\n        isr_set(",
        new="        vector_notify(vp, vp->queue_vector[qi]);\n        isr_set(",
        tests=T,
    ),
    dict(
        name="isr-config-bit-missing",
        breaks="4.1.4.5: the config bit is set before every config change notification",
        file=TRN,
        old="    isr_set(vp, vp->isr | VIRTIO_PCI_ISR_CONFIG);\n",
        new="    if (!pci_msix_enabled(&vp->pci))\n        isr_set(vp, vp->isr | VIRTIO_PCI_ISR_CONFIG);\n",
        tests=T,
    ),
    dict(
        name="isr-read-keeps-level",
        breaks="4.1.4.5: reading ISR clears it and deasserts INTx",
        file=TRN,
        old="        v = htole32(vp->isr);\n        isr_set(vp, 0);\n",
        new="        v = htole32(vp->isr);\n",
        tests=T,
    ),
    dict(
        name="reset-keeps-pending",
        breaks="2.4: no notification after reset, not even one pending behind a masked entry",
        file=TRN,
        old="        pci_msix_clear_pending(&vp->pci, i);\n",
        new="        (void)i;\n",
        tests=T,
    ),
    dict(
        name="reset-keeps-vectors",
        breaks="4.1.5.1.2: after reset events are mapped to NO_VECTOR",
        file=TRN,
        old="        vp->queue_vector[i] = VIRTIO_MSI_NO_VECTOR;\n",
        new="        (void)i;\n",
        tests=T,
    ),
    dict(
        name="window-without-target",
        breaks="4.1.4.9: the access window acts only with length 1, 2 or 4",
        file=TRN,
        old="(*len == 1 || *len == 2 || *len == 4) &&\n           *off % *len == 0",
        new="(*len <= 4) && (*len || (*len = 4)) &&\n           *off % *len == 0",
        tests=T,
    ),
    dict(
        name="status-bits-cleared",
        breaks="2.1.1: the driver must not clear status bits, only reset clears them",
        file=VIO,
        old="    vd->status |= add;\n",
        new="    vd->status = (val & DRIVER_STATUS_BITS);\n",
        tests=T,
    ),
    dict(
        name="stale-kick-consumes",
        breaks="2.1.2: the device must not consume buffers before DRIVER_OK",
        file=VIO,
        old="    if (!device_live(vd) || !q->enabled || q->offloaded)\n",
        new="    if (!q->enabled || q->offloaded)\n",
        tests=T,
    ),
    dict(
        name="early-buffers-forgotten",
        breaks="buffers placed before DRIVER_OK are handled without another notification",
        file=VIO,
        old="            queue_signal(&vd->queues[i]);\n",
        new="            ;\n",
        tests=T,
    ),
    dict(
        name="dma-kick-lost",
        breaks="a kick that came while Bus Master was off is made up for",
        file=VIO,
        old="            virtio_queue_rerun(vd, i);\n",
        new="            ;\n",
        tests=["virtio_net_test"],
    ),
    dict(
        name="suppression-ignored",
        breaks="2.7.7: the device honours NO_INTERRUPT and used_event",
        file=VIO,
        old="    if (vq_should_interrupt(&vd->queues[qi].vq) &&\n",
        new="    if ((vq_should_interrupt(&vd->queues[qi].vq), true) &&\n",
        tests=T,
    ),
    dict(
        name="batch-not-requeued",
        breaks="requests left after a batch are processed without another kick",
        file=VIO,
        old="    if (more)\n        queue_signal(q);\n",
        new="",
        tests=T,
    ),
    dict(
        name="fill-unlimited",
        breaks="one entropy request cannot make the device generate unbounded data",
        file=RNG,
        old="    for (i = 0; i < e->n_in && total < VIRTIO_RNG_MAX_FILL; i++) {\n"
            "        uint32_t want = e->seg[i].len, done = 0;\n\n"
            "        if (want > VIRTIO_RNG_MAX_FILL - total)\n",
        new="    for (i = 0; i < e->n_in; i++) {\n"
            "        uint32_t want = e->seg[i].len, done = 0;\n\n"
            "        if (0)\n",
        tests=T,
    ),

    dict(
        name="no-yield-between-batches",
        breaks="a vCPU waiting for the lock gets it between two batches",
        file=VIO,
        old="        lock_yield(queue_lock(q));\n",
        new="        ;\n",
        tests=["virtio_threads_test"],
    ),

    # ---- 裸 payload ----
    dict(
        name="features-not-checked",
        breaks="3.1.1: FEATURES_OK is refused when the driver accepted unoffered bits",
        file=VIO,
        old="    if (extra || vd->driver_features_high) {\n",
        new="    if (0) {\n",
        suite="virtio-pci",
        case="每种错误之后设备都恢复可用",
    ),
    dict(
        name="needs-reset-missing",
        breaks="a broken virtqueue puts the device into DEVICE_NEEDS_RESET",
        file=VIO,
        old="        virtio_data_error(vd, \"a virtqueue is broken\");\n",
        new="        (void)vd;\n",
        suite="virtio-pci",
        case="每种错误之后设备都恢复可用",
    ),
    dict(
        name="bus-master-ignored",
        breaks="the device must not touch the rings while Bus Master is off",
        file=VIO,
        old="    if (vd->dma_blocked) {\n",
        new="    if (0) {\n",
        suite="virtio-pci",
        case="每种错误之后设备都恢复可用",
    ),
    dict(
        name="resize-after-enable",
        breaks="queue parameters are frozen once the queue is enabled",
        file=VIO,
        old="    if (!vd->queues[qi].enabled)\n        return true;\n",
        new="    if (1)\n        return true;\n",
        suite="virtio-pci",
        case="每种错误之后设备都恢复可用",
    ),
    dict(
        name="segment-cap-off-by-one",
        breaks="a chain with one segment too many must not write past the device's array",
        file=VQ,
        old="    if (n >= e->cap)\n",
        new="    if (n > e->cap)\n",
        suite="virtio-pci",
        case="没有 sanitizer 报告",
    ),
]
