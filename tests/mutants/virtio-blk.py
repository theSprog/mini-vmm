# tests/mutants/virtio-blk.py — 里程碑 virtio-blk 的源码变异体，由 tests/mutate.py
# 读取
#
# 请求的切分、检查、落盘时机、分批都能由单元测试 virtio_blk_test 挡住（tests=），
# 后端的丢弃和清零由 blockdev_test 挡住。判据是 OASIS VirtIO 1.3 的第 5.2 节。

BLK = "src/virtio/blk.c"
DEV = "src/block/blockdev.c"
OPTS = "src/opts.c"
T = ["virtio_blk_test"]
B = ["blockdev_test"]

MUTANTS = [
    dict(
        name="flush-after-report",
        breaks="5.2.6.2: without FLUSH negotiated, a write is stable when it completes",
        file=BLK,
        old="    return accepted(b, VIRTIO_BLK_F_FLUSH) ? VIRTIO_BLK_S_OK : do_flush(b, r);\n",
        new="    (void)r;\n    (void)b;\n    return VIRTIO_BLK_S_OK;\n",
        tests=T,
    ),
    dict(
        name="zeroes-not-stable",
        breaks="write zeroes is a write: it needs the same durability as one",
        file=BLK,
        old="    return st == VIRTIO_BLK_S_OK && zeroes ? write_done(b, r) : st;\n",
        new="    return st;\n",
        tests=T,
    ),
    dict(
        name="capacity-in-512-ignored",
        breaks="a request past the end is refused before it reaches the backend",
        file=BLK,
        old="    return sector > b->sectors || nr > b->sectors - sector;\n",
        new="    return sector + nr > b->sectors;\n",
        tests=T,
    ),
    dict(
        name="length-not-checked",
        breaks="5.2.6.1: data length is a multiple of 512",
        file=BLK,
        old="    if (len % SECTOR_SIZE)\n",
        new="    if (0)\n",
        tests=T,
    ),
    dict(
        name="read-only-not-enforced",
        breaks="5.2.6.2: writes to a read-only device fail, whatever the driver negotiated",
        file=BLK,
        old="    if (write && b->blk->read_only)\n",
        new="    if (write && b->blk->read_only && accepted(b, VIRTIO_BLK_F_RO))\n",
        tests=T,
    ),
    dict(
        name="failed-read-leaves-data",
        breaks="2.7.8: used len covers only bytes the device has written",
        file=BLK,
        old="    if (st != VIRTIO_BLK_S_OK || (r.type != VIRTIO_BLK_T_IN && r.type != VIRTIO_BLK_T_GET_ID))\n",
        new="    if (r.type != VIRTIO_BLK_T_IN && r.type != VIRTIO_BLK_T_GET_ID)\n",
        tests=T,
    ),
    dict(
        name="status-at-segment-start",
        breaks="the status byte is the last writable byte, not the start of the last segment",
        file=BLK,
        old="    ((uint8_t *)last->hva)[last->len - 1] = st;\n",
        new="    ((uint8_t *)last->hva)[0] = st;\n",
        tests=T,
    ),
    dict(
        name="header-from-first-segment",
        breaks="2.7.4: the header may be split across descriptors",
        file=BLK,
        old="    vq_iov_copy_out(&hdr, b->iov, vq_seg_slice(b->iov, e->seg, e->n_out, 0, sizeof(hdr)));\n",
        new="    memset(&hdr, 0, sizeof(hdr));\n"
            "    memcpy(&hdr, e->seg[0].hva, e->seg[0].len < sizeof(hdr) ? e->seg[0].len : sizeof(hdr));\n",
        tests=T,
    ),
    dict(
        name="header-not-required",
        breaks="a chain without room for header and status breaks the queue",
        file=BLK,
        old="    if (out < sizeof(hdr) || in < 1) {\n",
        new="    if (out < sizeof(hdr)) {\n",
        tests=T,
    ),
    dict(
        name="serial-not-padded",
        breaks="5.2.6.2: the ID is NUL padded and cut at 20 bytes",
        file=BLK,
        old="    char id[VIRTIO_BLK_ID_BYTES] = { 0 };\n",
        new="    char id[VIRTIO_BLK_ID_BYTES];\n    memset(id, 'x', sizeof(id));\n",
        tests=T,
    ),
    dict(
        name="discard-not-atomic",
        breaks="an invalid segment is found before any segment is executed",
        file=BLK,
        old="        st = check_range(b, r, &g[i]);\n",
        new="        st = check_range(b, r, &g[i]);\n"
            "        if (st == VIRTIO_BLK_S_OK)\n"
            "            do_range(b, r, &g[i]);\n",
        tests=T,
    ),
    dict(
        name="discard-flags-accepted",
        breaks="5.2.6.2: a discard with the unmap bit set is UNSUPP",
        file=BLK,
        old="    if (g->flags & ~(zeroes ? VIRTIO_BLK_WRITE_ZEROES_FLAG_UNMAP : 0u))\n",
        new="    if (g->flags & ~VIRTIO_BLK_WRITE_ZEROES_FLAG_UNMAP)\n",
        tests=T,
    ),
    dict(
        name="segment-count-unchecked",
        breaks="no more segments than max_discard_seg, or the local array overflows",
        file=BLK,
        old="    if (n == 0 || r->out_len % sizeof(raw[0]) || n > max)\n",
        new="    if (n == 0 || r->out_len % sizeof(raw[0]) || n > VIRTIO_BLK_MAX_DISCARD_SEG)\n",
        tests=T,
    ),
    dict(
        name="discard-without-feature",
        breaks="a request type is only valid when its feature was negotiated",
        file=BLK,
        old="    if (!accepted(b, zeroes ? VIRTIO_BLK_F_WRITE_ZEROES : VIRTIO_BLK_F_DISCARD))\n",
        new="    if (!accepted(b, VIRTIO_BLK_F_WRITE_ZEROES))\n",
        tests=T,
    ),
    dict(
        name="notify-per-batch",
        breaks="each completion is published before the next request is processed",
        file=BLK,
        old="            vq_flush(q);\n            virtio_queue_notify(vd, qi);\n        }\n",
        new="        }\n        vq_flush(q);\n        virtio_queue_notify(vd, qi);\n",
        tests=T,
    ),
    dict(
        name="flush-does-not-end-batch",
        breaks="a flush has no time limit, so it ends the batch",
        file=BLK,
        old="    return r.flushed ? VIRTIO_BLK_BATCH : 1 + (unsigned)((out + in) / 65536);\n",
        new="    return 1 + (unsigned)((out + in) / 65536);\n",
        tests=T,
    ),
    dict(
        name="large-requests-cost-one",
        breaks="large requests use up the batch sooner",
        file=BLK,
        old="    return r.flushed ? VIRTIO_BLK_BATCH : 1 + (unsigned)((out + in) / 65536);\n",
        new="    return r.flushed ? VIRTIO_BLK_BATCH : 1;\n",
        tests=T,
    ),
    dict(
        name="batch-end-without-resume",
        breaks="requests left when the batch runs out are processed without another kick",
        file=BLK,
        old="            return true;\n",
        new="            return false;\n",
        tests=T,
    ),
    dict(
        name="seg-max-too-big",
        breaks="a request of seg_max data segments plus header and status fits the queue",
        file="include/virtio/blk.h",
        old="(VIRTIO_BLK_QUEUE_SIZE - 2)",
        new="VIRTIO_BLK_QUEUE_SIZE",
        tests=T,
    ),
    dict(
        name="ro-offers-discard",
        breaks="a read-only device offers neither DISCARD nor WRITE_ZEROES",
        file=BLK,
        old="        vd->dev_features |= FEATURE(VIRTIO_BLK_F_RO);\n        return;\n",
        new="        vd->dev_features |= FEATURE(VIRTIO_BLK_F_RO);\n",
        tests=T,
    ),
    dict(
        name="backend-zero-range-unmaps",
        breaks="write zeroes without UNMAP keeps the host space allocated",
        file=DEV,
        old="        r = unmap ? try_fallocate(",
        new="        r = true ? try_fallocate(",
        tests=B,
    ),
    dict(
        name="backend-zeroes-no-fallback",
        breaks="write zeroes works on a host file that cannot punch or zero ranges",
        file=DEV,
        old="            r = write_zero_bytes(bd, offset, len);\n",
        new="            (void)write_zero_bytes;\n",
        tests=B,
    ),
    dict(
        name="backend-discard-unchecked",
        breaks="discard stays inside the image and off read-only drives",
        file=DEV,
        old="    int r = check_unmap(bd, \"discard\", offset, len);\n",
        new="    int r = VMM_OK;\n",
        tests=B,
    ),
    dict(
        name="uint-sign-accepted",
        breaks="a signed number is not a valid unsigned property",
        file=OPTS,
        old="    if (!v[0] || strspn(v, \"0123456789\") != strlen(v) || n < min || n > max)\n",
        new="    if (!v[0] || n < min || n > max)\n",
        tests=["opts_test"],
    ),
]
