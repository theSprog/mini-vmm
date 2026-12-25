# tests/mutants/virtio-fault-inject.py — 里程碑 virtio-fault-inject 的源码变异体，由 tests/mutate.py 读取
#
# 注入越过规范会让驱动替它背锅，漏掉注入又会让一切看起来都好，所以两个方向都要有变异体。前者
# 的判据是 VirtIO 1.4 里各条对设备的要求，用单元测试抓；后者还包括 guest 里的负载和检查，用
# e2e suite 抓。

F = "src/virtio/faults.c"
V = "src/virtio/virtio.c"
Q = "src/virtio/virtqueue.c"
T = ["virtio_faults_test"]
BLKCHECK = "tools/virtio_fault/guest/blkcheck.c"
ECHOCHECK = "tools/virtio_fault/guest/echocheck.c"
RUN = "tools/virtio_fault/guest/run.sh"
TOOL = "tools/virtio_fault/virtio_fault.py"
E2E = "virtio-fault-inject"


def m(name, breaks, file, old, new, **how):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, **how)


MUTANTS = [
    # ---- 越过规范 ----
    m("reorder-everywhere", "only independent requests may complete out of order", F,
      "return q->f->cfg.reorder && (q->f->vd->unordered_queues >> q->qi & 1);",
      "return q->f->cfg.reorder;", tests=T),
    m("group-torn", "buffers of one flush become visible together", F,
      "free_order ? h->n : last, c->delay_us)", "h->n, c->delay_us)", tests=T),
    m("ordered-queue-overtakes", "an ordered queue never lets a later completion pass", F,
      "        if (!free_order && h->due < before)\n            h->due = before;\n", "", tests=T),
    m("notify-before-driver-ok", "a device must not notify before DRIVER_OK", V,
      "    if (device_live(vd) && vd->queues[qi].enabled)\n        vd->transport->notify_queue(vd, qi);",
      "    vd->transport->notify_queue(vd, qi);",
      tests=T),
    m("reset-keeps-completions", "after a reset the device leaves the queue alone", F,
      "    q->nr_held = q->nr_new = 0;\n    q->irq_due = NEVER;\n    q->config_due = false;\n",
      "    q->config_due = false;\n", tests=T),
    m("settle-skipped", "a control request takes effect after the requests before it", V,
      "    if (vd->hooks)\n        vd->hooks->settle(vd);", "    (void)vd;", tests=T),
    m("notification-lost", "a held notification is delivered in the end", F,
      "        if (q->irq_due <= now) {\n            q->irq_due = NEVER;\n"
      "            vd->transport->notify_queue(vd, q->qi);",
      "        if (q->irq_due <= now) {\n            q->irq_due = NEVER;", tests=T),
    m("stop-loses-completions", "stopping hands over what was held", F,
      "    virtio_pause(vd);\n    on_settle(vd);\n    for (i = 0; i < vd->nr_queues; i++)\n"
      "        vq_set_sink(&vd->queues[i].vq, NULL, NULL);",
      "    virtio_pause(vd);\n    for (i = 0; i < vd->nr_queues; i++)\n"
      "        vq_set_sink(&vd->queues[i].vq, NULL, NULL);", tests=T),
    m("offloaded-accepted", "a device whose queues are elsewhere cannot hold completions", F,
      "    if (vd->offloaded && (", "    if (0 && (", tests=T),
    # ---- 少做了 ----
    m("seed-ignored", "the seed decides the order", F,
      "mix(mix(mix(q->f->cfg.seed)", "mix(mix(mix(1)", tests=T),
    m("batch-never-full", "a full batch does not wait for the timeout", F,
      "if (batch && q->nr_held >= batch)", "if (batch && q->nr_held > batch)", tests=T),
    m("extra-after-completion", "an extra notification comes while there is nothing to see", F,
      "    decide(q, now);\n    q->nr_new = 0;\n    q->flushes++;\n",
      "    decide(q, now);\n    q->nr_new = 0;\n    q->flushes++;\n    release(q, NEVER);\n",
      tests=T),
    m("step-repeats", "a step acts once", F,
      "if (f->steps == f->cfg.at)", "if (f->cfg.at && f->steps >= f->cfg.at)", tests=T),
    m("release-does-nothing", "do=release hands over everything held", F,
      "if (f->cfg.action == VIRTIO_FAULT_RELEASE)", "if (0)", tests=T),
    m("hooks-lost-on-reset", "faults go on after the driver sets the device up again", V,
      "    if (q->enabled && vd->hooks)\n        vd->hooks->queue_enabled(vd, qi);",
      "", tests=T),
    m("wrong-every-time", "wrong= spoils one entry", F,
      "q->f->cfg.wrong && !atomic_exchange(&q->f->wronged, true)", "q->f->cfg.wrong", tests=T),
    m("sink-skipped", "completions go through the sink", Q,
      "    if (q->sink)\n        q->sink->push(q->sink_opaque, &e->ref, written);\n    else\n",
      "", tests=T),
    # ---- guest 一侧和工具 ----
    m("wrong-block-accepted", "a block with another block's content is wrong", BLKCHECK,
      "v >> 32 == block && (", "(", suite=E2E,
      case="blkcheck: another block's content"),
    m("altered-byte-accepted", "one changed byte is wrong", ECHOCHECK,
      "        if (a[i] != b[i]) {", "        if (i < 4 && a[i] != b[i]) {", suite=E2E,
      case="echocheck: one changed byte"),
    m("faults-never-on", "the tool turns the faults on before the operation", TOOL,
      '"": ["%s %s" % (fault, setting)]', '"": ["%s seed=1" % fault]', suite=E2E,
      case="completions held and handed over out of order"),
    m("hang-is-fine", "a load that does not stop fails its cell", RUN,
      '    wait_for $! || hang "$what"\n', '    wait_for $! || return 0\n', suite=E2E,
      case="a request that never completes hangs the load"),
]
