# memory.sh — 增减 guest 内存的设备：virtio_balloon、virtio_mem
#
# 编号对应的几个同步点上由 host 改变目标大小：注入开始时让内存变化，ID.off 时恢复，之后
# ID.change 和 ID.back 再来一遍，看设备还听不听话。

memtotal() { awk '/^MemTotal/ { print $2 }' /proc/meminfo; }

at_start() { [ "$(memtotal)" = "$MEM_AT_START" ]; }
changed() {
    d=$(($(memtotal) - MEM_AT_START))
    [ ${d#-} -gt 10000 ]
}

load_start() {
    MEM_AT_START=${MEM_AT_START:-$(memtotal)}
    start_load memcheck 64
}

load_stop() { stop_load; }

check() {
    until_ok at_start || { echo "MemTotal $(memtotal), at first $MEM_AT_START"; return 1; }
    grun-sync "$id.change"
    until_ok changed || { echo "MemTotal did not change"; return 1; }
    grun-sync "$id.back"
    until_ok at_start || { echo "MemTotal $(memtotal), at first $MEM_AT_START"; return 1; }
}
