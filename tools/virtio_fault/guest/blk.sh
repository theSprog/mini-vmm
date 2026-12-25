# blk.sh — 块设备：virtio_blk、virtio_scsi 上的盘、virtio_pmem

disk_node() {
    d=$(ls -d "$VDEV_DIR"/virtio*/block/* "$VDEV_DIR"/virtio*/host*/target*/*/block/* \
        "$VDEV_DIR"/virtio*/ndbus*/region*/namespace*/block/* 2>/dev/null | head -n 1)
    [ -n "$d" ] && [ -b "/dev/$(basename "$d")" ] && echo "/dev/$(basename "$d")"
}

load_start() { until_ok disk_node > /run/disk && start_load blkcheck load "$(cat /run/disk)" /run/blk.state; }

load_stop() { stop_load; }

check() { until_ok disk_node > /run/disk && blkcheck verify "$(cat /run/disk)" /run/blk.state; }
