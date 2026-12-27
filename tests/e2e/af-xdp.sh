#!/usr/bin/env bash
# tests/e2e/af-xdp.sh — --netdev af-xdp：没有特权的 VMM 在一个网卡队列上直接收发，和 host 协议栈通信，接口停用、恢复、删除
#
#   没有 XDP 网卡也能跑：用一对 veth 代替，VMM 占着 vx0，网线另一头 vx1 归 host 的协议栈。
#
#     guest eth0 ── VMM ── AF_XDP socket ── vx0 ═══ vx1 ── host 的 TCP/IP
#
# 用法：
#   ./tests/e2e/af-xdp.sh       全部
#   ./tests/e2e/af-xdp.sh -a    只跑自动用例
#   ./tests/e2e/af-xdp.sh -m    只看人工指引
#
# 判据：两个方向传输的内容用 sha256 核对，guest 内核自己的错误计数为 0；VMM 的权限从 /proc/PID/status
# 读，不看它自己怎么说。帧的边界、块的归属、满和空由单元测试 xsk_test 和 netdev_af_xdp_test 验证。
#
# 装载 XDP 程序要在最初的 user namespace 里有 CAP_BPF 和 CAP_NET_ADMIN，所以先经
# tools/setup_privileges.sh 装的 minivmm-xdp-load 装好，再进入 unshare -rn，在那里挂到 vx0 上。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

NET_PEER="$ROOT/tests/net_peer.py"
XDP_LOAD="$ROOT/build/xdp-load"
XDP_PRIVILEGED=/usr/local/libexec/minivmm-xdp-load

HOST_IP=10.0.2.1
GUEST_IP=10.0.2.15
BLOB_MIB=16
UPLOAD=$((16 << 20))

# veth 两头之间不补全校验和，XDP 看到的就是没算完的。这是 ethtool -K vx1 tx off
TX_CSUM_OFF='import array, fcntl, socket, struct, sys
value = array.array("I", [0x17, 0])         # ETHTOOL_STXCSUM
ifr = struct.pack("16sP", sys.argv[1].encode(), value.buffer_info()[0])
fcntl.ioctl(socket.socket(), 0x8946, ifr)   # SIOCETHTOOL'

# 内核丢掉的坏包、坏段，网卡收到的坏帧
GUEST_ERRORS="echo ERRORS-\$(( \$(awk '/^(Ip|Tcp|Udp|Icmp):/ { for (i = 2; i <= NF; i++) { if (\$2 !~ /^[0-9-]/) name[\$1, i] = \$i; else if (name[\$1, i] ~ /^(InHdrErrors|InErrs|InErrors|InCsumErrors)\$/) s += \$i } } END { print s + 0 }' /proc/net/snmp) + \$(cat /sys/class/net/eth0/statistics/rx_errors) ))"
DOWNLOAD="wget -q -T 10 -O - http://$HOST_IP:8080/blob | sha256sum | cut -c1-64"

# ------------------------------------------------------------------
in_netns() {
    local scenario="$1" mtu=1500 ready peer_out peer_pid

    [ "$scenario" = e1000 ] && mtu=3000
    ip link set lo up &&
    ip link add vx0 mtu $mtu type veth peer name vx1 mtu $mtu &&
    python3 -I -c "$TX_CSUM_OFF" vx1 &&
    ip addr add "$HOST_IP/24" dev vx1 &&
    ip link set vx1 up && ip link set vx0 up || { echo "NETNS-SETUP-FAILED"; return 1; }

    coproc PEER { exec python3 -u "$NET_PEER" --addr "$HOST_IP" --blob-mib "$BLOB_MIB" --timeout 100; }
    # 它退出时 bash 会收走 PEER 里的描述符，而最后一行要等到那之后才读
    exec {peer_out}<&"${PEER[0]}"
    peer_pid=$PEER_PID
    if ! read -r -t 60 -u "$peer_out" ready; then
        echo "PEER-NOT-READY"
        return 1
    fi
    echo "HOST $ready"
    "$XDP_LOAD" attach vx0 bash "$0" --boot "$scenario" $mtu
    echo "GUEST-RC-$?"
    read -r -t 10 -u "$peer_out" ready && echo "HOST $ready"
    kill "$peer_pid" 2>/dev/null
}

guest_up() {
    echo "ip link set eth0 mtu $1 up; ip addr add $GUEST_IP/24 dev eth0"
}

transfer() {
    STEPS+=(--cmd "echo DOWN-$1-\$($DOWNLOAD)")
}

# 上传结束之后 net_peer.py 就退出
upload_and_check() {
    STEPS+=(--cmd "head -c $UPLOAD /dev/urandom > /tmp/up; echo UP-\$(sha256sum < /tmp/up | cut -c1-64); nc $HOST_IP 9000 < /tmp/up"
            --cmd "$GUEST_ERRORS")
}

steps_virtio() {
    STEPS=(--cmd "echo OFFLOADS-\$(cut -c1,2,8-15 /sys/class/net/eth0/device/features)"
           --cmd "$(guest_up "$1")")
    transfer first
    STEPS+=(--host "ip link set vx0 down"
            --cmd "echo UNANSWERED-\$(ping -c 2 -W 1 $HOST_IP | grep -c '2 packets transmitted, 0 packets received')"
            --host "ip link set vx0 up")
    transfer again
    STEPS+=(--cmd 'D=$(basename $(readlink -f /sys/class/net/eth0/device/..)); echo $D > /sys/bus/pci/drivers/virtio-pci/unbind; echo $D > /sys/bus/pci/drivers/virtio-pci/bind'
            --cmd "$(guest_up "$1")")
    transfer rebound
    upload_and_check
    # 删掉之后继续发：每一帧都有去处，发送队列不会停住。停住的话，guest 最多数到队列长度那么多帧；队列里
    # 最后几帧驱动可能还没有来得及数
    STEPS+=(--host "ip link del vx0"
            --cmd "N=/sys/class/net/eth0/statistics/tx_packets; A=\$(cat \$N); ping -c 600 -i 0.001 -W 1 $HOST_IP > /dev/null; echo TAKEN-\$(( \$(cat \$N) - A >= 500 ))")
}

steps_e1000() {
    STEPS=(--cmd "$(guest_up "$1")" --cmd "echo PING; ping -c 5 -i 0.05 -s 2900 $HOST_IP | tail -n 2")
    transfer first
    upload_and_check
}

# VMM 用空的权限集合启动，--host 的命令还留着 namespace 里的权限
boot_scenario() {
    local dev=virtio-net-pci

    [ "$1" = e1000 ] && dev=e1000
    "steps_$1" "$2"
    python3 "$GUEST_SHELL" --timeout 90 --inherit-fds "${STEPS[@]}" --stop 'poweroff -f' -- \
        setpriv --bounding-set=-all --inh-caps=-all --ambient-caps=-all \
        bash -c 'echo VMM-$(grep CapPrm /proc/self/status); exec "$@"' vmm \
        "$VMM" --mode linux --smp 2 --mem 256M --netdev "af-xdp,id=n0,ifname=vx0,fds=$XSK_FDS" \
        --device "$dev,netdev=n0" --initrd "$INITRD" "$VMLINUX"
}

# ------------------------------------------------------------------
use() { BOOT_OUT="$(tr -d '\r' < "$WORK/$1")"; BOOT_RC=0; }

field() {
    printf '%s\n' "$BOOT_OUT" | grep -ao -- "$1[0-9a-f]*" | tail -n1 | cut -c$((${#1} + 1))-
}

expect_down() {
    expect_same "sha256 of download $1" "$(field "DOWN-$1-")" "$(field blob_sha256=)"
}

expect_upload() {
    expect_same "sha256 of the upload" "$(field "upload bytes=$UPLOAD sha256=")" "$(field UP-)"
    expect_line "ERRORS-0"
}

virtio_cases() {
use virtio
check_case "VMM 没有任何权限，经 virtio-net 两个方向的内容都对，guest 不用卸载"
expect_has "GUEST-RC-0"
expect_re 'VMM-CapPrm: 0000000000000000'
expect_has "AF_XDP on queue 0 of vx0"
expect_same "checksum and segmentation offloads" "$(field OFFLOADS-)" 0000000000
expect_down first
expect_upload
end_case

check_case "接口停用时帧被丢掉，恢复后接着用"
expect_has "the interface vx0 is down, frames are dropped until it is up"
expect_line "UNANSWERED-1"
expect_has "the interface vx0 is up"
expect_down again
end_case

check_case "解绑（设备复位）再绑定之后继续收发"
expect_down rebound
end_case

check_case "接口被删除：VMM 报告原因，guest 继续运行，发送不会卡住"
expect_has "the interface vx0 is gone, frames are dropped from now on"
expect_line "TAKEN-1"
expect_not "NETDEV WATCHDOG"
expect_not "refused"
end_case
}

e1000_cases() {
use e1000
check_case "同一个后端接 e1000，MTU 3000：一帧占一个 4096 字节的块，两个方向的内容都对"
expect_has "GUEST-RC-0"
expect_has "chunks of 4096 bytes"
expect_has "5 packets transmitted, 5 packets received"
expect_down first
expect_upload
end_case
}

auto_tests() {
local s

head1 "命令行"
run_case "fds= 不是 xdp-load 给的两个文件时说明从哪里来" \
    "$VMM" --mode linux --mem 256M --netdev af-xdp,id=n0,ifname=lo,fds=7 --device virtio-net-pci,netdev=n0 \
    --initrd "$INITRD" "${VMLINUX:-$ROOT/Makefile}"
expect_rc 1
expect_has "fds= needs two file numbers, SOCKET:MAP, from build/xdp-load"
end_case

guest_ready || return
if ! unshare -rn true 2>/dev/null; then
    skip_case "guest 用例" "unprivileged user namespaces are disabled"
    return
fi
if ! "$XDP_PRIVILEGED" prog true 2>/dev/null; then
    skip_case "guest 用例" "cannot load an XDP program: run tools/setup_privileges.sh as root once"
    return
fi

head1 "veth 的另一头是 host 的协议栈"
for s in virtio e1000; do
    "$XDP_PRIVILEGED" prog unshare -rn bash "$0" --in-netns "$s" > "$WORK/$s" 2>&1 < /dev/null &
done
wait
virtio_cases
e1000_cases
}

manual_guide() {
guide "和 TAP 比较吞吐、系统调用和复制的次数" \
"python3 $TESTS_DIR/net_compare.py --backends tap,af-xdp --offload off --mtu 1500" \
"机器上不能有别的负载，否则数字没有意义"
}

case "${1:-}" in
--in-netns) in_netns "$2"; exit ;;
--boot) boot_scenario "$2" "$3"; exit ;;
esac
WORK="$(mktemp -d "${TMPDIR:-/tmp}/af-xdp.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
suite_main "$@"
