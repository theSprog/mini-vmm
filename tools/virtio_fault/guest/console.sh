# console.sh — virtio console 设备上的一个端口。host 一侧把收到的字节原样发回

# 驱动挂起时扔掉在路上的数据，端口不会告诉读写的程序
OPS_KEEPING_LOAD="none cpus"

port_node() {
    # 另一个端口是 hvc
    p=$(grep -lx echo "$VDEV_DIR"/virtio*/virtio-ports/*/name 2>/dev/null | xargs -r dirname)
    p=${p##*/}
    [ -n "$p" ] && [ -c "/dev/$p" ] && echo "/dev/$p"
}

load_start() { until_ok port_node > /run/port && start_load echocheck load port "$(cat /run/port)"; }

load_stop() { stop_load; }

check() { until_ok port_node > /run/port && echocheck verify port "$(cat /run/port)"; }

# host 在负载进行中拿走端口，再加回来
op_port_replug() {
    for n in 1 2 3 4 5; do
        progress "unplug $n"
        grun-sync "$id.unplug"
        wait_load
        [ $? = 1 ] && return 1
        grun-sync "$id.plug"
        load_start || return 1
    done
}
