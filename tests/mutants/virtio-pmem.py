# tests/mutants/virtio-pmem.py — 里程碑 virtio-pmem 的源码变异体，由 tests/mutate.py 读取
#
# 判据是 VirtIO 1.4 第 5.19 节（配置空间、flush 的含义和返回值）和 include/memory.h
# 的约定：设备内存不是 RAM，但能被 DMA；布局交给别的处理方之后不再变。

DEV = "src/virtio/pmem.c"
MEM = "src/mem.c"
BLK = "src/block/blockdev.c"
TP = ["virtio_pmem_test"]
TM = ["mem_test"]
E2E = "virtio-pmem"


def m(name, breaks, file, old, new, **how):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, **how)


MUTANTS = [
    # ---- 设备 ----
    m("flush-not-done", "a flush request reaches the back end", DEV,
      "if (blk_flush(p->blk) == VMM_OK)", "if (p->blk)", tests=TP),
    m("flush-error-hidden", "a failed flush is reported to the guest", DEV,
      "        if (blk_flush(p->blk) == VMM_OK)\n            resp.ret = 0;",
      "        blk_flush(p->blk);\n        resp.ret = 0;", tests=TP),
    m("unknown-type-succeeds", "an unknown request must not look like a flush", DEV,
      '"request type %u is not supported", le32toh(req.type));',
      '"request type %u is not supported", le32toh(req.type));\n        resp.ret = 0;', tests=TP),
    m("short-request-accepted", "a request has 4 bytes", DEV,
      "if (iov_read(in, n_in, 0, &req, sizeof(req)) < sizeof(req) ||",
      "req.type = 0;\n    if (iov_read(in, n_in, 0, &req, sizeof(req)) < 1 ||", tests=TP),
    m("short-response-accepted", "the response needs 4 bytes", DEV,
      "iov_len(out, n_out) < sizeof(resp))", "iov_len(out, n_out) < 1)", tests=TP),
    m("start-and-size-swapped", "config space: start, then size", DEV,
      "    p->cfg.start      = htole64(gpa);\n    p->cfg.size       = htole64(blk->size);",
      "    p->cfg.size       = htole64(gpa);\n    p->cfg.start      = htole64(blk->size);", tests=TP),
    m("read-only-accepted", "the guest cannot be told that the memory is read-only", DEV,
      "    if (blk->read_only) {", "    if (0) {", tests=TP),
    m("size-page-aligned", "the guest hotplugs memory in units of 2 MiB", DEV,
      "blk->size % VIRTIO_PMEM_ALIGN)", "blk->size % 4096)", tests=TP),
    m("mapping-leaked", "a failed attach releases the mapping", DEV,
      "        munmap(hva, blk->size);\n", "", tests=TP),
    # ---- 后端和内存模型 ----
    m("private-mapping", "a store must reach the file", BLK,
      "MAP_SHARED, bd->fd, 0)", "MAP_PRIVATE, bd->fd, 0)", tests=["blockdev_test"]),
    m("device-memory-is-ram", "device memory is not described as RAM", MEM,
      "        mem_find_slot(vm, gpa)->fd = fd;", "        mem_find_slot(vm, gpa)->fd = fd, "
      "mem_find_slot(vm, gpa)->ram = true;", tests=TM),
    m("device-memory-without-file", "other processes map device memory through its file", MEM,
      "        mem_find_slot(vm, gpa)->fd = fd;", "        (void)fd;", tests=TM),
    m("free-gpa-ignores-high-ram", "device memory goes above high RAM", MEM,
      "        if (s->gpa + s->size > end)\n            end = s->gpa + s->size;", "        ;", tests=TM),
    m("free-gpa-below-4g", "device memory does not go into the MMIO hole", MEM,
      "uint64_t end = VMM_MEM_HIGH_START;", "uint64_t end = 0;", tests=TM),
    m("free-gpa-unaligned", "device memory starts on a 1 GiB boundary", MEM,
      "return ALIGN_UP(end, 1ULL << 30);", "return ALIGN_UP(end, PAGE_SIZE);", tests=TM),
    m("high-ram-at-file-start", "high RAM follows low RAM in the file", MEM,
      "high, p + low, low);", "high, p + low, 0);", tests=TM),
    m("layout-changes-after-sharing", "nobody tells vhost about a slot added later", MEM,
      "    if (m->shared_with) {", "    if (0) {", tests=TM),
    m("shared-survives-destroy", "a new VM starts with a private layout", MEM,
      "    m->shared_with = NULL;\n", "", tests=TM),
    # ---- 内存表 ----
    m("vhost-layout-not-pinned", "the memory table is set once", "src/vhost/vhost.c",
      "    mem_share_layout(vm, name);", "", tests=["vhost_net_test"]),
    m("vdpa-layout-not-pinned", "the IOTLB is filled once", "src/vhost/vdpa.c",
      "    mem_share_layout(v->vm, v->vd.name);\n", "", tests=["vdpa_test"]),
    m("vhost-user-wrong-file", "a region comes with the file behind it", "src/vhost/user.c",
      "m.fds[m.nr_fds++] = s->fd;", "m.fds[m.nr_fds++] = vm->mem.ram_fd;", tests=["vhost_user_test"]),
    # ---- 整机 ----
    m("vhost-user-ram-only", "the back end can use device memory", "src/vhost/user.c",
      "for (s = mem_next_slot(vm, 0); s; s = mem_next_slot(vm, s->gpa + s->size)) {",
      "for (s = mem_next_ram_slot(vm, 0); s; s = mem_next_ram_slot(vm, s->gpa + s->size)) {",
      suite=E2E,
      case="进程内和 vhost-user 后端都对"),
    m("flush-forgotten", "fsync in the guest waits for the host", DEV,
      "if (blk_flush(p->blk) == VMM_OK)", "if (p->blk)", suite=E2E,
      case="guest 的 fsync 也至少慢 0.5 秒"),
]
