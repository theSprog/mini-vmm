# tests/mutants/vhost-vsock.py — 里程碑 vhost-vsock 的源码变异体，由 tests/mutate.py 读取
#
# 判据是 linux drivers/vhost/vsock.c 对用户态的要求，由 vhost_vsock_test 挡住，其中一半用例
# 用真的 /dev/vhost-vsock。和 vhost-net 共用的部分（src/vhost/vhost.c）的变异体在
# vhost-net.py，这里只放两边看法不同的。

VS = "src/vhost/vsock.c"
VHOST = "src/vhost/vhost.c"
T = ["vhost_vsock_test"]


def m(name, breaks, file, old, new):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=T)


MUTANTS = [
    # ---- 打开 ----
    m("cid-not-set", "the kernel finds the instance by its CID", VS,
      "    if (ioctl(v->fd, VHOST_VSOCK_SET_GUEST_CID, &cid) == 0)\n",
      "    (void)cid;\n    if (1)\n"),
    m("cid-in-use-unexplained", "a CID that another guest uses is named in the error", VS,
      "    if (errno == EADDRINUSE)\n", "    if (0)\n"),
    m("config-cid-missing", "the driver reads its CID from the configuration space", VS,
      "    v->cfg.guest_cid = htole64(guest_cid);\n", ""),
    m("features-not-checked", "a ring feature offered to the guest must be implemented by vhost",
      VS, "v->vm, RING_FEATURES, &have)", "v->vm, 0, &have)"),
    m("kernel-features-leak", "features between VMM and kernel are not for the guest", VS,
      "    v->vd.dev_features = have & DEV_FEATURES;\n", "    v->vd.dev_features = have;\n"),
    m("no-seqpacket", "SEQPACKET is offered when the kernel implements it", VS,
      "    v->vd.dev_features = have & DEV_FEATURES;\n", "    v->vd.dev_features = 0;\n"),
    m("open-leaks-fd", "a failed open leaves no instance behind", VS,
      "        set_cid(v) != VMM_OK) {\n        instance_close(v);\n",
      "        set_cid(v) != VMM_OK) {\n"),
    # ---- 启动 ----
    m("features-not-negotiated", "the kernel gets exactly what the driver accepted", VS,
      "v->vd.driver_features & (RING_FEATURES | DEV_FEATURES);",
      "(RING_FEATURES | DEV_FEATURES);"),
    m("seqpacket-not-passed", "the kernel allows SEQPACKET sockets only when it was negotiated",
      VS, "v->vd.driver_features & (RING_FEATURES | DEV_FEATURES);",
      "v->vd.driver_features & RING_FEATURES;"),
    m("run-before-rings", "the kernel may only run when it has both rings", VS,
      "        if (vhost_vq_hand_over(&v->vq[i]) != VMM_OK)\n            return VMM_ERR_SYS;\n"
      "    return set_running(v, 1);\n",
      "        if ((i == 1 && set_running(v, 1) != VMM_OK) ||\n"
      "            vhost_vq_hand_over(&v->vq[i]) != VMM_OK)\n            return VMM_ERR_SYS;\n"
      "    return VMM_OK;\n"),
    m("never-runs", "handing over the rings does not start the kernel", VS,
      "    return set_running(v, 1);\n", "    return VMM_OK;\n"),
    m("start-failure-ignored", "a device whose queues the kernel refused needs a reset", VS,
      "        virtio_device_error(vd, \"vhost-vsock did not start\");\n", ""),
    m("start-failure-keeps-instance", "a failed start gives everything back", VS,
      "    if (start(v) != VMM_OK) {\n        stop(v);\n", "    if (start(v) != VMM_OK) {\n"),
    m("half-enabled", "both packet queues are needed", VS,
      "    if (!vd->queues[VSOCK_RXQ].enabled || !vd->queues[VSOCK_TXQ].enabled) {\n",
      "    if (0) {\n"),
    # ---- 复位 ----
    m("reset-keeps-running", "after a reset the kernel must not touch guest memory", VS,
      "    stop(of(vd));\n}\n\nstatic void vhost_vsock_irq", "    (void)vd;\n}\n\nstatic void vhost_vsock_irq"),
    m("reset-only-stops", "connections of the old guest end with a reset", VS,
      "            vhost_vq_take_back(&v->vq[i]);\n        instance_close(v);\n",
      "            vhost_vq_take_back(&v->vq[i]);\n"),
    m("reset-always-replaces", "a device that never ran keeps its instance", VS,
      "    if (v->started) {\n        v->started = false;\n", "    if (v->fd >= 0) {\n"),
    m("kicks-before-stop", "the kernel stops before the queues come back", VS,
      "        set_running(v, 0);\n        for (i = 0; i < VHOST_VSOCK_NR_VQS; i++)\n"
      "            vhost_vq_take_back(&v->vq[i]);\n",
      "        for (i = 0; i < VHOST_VSOCK_NR_VQS; i++)\n"
      "            vhost_vq_take_back(&v->vq[i]);\n        set_running(v, 0);\n"),
    m("queues-keep-old-instance", "the queues follow the new instance", VS,
      "        v->vq[i].vhost_fd = v->fd;\n",
      "        v->vq[i].vhost_fd = v->vq[i].vhost_fd ? v->vq[i].vhost_fd : v->fd;\n"),
    m("lost-cid-crashes-on", "without an instance the device needs a reset", VS,
      "    if (v->fd < 0) {\n        virtio_device_error(vd, \"the vhost-vsock instance is gone\");\n"
      "        return;\n    }\n",
      "    if (v->fd < 0)\n        return;\n"),
    m("lost-cid-is-final", "every reset tries again to get the CID", VS,
      "    if (v->fd < 0 && instance_open(v) != VMM_OK)\n",
      "    if (i == VHOST_VSOCK_NR_VQS && instance_open(v) != VMM_OK)\n"),
    # ---- 中断和错误 ----
    m("call-not-synced", "the call eventfds follow the transport's interrupt routing", VS,
      "            vhost_call_sync(&of(vd)->vq[i].call);\n", "            (void)vd;\n"),
    m("error-keeps-connections", "a broken queue ends the connections too", VS,
      "    stop(of(vd));\n    virtio_device_error(", "    virtio_device_error("),
    m("error-not-reported", "a queue the kernel cannot process makes the device need a reset", VS,
      "    virtio_device_error(vd, \"vhost-vsock reported an error\");\n", ""),
    m("wrong-vring", "each queue is handed over as its own vring", VHOST,
      "    q->index = index;\n", "    q->index = 0;\n"),
    # ---- e2e ----
    dict(
        name="reboot-hangs-peers",
        breaks="host programs see their connections end when the guest reboots",
        file=VS,
        old="            vhost_vq_take_back(&v->vq[i]);\n        instance_close(v);\n",
        new="            vhost_vq_take_back(&v->vq[i]);\n",
        suite="vhost-vsock",
    ),
]
