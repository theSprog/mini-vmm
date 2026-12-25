# kv.sh — virtio-kv，一张和 host 共用的表。驱动是模块，由 host 编好放在这里

insmod ./virtio_kv.ko || exit 1

# kvcheck 在设备回来之后重新打开它接着做，所以没有哪个操作可以让它出错
OPS_KEEPING_LOAD="none rebind transport_rebind replug suspend hibernate cpus"

load_start() { start_load kvcheck load; }

load_stop() { stop_load; }

check() { kvcheck verify; }
