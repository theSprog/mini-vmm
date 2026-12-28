# tests/mutants/vhost-vdpa.py — 里程碑 vhost-vdpa 的源码变异体，由
# tests/mutate.py 读取
#
# 判据是内核 drivers/vhost/vdpa.c 对用户态的要求（队列在 DRIVER_OK 之前设置
# 并启用、status 只能置位或整体清零、复位会丢掉设备手上的 call）、
# include/vhost/vdpa.h 的契约（IOTLB 里 iova 是 GPA、匿名内存拒绝、
# ACCESS_PLATFORM 留在本进程和设备之间），以及 PCI 规范第 6.8.3.5 节（被
# 屏蔽的向量只记 pending）。单元 mutant 由 vdpa_test 挡住。
#
# 整机里才能看出 doorbell 是否退出到用户态、中断有没有经过 VMM 中转。

VDPA = "src/vhost/vdpa.c"
VIRTIO = "src/virtio/virtio.c"
PCI_VIRTIO = "src/virtio/pci_transport.c"
MSI = "src/pci/msi.c"
T = ["vdpa_test"]

MUTANTS = [
    dict(
        name="vdpa-kick-exits",
        breaks="vDPA kicks go directly to the kernel through ioeventfd",
        file=PCI_VIRTIO,
        old="    if (!vp->ioeventfd)\n        return;",
        new="    if (!vp->ioeventfd || vp->vd->offloaded)\n        return;",
        suite="vhost-vdpa",
        case="读写、重启后重新协商、数据还在",
    ),
    dict(
        name="vdpa-irqfd-disabled",
        breaks="vDPA completions reach a routed MSI-X vector without a VMM relay",
        file=PCI_VIRTIO,
        old="    d->msix_irqfd       = vp->irqfd;",
        new="    d->msix_irqfd       = vp->irqfd && !vd->offloaded;",
        suite="vhost-vdpa",
        case="MAC 来自设备、环回帧逐字节比对、重启后重新协商",
    ),
    dict(
        name="anon-ram-accepted",
        breaks="vdpa.h: private anonymous guest RAM is refused before the device is opened",
        file=VDPA,
        old="    if (vm->mem.ram_fd < 0) {",
        new="    if (0) {",
        tests=T,
    ),
    dict(
        name="iova-is-hva",
        breaks="vdpa.h: the device sees guest RAM at iova = GPA",
        file=VDPA,
        old="iotlb_send(v, VHOST_IOTLB_UPDATE, gpa + off, step,",
        new="iotlb_send(v, VHOST_IOTLB_UPDATE, (uint64_t)(uintptr_t)hva + off, step,",
        tests=T,
    ),
    dict(
        name="persist-assumed",
        breaks="vdpa.h: a device that does not offer IOTLB_PERSIST may lose the mappings at a reset",
        file=VDPA,
        old="    v->iotlb_persist = want & BIT(VHOST_BACKEND_F_IOTLB_PERSIST);",
        new="    v->iotlb_persist = true;",
        tests=T,
    ),
    dict(
        name="not-mapped-again",
        breaks="vdpa.h: without IOTLB_PERSIST all memory is mapped again before DRIVER_OK",
        file=VDPA,
        old="    if (!v->iotlb_persist && map_all(v, true) != VMM_OK) {",
        new="    if (0) {",
        tests=T,
    ),
    dict(
        name="old-mapping-in-the-way",
        breaks="vhost_vdpa_process_iotlb_update refuses a range that overlaps one it knows",
        file=VDPA,
        old="        if (again)\n",
        new="        if (0)\n",
        tests=T,
    ),
    dict(
        name="ring-features-unfiltered",
        breaks="only ring features the PCI transport needs no help for are offered to the guest",
        file=VDPA,
        old="    vd->dev_features = v->features & (DEVICE_TYPE_BITS | VHOST_RING_FEATURES);",
        new="    vd->dev_features = v->features;",
        tests=T,
    ),
    dict(
        name="access-platform-dropped",
        breaks="vdpa.h: ACCESS_PLATFORM is confirmed to a device that offers it",
        file=VDPA,
        old="    uint64_t f = features | (v->features & BIT(VIRTIO_F_ACCESS_PLATFORM));",
        new="    uint64_t f = features;",
        tests=T,
    ),
    dict(
        name="device-refusal-ignored",
        breaks="spec 3.1.1: FEATURES_OK reads back 0 when the device does not accept the features",
        file=VDPA,
        old="    if (!(get_status(v) & VIRTIO_CONFIG_S_FEATURES_OK)) {",
        new="    if (0) {",
        tests=T,
    ),
    dict(
        name="driver-ok-before-queues",
        breaks="vhost-vdpa: without ENABLE_AFTER_DRIVER_OK queues are set up and enabled before DRIVER_OK",
        file=VDPA,
        old="""    for (qi = 0; qi < vd->nr_queues; qi++)
        if (vd->queues[qi].enabled && queue_start(v, qi) != VMM_OK) {
            virtio_device_error(vd, "the vDPA device refused a queue");
            return;
        }
    if (set_status(v, STATUS_NEGOTIATED | VIRTIO_CONFIG_S_DRIVER_OK) != VMM_OK) {
        virtio_device_error(vd, "the vDPA device refused DRIVER_OK");
        return;
    }""",
        new="""    if (set_status(v, STATUS_NEGOTIATED | VIRTIO_CONFIG_S_DRIVER_OK) != VMM_OK) {
        virtio_device_error(vd, "the vDPA device refused DRIVER_OK");
        return;
    }
    for (qi = 0; qi < vd->nr_queues; qi++)
        if (vd->queues[qi].enabled && queue_start(v, qi) != VMM_OK) {
            virtio_device_error(vd, "the vDPA device refused a queue");
            return;
        }""",
        tests=T,
    ),
    dict(
        name="device-not-started-ignored",
        breaks="spec 2.1.2: a device that fails to start makes the guest reset (NEEDS_RESET)",
        file=VDPA,
        old="    if (!(status & VIRTIO_CONFIG_S_DRIVER_OK) ||",
        new="    if (0 &&",
        tests=T,
    ),
    dict(
        name="call-not-resent",
        breaks="a device reset drops the call eventfd, so every queue start hands it over again",
        file=VDPA,
        old="    v->call[qi].given = -1;\n",
        new="",
        tests=T,
    ),
    dict(
        name="reset-not-forwarded",
        breaks="vdpa.h: a guest reset resets the vDPA device, so it can be negotiated again",
        file=VDPA,
        old="    set_status(to_vdpa(vd), 0);",
        new="    (void)vd;",
        tests=T,
    ),
    dict(
        name="routing-change-ignored",
        breaks="vdpa.h: the device's call eventfd follows MSI-X masking and vector changes",
        file=VDPA,
        old="""    for (qi = 0; qi < vd->nr_queues; qi++)
        vhost_call_sync(&to_vdpa(vd)->call[qi]);""",
        new="""    (void)qi;""",
        tests=T,
    ),
    dict(
        name="config-read-unclamped",
        breaks="vhost-vdpa rejects config reads past the device's config size; the rest of the window reads 0",
        file=VDPA,
        old="""    memset(buf, 0, len);
    if (c.hdr.len == 0 ||""",
        new="""    memset(buf, 0, len);
    c.hdr.len = len;
    if (c.hdr.len == 0 ||""",
        tests=T,
    ),
    dict(
        name="device-needs-reset-ignored",
        breaks="spec 2.1.2: a device that needs reset is reported to the guest as NEEDS_RESET",
        file=VDPA,
        old="    if (get_status(v) & VIRTIO_CONFIG_S_NEEDS_RESET)",
        new="    if (0)",
        tests=T,
    ),
    dict(
        name="core-features-offered",
        breaks="virtio.h: an offloaded device offers only the features of whoever processes the rings",
        file=VIRTIO,
        old="    if (vd->offloaded)\n        return vd->dev_features;\n",
        new="",
        tests=T,
    ),
    dict(
        name="kick-polled",
        breaks="virtio.h: kick eventfds of an offloaded device stay out of the event loop (vhost never drains them)",
        file=VIRTIO,
        old="""        if (vd->offloaded)
            continue;""",
        new="",
        tests=T,
    ),
    dict(
        name="raise-after-reset",
        breaks="spec 2.1.2: no notification after the driver reset the device",
        file=VIRTIO,
        old="    if (device_live(vd) && vd->queues[qi].enabled)",
        new="    if (1)",
        tests=T,
    ),
    dict(
        name="vector-write-silent",
        breaks="a queue vector change reaches the device's call eventfd",
        file=PCI_VIRTIO,
        old="""        vector_set(vp, &vp->queue_vector[qi], (uint16_t)v);
        virtio_irq_routing_changed(vd);""",
        new="""        vector_set(vp, &vp->queue_vector[qi], (uint16_t)v);""",
        tests=T,
    ),
    dict(
        name="detach-silent",
        breaks="pci.h: masking an entry takes its irqfd away from the kernel backend (PCI 6.8.3.5 pending bit)",
        file=MSI,
        old="    if (changed && d->msix_irqfd_changed)\n",
        new="    if (0)\n",
        tests=T,
    ),
    dict(
        name="stale-irqfd-kept",
        breaks="pci.h: counts written into a detached irqfd before reset are not injected afterwards",
        file=MSI,
        old="        if (d->msix_irqfds[n].fd >= 0 &&",
        new="        if (0 &&",
        tests=T,
    ),
    dict(
        name="persist-not-requested",
        breaks="without the request a reset of vdpa_sim returns to the identity mapping although it could keep ours",
        file=VDPA,
        old="#define BACKEND_OPTIONAL (BIT(VHOST_BACKEND_F_IOTLB_BATCH) | BIT(VHOST_BACKEND_F_IOTLB_PERSIST))",
        new="#define BACKEND_OPTIONAL BIT(VHOST_BACKEND_F_IOTLB_BATCH)",
        tests=T,
    ),
]
