#!/usr/bin/env bash
# tests/e2e/virtio-net-rss.sh — virtio-net 的 RSS 和哈希报告：Linux 驱动配置 key、间接表和字段，每条流进它该进的接收队列，guest 看到的哈希值正确
#
# 用法：
#   ./tests/e2e/virtio-net-rss.sh       全部
#   ./tests/e2e/virtio-net-rss.sh -a    只跑自动用例
#   ./tests/e2e/virtio-net-rss.sh -m    只看人工指引
#
# 判据：guest 里的 ethrss 打印驱动正在用的 key、间接表和字段，rxhash 打印每一帧实际的接收队列和
# 哈希值，tests/rss_expect.py 按 Toeplitz 的定义算出该有的结果，两者逐帧对照。
#
# 分流由挂在 TAP 上的 eBPF 程序做，装载它要 CAP_BPF，而且要在最初的 user namespace 里。所以先用
# tools/setup_privileges.sh 装的 minivmm-bpf 运行 build/rss-load，装好程序之后再由它进入 unshare -rn，
# VMM 经 rss-fds= 接过打开的程序和 map，自己没有任何权限。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

NET_PEER="$ROOT/tests/net_peer.py"
RSS_EXPECT="$ROOT/tests/rss_expect.py"
RSS_LOAD="$ROOT/build/rss-load"
BPF_RUN=(/usr/local/libexec/minivmm-bpf --inh-caps +bpf --ambient-caps +bpf)

HOST_IP=10.0.2.1
GUEST_IP=10.0.2.15
HOST_IP6=fd00::1
GUEST_IP6=fd00::2
GUEST_MAC=52:54:00:ab:cd:ef
PAIRS=4
BLOB_MIB=16
# 每种协议的流数。默认的间接表把四个队列均匀分给哈希值，全部流避开某个队列的概率是
# 4 x (3/4)^FRAMES，可以忽略
FLOWS=32
FRAMES=$((4 * FLOWS))

# TCP 和 UDP、IPv4 和 IPv6 各 FLOWS 条流，每条流一帧。guest 上没人监听这些端口，TCP 的 SYN 会立刻
# 得到 RST，不会重发
FLOWS_PY='import socket, sys
n = int(sys.argv[3])
for addr, fam in (sys.argv[1], socket.AF_INET), (sys.argv[2], socket.AF_INET6):
    for i in range(n):
        s = socket.socket(fam, socket.SOCK_DGRAM)
        s.sendto(b"x" * 100, (addr, 7000 + i))
        s = socket.socket(fam, socket.SOCK_STREAM)
        try:
            s.connect((addr, 7100 + i))
        except ConnectionRefusedError:
            pass
print("FLOWS-SENT")'

# IPv6 地址不等重复地址检测，这个网段上只有 host 和 guest
GUEST_UP="echo 0 > /proc/sys/net/ipv6/conf/eth0/accept_dad; ip link set eth0 up; ip addr add $GUEST_IP/24 dev eth0; ip addr add $GUEST_IP6/64 dev eth0; for i in \$(seq 100); do [ \"\$(cat /sys/class/net/eth0/carrier 2>/dev/null)\" = 1 ] && break; sleep 0.1; done"
FEATS="echo FEAT-\$(cut -c23,58,61 /sys/class/net/eth0/device/features)"
HOST_TAPQ="ip -d link show tap0 | grep -o 'numqueues [0-9]* numdisabled [0-9]*' | tr ' ' -"
DOWNLOAD="wget -q -O - http://$HOST_IP:8080/blob | sha256sum | cut -c1-64"

# 一轮：记下配置，开始收，host 发一遍所有的流，打印收到的每一帧。结果放进 STEPS
add_round() {
    STEPS+=(--cmd "ethrss eth0; echo ROUND $1; rm -f /tmp/h"
            --cmd "( (rxhash eth0 $FRAMES; echo RXHASH-END) > /tmp/h & ); while ! grep -qs READY /tmp/h; do sleep 0.1; done"
            --host "python3 -I -c '$FLOWS_PY' $GUEST_IP $GUEST_IP6 $FLOWS"
            --cmd "while ! grep -q RXHASH-END /tmp/h; do sleep 0.1; done; cat /tmp/h")
}

# ------------------------------------------------------------------
in_netns() {
    local scenario="$1" ready mq=multi_queue

    [ "$scenario" = hash ] && mq=
    ip link set lo up &&
    ip tuntap add dev tap0 mode tap $mq &&
    ip addr add "$HOST_IP/24" dev tap0 &&
    ip addr add "$HOST_IP6/64" dev tap0 nodad &&
    ip link set tap0 up || { echo "NETNS-SETUP-FAILED"; return 1; }

    coproc PEER { exec python3 -u "$NET_PEER" --addr "$HOST_IP" --blob-mib "$BLOB_MIB" --timeout 300; }
    if ! read -r -t 60 -u "${PEER[0]}" ready; then
        echo "PEER-NOT-READY"
        return 1
    fi
    echo "HOST $ready"
    STEPS=(--cmd "$FEATS" --cmd "$GUEST_UP" --cmd 'ethfeat eth0 rx-hashing on')
    "boot_$scenario"
    echo "GUEST-RC-$?"
    kill "$PEER_PID" 2>/dev/null
}

# $1 是 netdev 的其余属性，$2 是网卡的其余属性
run_guest() {
    python3 "$GUEST_SHELL" --timeout 200 --inherit-fds "${STEPS[@]}" --stop 'poweroff -f' -- \
        "$VMM" --mode linux --smp "$PAIRS" --mem 256M \
        --netdev "tap,id=n0,ifname=tap0$1" \
        --device "virtio-net-pci,netdev=n0,mac=$GUEST_MAC$2" \
        --initrd "$INITRD" "$VMLINUX"
}

boot_rss() {
    add_round default
    STEPS+=(--host "echo TAPQ-DEFAULT-\$($HOST_TAPQ)"
            --cmd "echo DOWN-default-\$($DOWNLOAD)"
            --cmd 'ethrss eth0 table 3,1,1')
    add_round table
    STEPS+=(--cmd "ethrss eth0 key $(printf '%02x' {1..40})"
            --cmd 'ethrss eth0 fields udp4 sd; ethrss eth0 fields tcp6 sd')
    add_round fields
    STEPS+=(--cmd 'ethrss eth0 table 1')
    add_round one
    STEPS+=(--host "echo TAPQ-ONE-\$($HOST_TAPQ)"
            --cmd 'D=$(basename $(readlink -f /sys/class/net/eth0/device/..)); echo $D > /sys/bus/pci/drivers/virtio-pci/unbind; echo UNBOUND-$D'
            --host "echo TAPQ-UNBOUND-\$($HOST_TAPQ)"
            --cmd 'echo $D > /sys/bus/pci/drivers/virtio-pci/bind; ethfeat eth0 rx-hashing on'
            --cmd "$GUEST_UP")
    add_round rebound
    run_guest ",queues=$PAIRS,rss-fds=$RSS_FDS" ,rss=on,hash=on
}

boot_hash() {
    add_round hash
    STEPS+=(--cmd "echo DOWN-hash-\$($DOWNLOAD)")
    run_guest "" ,hash=on,packed=on
}

boot_vhost() {
    add_round vhost
    STEPS+=(--cmd "echo DOWN-vhost-\$($DOWNLOAD)")
    run_guest ",queues=$PAIRS,vhost=on,rss-fds=$RSS_FDS" ,rss=on
}

# ------------------------------------------------------------------
OUT_DIR="$ROOT/build/tests/virtio-net-rss.$$"

# 启动场景 $1，输出和对照结果写进 OUT_DIR
start_guest() {
    local wrap=()

    [ "$1" = hash ] || wrap=("${BPF_RUN[@]}" "$RSS_LOAD")
    "${wrap[@]}" unshare -rn bash "$0" --in-netns "$1" > "$OUT_DIR/$1" 2>&1 </dev/null
    python3 "$RSS_EXPECT" < "$OUT_DIR/$1" >> "$OUT_DIR/$1"
}

use() { BOOT_OUT="$(cat "$OUT_DIR/$1")"; BOOT_RC=0; }

field() {
    printf '%s\n' "$BOOT_OUT" | grep -ao -- "$1[0-9a-zA-Z-]*" | tail -n1 | cut -c$((${#1} + 1))-
}

# 第 $1 轮 rss_expect.py 的结果里的 $2
got() {
    printf '%s\n' "$BOOT_OUT" | sed -n "s/^EXPECT $1 .*$2=\([0-9,]*\).*/\1/p"
}

expect_round() {
    expect_same "frames of round $1" "$(got "$1" frames)" "$FRAMES"
    expect_same "frames of round $1 on the right queue" "$(got "$1" queue-ok)" "$FRAMES"
    expect_same "queues of round $1" "$(got "$1" queues)" "$2"
}

# ------------------------------------------------------------------
auto_tests() {

head1 "命令行约束"

run_case "--device help 列出 rss 和 hash" "$VMM" --device help
expect_rc 0
expect_re 'virtio-net-pci .*rss=on.*hash=on'
end_case

run_case "rss=on 需要多个队列" \
    "$VMM" --mode linux --mem 256M --netdev tap,id=n0,ifname=t0 --device virtio-net-pci,netdev=n0,rss=on \
    --initrd "$INITRD" "${VMLINUX:-$ROOT/Makefile}"
expect_rc 1
end_case

run_case "入库的 eBPF 指令是由现在的源码编出来的" "$ROOT/tools/bpf/build.sh" --check
expect_rc 0
end_case

guest_tests
}

guest_tests() {
local s pids=()

if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
if ! unshare -rn true 2>/dev/null; then
    skip_case "guest 网络用例" "unprivileged user namespaces are disabled (sysctl kernel.unprivileged_userns_clone / user.max_user_namespaces)"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}

local bpf=yes
"${BPF_RUN[@]}" "$RSS_LOAD" true 2>/dev/null || bpf=

mkdir -p "$OUT_DIR"
trap 'rm -rf "$OUT_DIR"' EXIT
printf '   $ unshare -rn %s --in-netns hash|rss|vhost\n' "$0"
for s in hash ${bpf:+rss vhost}; do
    start_guest "$s" &
    pids+=($!)
done
wait "${pids[@]}"

head1 "只有哈希报告：hash=on,packed=on，一个队列"
use hash
check_case "驱动协商 HASH_REPORT，四种协议的每一帧都带着按驱动的 key 算出的哈希"
expect_has "GUEST-RC-0"
expect_same "MQ, HASH_REPORT, RSS bits" "$(field FEAT-)" 010
expect_same "frames" "$(got hash frames)" "$FRAMES"
expect_same "frames with the right hash" "$(got hash hash-ok)" "$FRAMES"
end_case

check_case "网络头是 20 字节，下载的数据完整"
expect_same "sha256" "$(field DOWN-hash-)" "$(field blob_sha256=)"
end_case

if [ -z "$bpf" ]; then
    skip_case "RSS 用例" "cannot load an eBPF program: run tools/setup_privileges.sh as root once"
    return
fi

head1 "RSS：rss=on,hash=on，queues=$PAIRS，--smp $PAIRS"
use rss
check_case "驱动协商 RSS，默认的间接表把流分到所有队列，每一帧的队列和哈希都对"
expect_has "GUEST-RC-0"
expect_same "MQ, HASH_REPORT, RSS bits" "$(field FEAT-)" 111
expect_round default 0,1,2,3
expect_same "frames with the right hash" "$(got default hash-ok)" "$FRAMES"
expect_same "TAP queues" "$(field TAPQ-DEFAULT-)" "numqueues-$PAIRS-numdisabled-0"
expect_same "sha256" "$(field DOWN-default-)" "$(field blob_sha256=)"
end_case

check_case "ethtool -X 换间接表：流只进表里的队列 1 和 3"
expect_round table 1,3
end_case

# 只按地址算的哈希 guest 看不到：内核只留用带端口的（l4_hash），其余的自己重算。这两种协议的一半帧
# 由队列来证明设备算对了
check_case "换 key，UDP/IPv4 和 TCP/IPv6 只按地址算：队列和哈希跟着变"
expect_has "RSS-FIELDS tcp4=sdfn udp4=sd tcp6=sd udp6=sdfn"
expect_round fields 1,3
expect_same "frames with the right hash" "$(got fields hash-ok)" $((FRAMES / 2))
end_case

check_case "间接表只有队列 1：所有帧都进队列 1，TAP 只挂前两个队列"
expect_round one 1
expect_same "TAP queues" "$(field TAPQ-ONE-)" "numqueues-2-numdisabled-$((PAIRS - 2))"
end_case

check_case "解绑（设备复位）后只剩一个队列，重新绑定后驱动从默认的间接表开始"
expect_same "TAP queues after unbind" "$(field TAPQ-UNBOUND-)" "numqueues-1-numdisabled-$((PAIRS - 1))"
expect_round rebound 0,1,2,3
expect_same "frames with the right hash" "$(got rebound hash-ok)" "$FRAMES"
expect_not "needs reset"
end_case

head1 "RSS 加 vhost-net：rss=on，vhost=on"
if ! { : <>/dev/vhost-net; } 2>/dev/null; then
    skip_case "vhost-net 用例" "cannot open /dev/vhost-net: load the vhost_net module and give this user read-write access"
    return
fi
use vhost
check_case "收发不经过 VMM，分流照样按驱动的间接表"
expect_has "GUEST-RC-0"
expect_same "MQ, HASH_REPORT, RSS bits" "$(field FEAT-)" 101
expect_round vhost 0,1,2,3
expect_same "sha256" "$(field DOWN-vhost-)" "$(field blob_sha256=)"
end_case
}

manual_guide() {
guide "看内核里的程序和规则" \
"bpftool prog show; bpftool map dump id ID（以 root 运行）" \
"一个 socket_filter 程序 rss_steer；map 的第 0 项指出哪一半规则在用，guest 里执行
ethrss eth0 table 0,1 之后它切换到另一半"
}

case "${1:-}" in
--in-netns) in_netns "$2"; exit ;;
esac
suite_main "$@"
