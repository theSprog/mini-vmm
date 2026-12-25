# tests/mutants/viommu.py — virtio-iommu 设备、PCI 总线上的翻译和 VIOT 表的源码变异体，由
# tests/mutate.py 读取
#
# breaks 引用的规定在 VirtIO spec 的 “IOMMU Device” 和 ACPI spec 的 “Virtual I/O Translation Table”。

DEV = "src/virtio/iommu.c"
GLUE = "src/virtio/iommu_device.c"
SPACE = "src/virtio/iommu_space.c"
PCI = "src/pci/pci.c"
AHCI = "src/devices/pci/ahci.c"
ACPI = "src/boot/acpi.c"


def unit(test, name, breaks, file, old, new):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=[test])


def space(*args):
    return unit("iommu_space_test", *args)


def dev(*args):
    return unit("virtio_iommu_test", *args)


def pci(*args):
    return unit("pci_bus_test", *args)


def e2e(name, breaks, file, old, new, case):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, suite="viommu", case=case)


MUTANTS = [
    # ---- 端点、域和映射 ----
    space("bypass-ignored", "an endpoint without a domain may only bypass while bypass is on",
          SPACE, "    if (!d && !s->bypass)\n", "    if (0)\n"),
    space("domain-does-not-end", "a domain and its mappings end with the last endpoint",
          SPACE, "    if (!--d->nr_endpoints)\n        free_domain(s, d);\n",
          "    --d->nr_endpoints;\n"),
    space("old-domain-kept", "attaching elsewhere detaches from the previous domain",
          SPACE, "    leave_domain(s, ep);\n    if (!d) {\n", "    if (!d) {\n"),
    space("detach-any-domain", "DETACH from a domain the endpoint is not in is an error",
          SPACE, "    if (!d || d->id != domain)\n", "    if (!d)\n"),
    space("bypass-domain-mapped", "a bypass domain takes no mappings",
          SPACE, "    if (d->bypass || (start <= s->resv_last", "    if ((start <= s->resv_last"),
    space("overlap-allowed", "MAP must not overlap an existing mapping",
          SPACE, "    if (i < d->nr_maps && d->maps[i].start <= last)\n        return VIRTIO_IOMMU_S_INVAL;\n",
          ""),
    space("reserved-off-by-one", "the last reserved page cannot be mapped",
          SPACE, "start <= s->resv_last && last", "start + 0x1000 <= s->resv_last && last"),
    space("end-not-checked", "the end of a mapping is on a page boundary",
          SPACE, " || !aligned(s, last + 1)", ""),
    space("unknown-map-flag", "MAP with an unknown flag is refused",
          SPACE, "    if (flags & ~MAP_FLAGS)\n        return VIRTIO_IOMMU_S_INVAL;\n", ""),
    space("unmap-splits-head", "UNMAP never splits a mapping at its start",
          SPACE, "    if (d->maps[first].start < start || ", "    if ("),
    space("unmap-splits-tail", "UNMAP never splits a mapping at its end",
          SPACE, " || d->maps[end - 1].last > last)\n", ")\n"),
    space("permission-ignored", "a mapping allows only the directions in its flags",
          SPACE, "    if (!(m->flags & (write ? VIRTIO_IOMMU_MAP_F_WRITE : VIRTIO_IOMMU_MAP_F_READ)))\n"
          "        return IOMMU_XLATE_NO_MAPPING;\n", ""),
    space("run-beyond-mapping", "one answer covers no more than one mapping",
          SPACE, "    *run  = len - 1 <= left ? len : left + 1;\n", "    *run  = len;\n"),
    space("no-limit", "the guest cannot use up the host's memory with mappings",
          SPACE, "s->nr_maps >= IOMMU_MAX_MAPPINGS || ", ""),

    # ---- 设备 ----
    dev("endpoint-not-checked", "ATTACH of an endpoint that does not exist returns NOENT",
        DEV, "    if (!endpoint_ok(io, le32toh(r->endpoint)))\n        return VIRTIO_IOMMU_S_NOENT;\n"
        "    return iommu_attach(", "    return iommu_attach("),
    dev("iommu-behind-itself", "the IOMMU does not translate its own accesses",
        GLUE, "    return p && p != &d->bind.pci.pci;\n", "    return p;\n"),
    dev("reserved-ignored", "ATTACH with a reserved field that is not 0 is refused",
        DEV, "    if (memcmp(r->reserved, zero, sizeof(zero)))\n        return VIRTIO_IOMMU_S_INVAL;\n",
        ""),
    dev("bypass-flag-always", "the bypass flag of ATTACH needs BYPASS_CONFIG",
        DEV, " && !has(io, VIRTIO_IOMMU_F_BYPASS_CONFIG))\n        return", " && 0)\n        return"),
    dev("map-without-feature", "MAP without MAP_UNMAP is an unknown request",
        DEV, "return has(io, VIRTIO_IOMMU_F_MAP_UNMAP) ? offsetof(struct virtio_iommu_req_map, tail) : 0;",
        "return offsetof(struct virtio_iommu_req_map, tail);"),
    dev("short-request-executed", "a request without all of its fields is not executed",
        DEV, "    if (!need || got < need || ", "    if (!need || "),
    dev("status-at-the-end", "PROBE has its status behind probe_size bytes of properties",
        DEV, "    room = r.head.type == VIRTIO_IOMMU_T_PROBE ? sizeof(prop) : 0;\n", "    room = 0;\n"),
    dev("probe-wrong-type", "the interrupt window is a reserved region of type MSI",
        DEV, "VIRTIO_IOMMU_RESV_MEM_T_MSI", "VIRTIO_IOMMU_RESV_MEM_T_RESERVED"),
    dev("fault-reads-as-write", "a fault tells the direction of the access",
        DEV, "htole32((write ? ", "htole32((!write ? "),
    dev("fault-reason-swapped", "a fault tells a missing domain from a missing mapping",
        DEV, "x == IOMMU_XLATE_NO_DOMAIN ? VIRTIO_IOMMU_FAULT_R_DOMAIN",
        "x != IOMMU_XLATE_NO_DOMAIN ? VIRTIO_IOMMU_FAULT_R_DOMAIN"),
    dev("reset-keeps-domains", "a device reset detaches all endpoints",
        DEV, "    iommu_space_reset(&((struct virtio_iommu *)vd)->space);\n", "    (void)vd;\n"),
    dev("reset-restores-bypass", "a device reset does not change the bypass field",
        DEV, "    iommu_space_reset(&((struct virtio_iommu *)vd)->space);\n",
        "    iommu_space_reset(&((struct virtio_iommu *)vd)->space);\n"
        "    virtio_iommu_system_reset((struct virtio_iommu *)vd);\n"),
    dev("system-reset-keeps-bypass", "a system reset restores the bypass field",
        GLUE, "    virtio_iommu_system_reset(&d->io);\n", ""),
    dev("bypass-write-always", "bypass can only be written with BYPASS_CONFIG",
        DEV, " ||\n        !has(io, VIRTIO_IOMMU_F_BYPASS_CONFIG)) {\n", ") {\n"),

    # ---- 总线、磁盘和固件表 ----
    pci("second-iommu", "a bus has one IOMMU",
        PCI, "    if (bus->iommu) {\n", "    if (0) {\n"),
    pci("write-asks-to-read", "a DMA write needs a mapping that allows writing",
        PCI, "dma_translate(d, addr, len, true, &gpa, &run)",
        "dma_translate(d, addr, len, false, &gpa, &run)"),
    pci("translated-once", "each page of a DMA is translated",
        PCI, "        if (!dma_translate(d, addr, len, false, &gpa, &run))\n"
        "            return VMM_ERR_GUEST;\n        r = mem_read(d->bus->vm, gpa, dst, run);\n",
        "        if (!dma_translate(d, addr, len, false, &gpa, &run))\n"
        "            return VMM_ERR_GUEST;\n        run = len;\n"
        "        r = mem_read(d->bus->vm, gpa, dst, run);\n"),
    unit("ahci_test", "prd-in-one-piece", "a PRD may be scattered in guest memory",
         AHCI, "    for (; bytes; dba += run, bytes -= run) {\n",
         "    for (; bytes; dba += run, bytes = 0) {\n"),
    unit("ahci_test", "direction-lost", "a disk read writes to memory",
         AHCI, "write, &hva, &run);\n", "false, &hva, &run);\n"),
    unit("boot_tables_test", "viot-wrong-output", "the PCI range names the node of its IOMMU",
         ACPI, "offsetof(struct acpi_viot, iommu);\n", "offsetof(struct acpi_viot, range);\n"),
    unit("boot_tables_test", "viot-always", "without an IOMMU there is no VIOT",
         ACPI, "devs->viot.present ? ACPI_TABLES_GPA + at.viot : 0);", "ACPI_TABLES_GPA + at.viot);"),

    # ---- guest 看到的 ----
    e2e("viot-missing", "the guest finds the IOMMU and what is behind it in the VIOT",
        GLUE, "    ctx->boot->viot.present   = true;\n", "",
        "the driver finds the IOMMU"),
    e2e("not-on-the-bus", "the bus translates the DMA of its devices",
        PCI, "    bus->iommu = iommu;\n", "    (void)iommu;\n",
        "edu works, the address it was given is an IOVA"),
    e2e("fault-not-reported", "the driver gets a report of a refused access",
        DEV, "    vq_flush(q);\n    virtio_queue_notify(&io->vd, VIRTIO_IOMMU_VQ_EVENT);\n",
        "    vq_flush(q);\n",
        "a device that leaves its mapping is refused"),
    e2e("unmap-does-nothing", "an address is refused once its mapping is gone",
        DEV, "        return iommu_unmap(&io->space, le32toh(r->unmap.domain), "
        "le64toh(r->unmap.virt_start),\n                           le64toh(r->unmap.virt_end));\n",
        "        return VIRTIO_IOMMU_S_OK;\n",
        "unloading the driver takes the mapping away"),
]
