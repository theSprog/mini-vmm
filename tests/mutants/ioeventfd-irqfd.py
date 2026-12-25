# tests/mutants/ioeventfd-irqfd.py — 里程碑 ioeventfd-irqfd 的源码变异体，由
# tests/mutate.py 读取
#
# GSI 路由表的拼装和提交由 gsi_route_test 挡住，irqfd 什么时候挂上、摘下、
# 改路由由 pci_bus_test 挡住，ioeventfd 注册在哪、多长、跟不跟 BAR0 由
# virtio_pci_test 挡住。判据是 Documentation/virt/kvm/api.rst 的
# KVM_SET_GSI_ROUTING、KVM_IRQFD、KVM_IOEVENTFD 小节，PCI 3.0 第 6.8.2 节
# （MSI-X 表项和屏蔽），VirtIO 1.3 第 4.1.4.4 节（通知地址）。
#
# 快路整个没生效时单元测试的替身看不出来（替身只记录调用，不会真的绕过
# 用户态），这几个是 e2e mutant（suite=），只在点名运行或带 --e2e 时跑：
#   tests/mutate.py ioeventfd-irqfd

ROUTE = "src/devices/platform/gsi_route.c"
PCI = "src/pci/pci.c"
MSI = "src/pci/msi.c"
VPCI = "src/virtio/pci_transport.c"

MUTANTS = [
    dict(
        name="route-commit-drops-base",
        breaks="KVM_SET_GSI_ROUTING replaces the whole table: base routes go with every commit",
        file=ROUTE,
        old="    t->nr = n;\n    memcpy(t->entries, r->base, r->nr_base * sizeof(r->base[0]));\n"
            "    memcpy(t->entries + r->nr_base, r->msi, r->nr_msi * sizeof(r->msi[0]));\n",
        new="    t->nr = r->nr_msi;\n    memcpy(t->entries, r->msi, r->nr_msi * sizeof(r->msi[0]));\n",
        tests=["gsi_route_test"],
    ),
    dict(
        name="route-commit-always",
        breaks="an unchanged message commits nothing (each commit waits for an SRCU grace period)",
        file=ROUTE,
        old="    if (e->u.msi.address_lo != (uint32_t)addr ||\n",
        new="    if (1 || e->u.msi.address_lo != (uint32_t)addr ||\n",
        tests=["gsi_route_test"],
    ),
    dict(
        name="route-failed-commit-kept",
        breaks="the table in memory is the one KVM has: a failed commit is rolled back",
        file=ROUTE,
        old="        if (ret != VMM_OK)\n            *e = old;\n",
        new="",
        tests=["gsi_route_test"],
    ),
    dict(
        name="route-high-address-ignored",
        breaks="an MSI address has 64 bits: address_hi is part of the route",
        file=ROUTE,
        old="        e->u.msi.address_hi = (uint32_t)(addr >> 32);\n        e->u.msi.data       = data;\n",
        new="        e->u.msi.data       = data;\n",
        tests=["gsi_route_test"],
    ),
    dict(
        name="irqfd-mask-not-detached",
        breaks="6.8.2.9: a masked entry sends no message, it sets its pending bit",
        file=MSI,
        old="    if (!pci_msix_enabled(d) || msix_masked(d, n) || irqchip_msi_invalid(addr, e->data)) {\n",
        new="    if (!pci_msix_enabled(d) || irqchip_msi_invalid(addr, e->data)) {\n",
        tests=["pci_bus_test"],
    ),
    dict(
        name="irqfd-route-not-updated",
        breaks="the route of an attached entry is its current address and data",
        file=MSI,
        old="    if (f->fd < 0 && msix_irqfd_prepare(d, n) != VMM_OK)\n        return;\n"
            "    if (gsi_route_msi_set(vm,",
        new="    bool fresh = f->fd < 0;\n    if (fresh && msix_irqfd_prepare(d, n) != VMM_OK)\n        return;\n"
            "    if (fresh && gsi_route_msi_set(vm,",
        tests=["pci_bus_test"],
    ),
    dict(
        name="irqfd-ignores-bus-master",
        breaks="PCI 3.0 6.8.1: without Bus Master the function sends no MSI",
        file=MSI,
        old="    if (d->msix_irqfds[n].attached && pci_bus_master_enabled(d)) {\n",
        new="    if (d->msix_irqfds[n].attached) {\n",
        tests=["pci_bus_test"],
    ),
    dict(
        name="irqfd-reset-not-detached",
        breaks="6.8.2.6: after reset every entry is masked",
        file=MSI,
        old="    for (n = 0; n < d->msix_vectors; n++)\n        msix_irqfd_detach(d, n);\n",
        new="",
        tests=["pci_bus_test"],
    ),
    dict(
        name="ioeventfd-any-width",
        breaks="4.1.4.4: the notification is a 16-bit write; other widths must reach the VMM",
        file=VPCI,
        old="#define NOTIFY_WRITE_LEN 2\n",
        new="#define NOTIFY_WRITE_LEN 0\n",
        tests=["virtio_pci_test"],
    ),
    dict(
        name="ioeventfd-stays-at-old-base",
        breaks="PCI 3.0 6.2.5: the notify address moves with BAR0",
        file=VPCI,
        old="    ioeventfd_unregister(vp);\n    if (b->mapped)\n",
        new="    if (b->mapped && !vp->ioeventfd_queues)\n",
        tests=["virtio_pci_test"],
    ),
    dict(
        name="ioeventfd-off-ignored",
        breaks="ioeventfd=off keeps every notification on the MMIO exit path",
        file=VPCI,
        old="    if (!vp->ioeventfd)\n        return;\n    ioeventfd_unregister(vp);\n",
        new="    ioeventfd_unregister(vp);\n",
        tests=["virtio_pci_test"],
    ),
    dict(
        name="e2e-no-ioeventfd",
        breaks="notifications go through KVM_IOEVENTFD, not MMIO exits",
        file=VPCI,
        old="    if (!vp->ioeventfd)\n        return;\n    ioeventfd_unregister(vp);\n",
        new="    if (1)\n        return;\n    ioeventfd_unregister(vp);\n",
        suite="ioeventfd-irqfd",
        case="virtio-blk 读写，virtio-rng 改目标 CPU",
    ),
    dict(
        name="e2e-no-irqfd",
        breaks="messages of attached entries go through the irqfd",
        file=MSI,
        old="    if (d->msix_irqfds[n].attached && pci_bus_master_enabled(d)) {\n",
        new="    if (0 && d->msix_irqfds[n].attached && pci_bus_master_enabled(d)) {\n",
        suite="ioeventfd-irqfd",
        case="virtio-blk 读写，virtio-rng 改目标 CPU",
    ),
    dict(
        name="e2e-stale-route",
        breaks="re-targeting a vector updates its route",
        file=MSI,
        old="    if (f->fd < 0 && msix_irqfd_prepare(d, n) != VMM_OK)\n        return;\n"
            "    if (gsi_route_msi_set(vm,",
        new="    bool fresh = f->fd < 0;\n    if (fresh && msix_irqfd_prepare(d, n) != VMM_OK)\n        return;\n"
            "    if (fresh && gsi_route_msi_set(vm,",
        suite="ioeventfd-irqfd",
        case="virtio-blk 读写，virtio-rng 改目标 CPU",
    ),
]
