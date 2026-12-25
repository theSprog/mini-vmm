# net.sh — 网卡。host 一侧是 TAP 和 10.77.0.1 上的 TCP 回显服务

OPS_KEEPING_LOAD="none suspend hibernate cpus channels updown settings"

iface() { basename "$(ls -d "$VDEV_DIR"/virtio*/net/* 2>/dev/null | head -n 1)" | grep .; }

link_up() {
    until_ok iface > /run/iface || return 1
    i=$(cat /run/iface)
    ip link set "$i" up && { ip addr add 10.77.0.2/24 dev "$i" 2>/dev/null; true; }
}

# 接收过滤由驱动的一个 work 经控制队列下发，和设备拆除并行
filter_changes() {
    trap 'exit 0' TERM
    while :; do
        for state in on off; do
            ip link set "$(iface)" promisc $state
            ip link set "$(iface)" allmulticast $state
        done 2>/dev/null
        sleep 0.01
    done
}

load_start() {
    link_up || return 1
    start_load echocheck load tcp 10.77.0.1 5000
    filter_changes &
    filter_pid=$!
}

load_stop() {
    kill "$filter_pid"
    # 重新出现的网卡没有地址，先配好，负载才能继续
    link_up
    stop_load
}

check() { link_up && echocheck verify tcp 10.77.0.1 5000; }

op_channels() {
    for n in 1 4 2 3 1 4; do
        ethchan "$(iface)" $n > /dev/null || return 1
    done
}

op_updown() {
    for n in 1 2 3 4 5; do
        ip link set "$(iface)" down && ip link set "$(iface)" up || return 1
    done
}

# MAC 经控制队列下发，和 filter_changes 抢同一个队列。最后改回来，对端记着原来的地址
op_settings() {
    i=$(iface)
    mac=$(cat "/sys/class/net/$i/address")
    for n in 1 2 3 4 5; do
        ip link set "$i" address 02:00:00:00:00:0$n && ip link set "$i" mtu $((1000 + n)) &&
            ip link set "$i" address "$mac" && ip link set "$i" mtu 1500 || return 1
    done
}
