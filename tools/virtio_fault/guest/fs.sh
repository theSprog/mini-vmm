# fs.sh — 共享目录：virtiofs、9p

mount_share() {
    mkdir -p /run/share
    case "$DRIVER" in
    virtiofs) mount -t virtiofs dut /run/share ;;
    9pnet_virtio) mount -t 9p -o trans=virtio,version=9p2000.L,msize=524288 dut /run/share ;;
    esac
}

load_start() {
    mount_share && touch /run/share/file &&
        start_load blkcheck load /run/share/file /run/blk.state
}

# 9p 的驱动在还有挂载时一直等着不解绑，这是它的设计，所以先停下来卸载
before_op() {
    [ "$DRIVER" = 9pnet_virtio ] && [ "$op" != none ] || return 0
    stop_load && umount /run/share
}

load_stop() {
    stop_load
    rc=$?
    grep -q ' /run/share ' /proc/mounts && umount /run/share
    return $rc
}

check() {
    mount_share && blkcheck verify /run/share/file /run/blk.state && umount /run/share
}
