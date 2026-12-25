# tests/mutants/custom-virtio.py — virtio-kv 设备、它保管的表和 guest 驱动的源码变异体，由
# tests/mutate.py 读取
#
# breaks 引用的规定在 include/virtio/kv_abi.h。设备由单元测试挡住；驱动只能装进 guest 才跑得起
# 来，是 e2e mutant。

KV = "src/virtio/kv.c"
STORE = "src/virtio/kv_store.c"
DRIVER = "tools/guest/kv/virtio_kv.c"
CHECK = "tools/guest/kv/kvcheck.c"


def unit(name, breaks, file, old, new):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=["virtio_kv_test"])


def e2e(name, breaks, file, old, new, case, suite="custom-virtio"):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, case=case, suite=suite)


MUTANTS = [
    # ---- 设备 ----
    unit("cancel-overtakes-wait",
         "the device takes in every WAIT already available before it executes a CANCEL",
         KV, "        take_waits(kv);\n        if (vq_broken(", "        if (vq_broken("),
    unit("cancel-ends-all", "CANCEL ends only the waits with its tag",
         KV, "tag ? w->tag != *tag\n", "tag ? 0\n"),
    unit("write-wakes-nobody", "SET and DEL complete the waits whose version differs now",
         KV, "    if (res == KV_OK)\n        finish_parked(kv, NULL);\n", ""),
    unit("any-write-wakes-all", "a wait stays while the version of its key is the known one",
         KV, "w->version == kv_store_version(&kv->store, w->key, w->key_len))", "0)"),
    unit("host-write-wakes-nobody", "a change by the host completes waits like a SET does",
         KV, "key, key_len, value, value_len, NULL);\n\n    finish_parked(kv, NULL);\n",
         "key, key_len, value, value_len, NULL);\n\n"),
    unit("answer-truncated", "an answer that does not fit is TOOSMALL and no data is written",
         KV, "bool fits = r->len <= iov_len(in, n_in) - sizeof(struct virtio_kv_resp);",
         "bool fits = true;"),
    unit("key-length-trusted", "key_len is checked against the descriptors",
         KV, "        le32toh(h.key_len) > len - sizeof(h) ||\n", ""),
    unit("flag-without-feature", "IF_VERSION is INVAL unless CAS was negotiated",
         KV, "changes && cas ? VIRTIO", "changes ? VIRTIO"),
    unit("reset-keeps-waits", "a device reset drops the requests it holds",
         KV, "    ((struct virtio_kv *)vd)->nr_parked = 0;\n", "    (void)vd;\n"),
    unit("reset-clears-table", "the table belongs to the host and outlives a device reset",
         KV, "    ((struct virtio_kv *)vd)->nr_parked = 0;\n",
         "    ((struct virtio_kv *)vd)->nr_parked = 0;\n"
         "    kv_store_destroy(&((struct virtio_kv *)vd)->store);\n"),
    unit("capacity-changes-silently", "a new capacity comes with a configuration change",
         KV, "    virtio_config_changed(&kv->vd);\n", ""),
    # ---- 表 ----
    unit("versions-start-over", "one counter for the whole table, versions never repeat",
         STORE, "e->version = ++s->last_version;", "e->version = ++s->last_version - (found ? 0 : i);"),
    unit("next-needs-the-key", "NEXT does not need the previous key to still exist",
         STORE, "    return i < s->nr ? s->ents[i] : NULL;",
         "    return (found || !len) && i < s->nr ? s->ents[i] : NULL;"),
    unit("keys-are-strings", "keys are bytes, a zero byte does not end them",
         STORE, "memcmp(e->data, key, n)", "strncmp((const char *)e->data, key, n)"),
    unit("no-shrinking-when-over", "over capacity, a SET that needs less space still succeeds",
         STORE, "if (new > old && ", "if ("),
    unit("space-not-given-back", "a deleted key frees what it used",
         STORE, "    s->used -= cost(len, s->ents[i]->value_len);\n", ""),
    # ---- 驱动 ----
    e2e("interrupt-not-enabled", "after draining the queue the driver asks for the next interrupt",
        DRIVER, "while (!virtqueue_enable_cb(vq))", "while (0)",
        case="SET, GET, DEL"),
    e2e("nobody-gets-the-room", "a returned buffer wakes the threads waiting for room",
        DRIVER, "    wake_up(&q->room);\n".replace("    ", "\t"), "",
        case="more waits than the queue holds"),
    e2e("signal-ignored", "a signal ends a wait, the driver cancels it",
        DRIVER, "if (!wait_for_completion_interruptible(&wait->done))\n\t\treturn 0;",
        "wait_for_completion(&wait->done);\n\tif (1)\n\t\treturn 0;",
        case="a signal ends the wait"),
    e2e("cancel-without-the-tag", "CANCEL names the tag of the wait it is for",
        DRIVER, "\tcancel->req.tag = wait->req.tag;\n", "",
        case="a signal ends the wait"),
    e2e("reset-forgets-requests", "after a reset the driver takes back what the device had",
        DRIVER, "\t\twhile ((cmd = virtqueue_detach_unused_buf(q->vq)))\n",
        "\t\twhile ((cmd = NULL))\n",
        case="unbinding the driver ends both kinds"),
    e2e("stop-leaves-sleepers", "stopping the device wakes the threads waiting for room",
        DRIVER, "\t\twake_up_all(&q->room);\n", "",
        case="unbinding the driver ends both kinds"),
    e2e("file-holds-nothing", "an open file keeps the driver's structure alive",
        DRIVER, "\tkref_get(&container_of(f->private_data, struct kv_dev, misc)->ref);\n", "",
        case="SET, GET, DEL"),
    e2e("value-buffer-leaked", "every buffer is freed once the device returned it",
        DRIVER, "\tkfree(cmd->in);\n", "",
        case="every answer is right, no memory leaks"),
    e2e("capacity-not-read-again", "a configuration change makes the driver read the new capacity",
        DRIVER, "\tschedule_work(&kv->config_work);\n", "\t(void)kv;\n",
        case="the driver learns of a new capacity"),
    e2e("wait-without-the-feature", "a feature that was not negotiated is not used",
        DRIVER, "x->type == VIRTIO_KV_T_WAIT && !(kv->features & BIT_ULL(VIRTIO_KV_F_WAIT))",
        "0",
        case="without the features the driver refuses"),
    e2e("queue-not-locked", "virtqueue_add and virtqueue_get_buf on one queue are serialized",
        DRIVER, "\t\tspin_lock_irqsave(&q->lock, flags);\n\t\tr = virtqueue_add_sgs"
        "(q->vq, sgs, out, in, cmd, GFP_ATOMIC);\n\t\tif (!r)\n"
        "\t\t\tnotify = virtqueue_kick_prepare(q->vq);\n\t\tspin_unlock_irqrestore(&q->lock, flags);\n",
        "\t\tlocal_irq_save(flags);\n\t\tr = virtqueue_add_sgs"
        "(q->vq, sgs, out, in, cmd, GFP_ATOMIC);\n\t\tif (!r)\n"
        "\t\t\tnotify = virtqueue_kick_prepare(q->vq);\n\t\tlocal_irq_restore(flags);\n",
        case="every answer is right, no memory leaks"),
    e2e("suspend-keeps-the-queues", "before suspend the device is reset and the queues are gone",
        DRIVER, "\tkv_stop(vdev->priv);\n\treturn 0;\n", "\treturn 0;\n",
        suite="virtio-fault-inject",
        case="suspend.batch.s1"),
    # kvcheck 自己：真的丢了一次加法时要说得出来
    e2e("counter-lost-updates", "kvcheck counts additions, a lost one makes it fail",
        CHECK, "text, strlen(text), NULL, 0, &a.version);", "text, strlen(text), NULL, 0, NULL);",
        case="every answer is right, no memory leaks"),
]
