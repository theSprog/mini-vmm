# tests/mutants/virtio-mem.py — 里程碑 virtio-mem 的源码变异体，由 tests/mutate.py 读取
#
# 判据是 VirtIO 1.4 第 5.15 节（请求、应答、配置空间、两种复位）、include/mem_plug.h 对块的
# 状态、通知次序和还页的约定，以及 include/vhost/ 里各后端对内存表和 IOTLB 的约定。

DEV = "src/virtio/mem.c"
GLUE = "src/virtio/mem_device.c"
PLUG = "src/mem_plug.c"
MEM = "src/mem.c"
BACK = "src/mem_backend.c"
VHOST = "src/vhost/vhost.c"
VDPA = "src/vhost/vdpa.c"
TD = ["virtio_mem_test"]
TP = ["mem_plug_test"]


def m(name, breaks, file, old, new, tests=TD):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=tests)


MUTANTS = [
    # ---- 请求 ----
    m("empty-request", "a request names at least one block", DEV, "return len && gpa %", "return gpa %"),
    m("misaligned", "addresses are multiples of the block size", DEV,
      "len && gpa % s->blocks->block_size == 0 &&", "len &&"),
    m("end-behind-region", "the end is inside the region", DEV,
      " &&\n           len <= s->size - (gpa - s->gpa);", ";"),
    m("plug-plugged", "plugging a plugged block is an error", DEV,
      " || range_state(m, gpa, len) != ALL_UNPLUGGED", " || range_state(m, gpa, len) == ALL_PLUGGED"),
    m("unplug-mixed", "every block of an unplug request is plugged", DEV,
      "range_state(m, gpa, len) != ALL_PLUGGED", "range_state(m, gpa, len) == ALL_UNPLUGGED"),
    m("over-requested", "never more than requested_size", DEV,
      "    if (m->slot->blocks->plugged_size + len > le64toh(m->cfg.requested_size))\n"
      "        return VIRTIO_MEM_RESP_NACK;\n", ""),
    m("requested-exclusive", "exactly requested_size is allowed", DEV,
      "plugged_size + len > le64toh", "plugged_size + len >= le64toh"),
    m("limit-is-error", "a request that came too late is not a driver bug", DEV,
      "return VIRTIO_MEM_RESP_NACK;", "return VIRTIO_MEM_RESP_ERROR;"),
    m("busy-is-error", "a host without memory asks to try again", DEV,
      "return VIRTIO_MEM_RESP_BUSY;", "return VIRTIO_MEM_RESP_ERROR;"),
    m("plug-result-ignored", "ACK only when the memory is there", DEV,
      "    if (mem_plug(m->vm, gpa, len) != VMM_OK) {", "    if (mem_plug(m->vm, gpa, len) == 12345) {"),
    m("state-mixed", "a range in both states is MIXED", DEV,
      "[MIXED]         = VIRTIO_MEM_STATE_MIXED", "[MIXED]         = VIRTIO_MEM_STATE_UNPLUGGED"),
    m("state-swapped", "PLUGGED is 0", DEV,
      "        [ALL_PLUGGED]   = VIRTIO_MEM_STATE_PLUGGED,\n        [ALL_UNPLUGGED] = VIRTIO_MEM_STATE_UNPLUGGED,",
      "        [ALL_PLUGGED]   = VIRTIO_MEM_STATE_UNPLUGGED,\n        [ALL_UNPLUGGED] = VIRTIO_MEM_STATE_PLUGGED,"),
    m("unplug-all-checks-args", "UNPLUG_ALL has no arguments", DEV,
      "    case VIRTIO_MEM_REQ_UNPLUG_ALL:\n",
      "    case VIRTIO_MEM_REQ_UNPLUG_ALL:\n        if (!range_ok(m, gpa, len)) {\n"
      "            r = VIRTIO_MEM_RESP_ERROR;\n            break;\n        }\n"),
    m("unknown-type-acked", "an unknown request is an error", DEV,
      "    default:\n        r = VIRTIO_MEM_RESP_ERROR;", "    default:\n        r = VIRTIO_MEM_RESP_ACK;"),
    m("short-request", "a request that is too short breaks the queue", DEV,
      "iov_read(in, n_in, 0, &req, sizeof(req)) < sizeof(req) ||", "!iov_read(in, n_in, 0, &req, sizeof(req)) ||"),
    m("short-response", "there must be room for the response", DEV,
      " ||\n        iov_len(out, n_out) < sizeof(resp))", ")"),
    # ---- 配置空间和复位 ----
    m("plugged-size-stale", "plugged_size follows every request", DEV,
      "    update_plugged(m);\n    /*", "    /*"),
    m("silent-resize", "the driver hears about requested_size", DEV,
      "    virtio_config_changed(&m->vd);\n", ""),
    m("system-reset-keeps", "a new system starts without plugged blocks", DEV,
      "    mem_unplug(m->vm, m->slot->gpa, m->slot->size);\n    update_plugged(m);\n}", "}"),
    m("feature-missing", "unplugged memory must not be touched", DEV,
      "1ULL << VIRTIO_MEM_F_UNPLUGGED_INACCESSIBLE", "0"),
    # ---- 命令行和 monitor ----
    m("block-size-any", "block sizes are powers of two", GLUE,
      " || d->block_size & (d->block_size - 1)", ""),
    m("block-size-small", "a block holds a huge page", GLUE, "d->block_size < MEM_BLOCK_MIN || ", ""),
    m("requested-unaligned", "requested-size is in whole blocks", GLUE, " || d->requested % d->block_size", ""),
    m("requested-too-large", "requested-size fits into size", GLUE,
      "    if (d->requested > d->size) {", "    if (0) {"),
    m("region-misaligned", "the region starts at a multiple of the block size", GLUE,
      "    gpa = (gpa + d->block_size - 1) & ~(d->block_size - 1);\n", ""),
    m("monitor-unaligned", "a size in whole blocks", GLUE, " || mib % block)", ")"),
    m("monitor-too-large", "at most the size of the region", GLUE, " || mib > max", ""),
    m("monitor-first-device", "the command names its device", GLUE,
      "d && strcmp(d->id, argv[1]);", "d && 0;"),
    m("reset-not-wired", "a system reset reaches the blocks", GLUE,
      "    virtio_mem_system_reset(&d->mem);\n", ""),
    # ---- 块的状态 ----
    m("run-ignores-end", "a run ends where the caller asks", PLUG,
      "return stop - gpa < max ? stop - gpa : max;", "return stop - gpa;", TP),
    m("unplugged-usable", "gpa_to_hva knows about blocks", MEM,
      "    if (s->blocks && (mem_plug_run(s, gpa, len, &plugged) < len || !plugged))\n"
      "        return GPA_ERR_UNPLUGGED;\n", "    (void)plugged;\n", TP),
    m("only-first-block-checked", "every block of a range is plugged", MEM,
      "(mem_plug_run(s, gpa, len, &plugged) < len || !plugged)",
      "(mem_plug_run(s, gpa, 1, &plugged) < 1 || !plugged)", TP),
    m("range-skips-unplugged", "a range ends before an unplugged block", PLUG,
      "        if (plugged) {\n            *r", "        if (plugged || s->blocks) {\n            *r", TP),
    m("unplug-keeps-memory", "unplugged memory goes back to the host", PLUG,
      "(gpa - s->gpa), run);\n        mem_release(vm, s, gpa, run);", "(gpa - s->gpa), run);", TP),
    m("release-before-notify", "back ends let go before the pages go", PLUG,
      "        notify(vm, NULL, gpa, run, s->blocks->block_size, false);\n",
      "        mem_release(vm, s, gpa, run);\n"
      "        notify(vm, NULL, gpa, run, s->blocks->block_size, false);\n", TP),
    m("notify-before-state", "back ends see the new state", PLUG,
      "        set_plugged(s, gpa, run, false);\n        notify(vm, NULL, gpa, run, s->blocks->block_size, false);",
      "        notify(vm, NULL, gpa, run, s->blocks->block_size, false);\n        set_plugged(s, gpa, run, false);", TP),
    m("refusal-ignored", "a back end can refuse", PLUG, "    if (!refused)\n", "    if (1)\n", TP),
    m("no-rollback", "those before the one that refused take it back", PLUG,
      "    notify(vm, refused, gpa, len, s->blocks->block_size, false);\n", "", TP),
    m("rollback-to-all", "those after it never had it", PLUG,
      "    notify(vm, refused, gpa,", "    notify(vm, NULL, gpa,", TP),
    m("refused-keeps-memory", "a refused block leaves no memory", PLUG,
      "    mem_release(vm, s, gpa, len);\n    return VMM_ERR_NOMEM;\n}\n\nvoid",
      "    return VMM_ERR_NOMEM;\n}\n\nvoid", TP),
    m("failed-commit-keeps-memory", "what was allocated before the failure goes back", PLUG,
      "        mem_release(vm, s, gpa, len);\n        return VMM_ERR_NOMEM;",
      "        return VMM_ERR_NOMEM;", TP),
    # ---- 内存后端 ----
    m("reserve-allocates", "a region starts without memory", PLUG,
      "mem_backend_reserve(&vm->cfg.mem_backend, size, &hva, &fd)",
      "mem_backend_alloc(&vm->cfg.mem_backend, size, &hva, &fd)", TP),
    m("hugetlb-lazy", "huge pages are allocated when the block is plugged", BACK,
      "b->prealloc || b->hugetlb, hva, len", "b->prealloc, hva, len", TP),
    m("stays-locked", "unplugged memory is unlocked", BACK, "b->lock && munlock(hva, len) < 0", "0", TP),
    m("file-leaks", "the file of the region is closed with the VM", MEM,
      "        if (s->fd_owned)\n            close(s->fd);\n", "", TP),
    m("discard-refuses-blocks", "a balloon may use plugged blocks", MEM,
      "if (!s->ram && !s->blocks)", "if (!s->ram)", TP),
    # ---- 内核后端 ----
    m("vhost-old-table", "vhost gets a new table", VHOST,
      "return in->fd < 0 ? VMM_OK : set_mem_table(in);", "return VMM_OK;",
      ["vhost_net_test", "vhost_vsock_test"]),
    m("vhost-closed-instance", "without an instance there is no table", VHOST,
      "return in->fd < 0 ? VMM_OK : set_mem_table(in);", "return set_mem_table(in);", ["vhost_vsock_test"]),
    m("vhost-listens-twice", "one listener per instance, however often it is opened", VHOST,
      "    if (!in->mem.changed) {", "    {", ["vhost_vsock_test"]),
    m("vhost-no-merge", "too many ranges are merged", VHOST,
      "for (merge = 0; merge < 2; merge++)", "for (merge = 0; merge < 1; merge++)", ["vhost_net_test"]),
    m("vhost-always-merge", "the table is exact when it fits", VHOST,
      "for (merge = 0; merge < 2; merge++)", "for (merge = 1; merge < 2; merge++)", ["vhost_net_test"]),
    m("vhost-merge-across-slots", "slots are not neighbours in this process", VHOST,
      "if (merge && last && mem_find_slot(vm, last->guest_phys_addr) == mem_find_slot(vm, r.gpa))",
      "if (merge && last)", ["vhost_net_test"]),
    m("vhost-table-refused", "a table that the kernel refuses refuses the memory", VHOST,
      "        vmm_err(\"%s: VHOST_SET_MEM_TABLE failed: %s\", in->name, strerror(errno));\n"
      "        return VMM_ERR_SYS;",
      "        vmm_err(\"%s: VHOST_SET_MEM_TABLE failed: %s\", in->name, strerror(errno));\n"
      "        return VMM_OK;", ["vhost_net_test"]),
    m("vdpa-one-map", "blocks that go separately are mapped separately", VDPA,
      "step = block ? block : len;", "step = len;", ["vdpa_test"]),
    m("vdpa-no-map", "the device can reach plugged memory", VDPA,
      "    if (r == VMM_OK && plugged) {\n        mem_next_range", "    if (0) {\n        mem_next_range",
      ["vdpa_test"]),
    m("vdpa-no-unmap", "the device lets go of unplugged memory", VDPA,
      "    if (r != VMM_OK || !plugged)\n", "    if (r != VMM_OK)\n", ["vdpa_test"]),
    m("vdpa-half-map-stays", "a failed plug leaves no maps", VDPA,
      "    if (r != VMM_OK || !plugged)\n", "    if (!plugged)\n", ["vdpa_test"]),
    m("vdpa-late-range-check", "a region that cannot be mapped is refused at the start", VDPA,
      "    for (s = mem_next_slot(v->vm, 0); s; s = mem_next_slot(v->vm, s->gpa + s->size))\n",
      "    for (s = mem_next_slot(v->vm, 0); s; s = NULL)\n", ["vdpa_test"]),
    # ---- 字节数的写法 ----
    m("size-negative", "a size has no sign", "src/opts.c",
      "    if (s[0] < '0' || s[0] > '9')\n        return VMM_ERR_INVAL;\n    errno = 0;",
      "    errno = 0;", ["opts_test"]),
    m("size-suffix-overflow", "the suffix must not overflow", "src/opts.c",
      " || v > UINT64_MAX >> shift", "", ["opts_test"]),
    m("size-garbage", "nothing follows the suffix", "src/opts.c", "    if (*end || errno || v", "    if (errno || v", ["opts_test"]),
    # ---- 端到端 ----
    dict(name="not-wired-e2e", breaks="back ends reach plugged memory in a real guest", file=PLUG,
         old="    vm->mem.listeners = l;", new="    (void)vm;", suite="virtio-mem",
         case="插上、拔出、再插上之后"),
]
