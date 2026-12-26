#!/usr/bin/env bash
# tests/e2e/net-stream.sh — --netdev stream 和 dgram：经 passt 上网，和另一台虚拟机（本 VMM 或 QEMU）直接相连，对方晚来、中途离开再回来
#
#   第一组：guest 的网线接到独立的进程 passt，passt 以普通进程的身份待在 tests/internet.sh 的 namespace
#   vmm 里，替 guest 访问外面。
#
#   第二组：三台虚拟机，MAIN 有四块网卡，每块直接连着另一台，各用一种方式，每条线一个网段：
#
#     MAIN eth0 10.1.0.1 ── stream，unix，MAIN 监听 ───── 10.1.0.2 PEER（virtio-net）
#     MAIN eth1 10.1.1.1 ── dgram，UDP ────────────────── 10.1.1.2 PEER（e1000）
#     MAIN eth2 10.1.2.1 ── stream，TCP，QEMU 监听 ────── 10.1.2.2 QEMU
#     MAIN eth3 10.1.3.1 ── dgram，unix ───────────────── 10.1.3.2 QEMU
#
# 用法：
#   ./tests/e2e/net-stream.sh       全部
#   ./tests/e2e/net-stream.sh -a    只跑自动用例
#   ./tests/e2e/net-stream.sh -m    只看人工指引
#
# 判据：传输的内容用 sha256 核对，guest 自己的错误计数为 0；QEMU 和 passt 是没有改过的程序，说明协议
# 的格式对。帧在每个位置被切断、流控、长度错误由单元测试 netdev_stream_test 验证。
#
# 需要非特权 user namespace；第一组还要 passt 和 dnsmasq，第二组还要 QEMU，缺了相关用例 SKIP。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$(dirname "${BASH_SOURCE[0]}")/../internet.sh"

HASH_PORT=7000
BYTES_PORT=7001
ECHO_PORT=7002
CONTROL_PORT=7003
BIG=$((20 << 20))
SMALL=$((4 << 20))
# 内核丢掉的坏包和坏段，每块网卡收到的坏帧
GUEST_ERRORS="echo ERRORS-\$(( \$(awk '/^Ip6InHdrErrors / { s += \$2 } /^Tcp:/ && \$2 ~ /^[0-9]/ { s += \$14 + \$16 } END { print s + 0 }' /proc/net/snmp6 /proc/net/snmp) + \$(cat /sys/class/net/eth*/statistics/rx_errors | awk '{ s += \$1 } END { print s }') ))"

# ------------------------------------------------------------------ 第一组：passt
# passt 自己退到一个没有特权的用户，放 socket 的目录要让它写得进去
start_passt() {
    ip netns exec vmm passt -f -q -s "$WORK/passt/sock" > "$WORK/passt.log" 2>&1 &
    echo $! > "$WORK/passt.pid"
}
export -f start_passt

stop_passt() {
    kill "$(cat "$WORK/passt.pid")"
}
export -f stop_passt

in_netns_passt() {
    export WORK
    # 没有默认路由时 passt 不提供 DHCP
    build_internet && ip -n vmm route add default via $R1 && start_dns $FAR $FAR &&
        start_peer far tcp_peer.py $FAR:$HASH_PORT=hash $FAR:$BYTES_PORT=bytes &&
        start_peer far udp_peer.py $FAR:$ECHO_PORT || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    mkdir -m 777 "$WORK/passt"
    # guest 不等它：网卡先有，passt 后来
    ( sleep 1; start_passt ) &
    python3 "$GUEST_SHELL" --timeout 60 \
        --cmd "echo MTU-\$(cat /sys/class/net/eth0/mtu); head -c $BIG /dev/urandom > /tmp/up; echo SUM-\$(sha256sum < /tmp/up)" \
        --cmd "cp /proc/net/pnp /etc/resolv.conf; nslookup far.test | grep -c 'Address.*$FAR\$'" \
        --cmd "echo UP; nc $FAR $HASH_PORT < /tmp/up" \
        --cmd "echo DOWN; echo $BIG | nc $FAR $BYTES_PORT | sha256sum" \
        --cmd "echo UDP; echo question | nc -u -w 2 $FAR $ECHO_PORT" \
        --host "bash -c stop_passt" \
        --cmd "echo ALONE-RC-\$(echo 1 | timeout 2 nc $FAR $BYTES_PORT > /dev/null; echo \$?)" \
        --host "bash -c start_passt" \
        --cmd "for i in \$(seq 100); do echo 1 | timeout 1 nc $FAR $BYTES_PORT > /dev/null && break; sleep 0.1; done; echo AGAIN; nc $FAR $HASH_PORT < /tmp/up" \
        --cmd "$GUEST_ERRORS" --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --device virtio-net-pci,netdev=n0 \
        --netdev "stream,id=n0,addr.type=unix,addr.path=$WORK/passt/sock,reconnect-ms=20" \
        --append ip=dhcp --initrd "$INITRD" "$VMLINUX"
}

# ------------------------------------------------------------------ 第二组：虚拟机之间
# 另外两台：每个端口一个会一直重来的服务，MAIN 说结束时关机
peer_steps() {
    local a="$1" b="$2"
    PEER_STEPS=(--cmd "ip link set lo up; ip link set eth0 up; ip link set eth1 up; ip addr add $a/24 dev eth0; ip addr add $b/24 dev eth1"
        --cmd "head -c $SMALL /dev/urandom > /tmp/file; ( while :; do nc -l -p $HASH_PORT -e /usr/bin/sha256sum; done & ); ( while :; do nc -l -p $BYTES_PORT -e /bin/cat /tmp/file; done & ); ( while :; do nc -l -p $ECHO_PORT -e /usr/bin/sha256sum /tmp/file; done & )"
        --cmd "nc -l -p $CONTROL_PORT -e /bin/true; $GUEST_ERRORS" --stop 'poweroff -f')
}

boot_peer() {
    local PEER_STEPS
    peer_steps 10.1.0.2 10.1.1.2
    python3 "$GUEST_SHELL" --timeout 60 "${PEER_STEPS[@]}" -- \
        "$VMM" --mode linux --mem 256M \
        --netdev "stream,id=n0,addr.type=unix,addr.path=$WORK/s0,reconnect-ms=20" --device virtio-net-pci,netdev=n0 \
        --netdev "dgram,id=n1,local.type=inet,local.host=127.0.0.1,local.port=5002,remote.type=inet,remote.host=127.0.0.1,remote.port=5001" \
        --device e1000,netdev=n1,mac=52:54:00:00:01:02 --initrd "$INITRD" "$VMLINUX"
}

boot_qemu() {
    local PEER_STEPS
    peer_steps 10.1.2.2 10.1.3.2
    python3 "$GUEST_SHELL" --timeout 60 "${PEER_STEPS[@]}" -- \
        qemu-system-x86_64 -accel kvm -machine q35 -cpu host -m 256M -nodefaults -no-user-config -display none \
        -serial stdio \
        -netdev stream,id=n0,server=on,addr.type=inet,addr.host=127.0.0.1,addr.port=5003 \
        -device virtio-net-pci,netdev=n0,mac=52:54:00:00:02:02 \
        -netdev "dgram,id=n1,local.type=unix,local.path=$WORK/d3b,remote.type=unix,remote.path=$WORK/d3a" \
        -device virtio-net-pci,netdev=n1,mac=52:54:00:00:03:02 \
        -append "console=ttyS0 reboot=k panic=-1" -initrd "$INITRD" -kernel "$BZIMAGE"
}

# 网卡的次序就是 --device 的次序
boot_main() {
    local i steps=()
    for i in 0 1 2 3; do
        steps+=(--cmd "ip link set eth$i up; ip addr add 10.1.$i.1/24 dev eth$i; for i in \$(seq 300); do nc -z 10.1.$i.2 $ECHO_PORT && break; sleep 0.1; done"
            --cmd "echo PING-$i; ping -c 20 -i 0.05 -s 1400 10.1.$i.2 | tail -n 2"
            --cmd "echo UP-$i; nc 10.1.$i.2 $HASH_PORT < /tmp/up"
            --cmd "echo DOWN-$i; nc 10.1.$i.2 $BYTES_PORT < /dev/null | sha256sum; nc 10.1.$i.2 $ECHO_PORT < /dev/null")
    done
    python3 "$GUEST_SHELL" --timeout 60 \
        --cmd "ip link set lo up; head -c $SMALL /dev/urandom > /tmp/up; echo SUM-\$(sha256sum < /tmp/up)" \
        "${steps[@]}" --cmd "$GUEST_ERRORS" \
        --cmd "for i in 0 2; do nc 10.1.\$i.2 $CONTROL_PORT < /dev/null; done" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 256M \
        --netdev "stream,id=n0,server=on,addr.type=unix,addr.path=$WORK/s0" --device virtio-net-pci,netdev=n0,mac=52:54:00:00:00:01 \
        --netdev "dgram,id=n1,local.type=inet,local.host=127.0.0.1,local.port=5001,remote.type=inet,remote.host=127.0.0.1,remote.port=5002" \
        --device virtio-net-pci,netdev=n1,mac=52:54:00:00:01:01 \
        --netdev "stream,id=n2,addr.type=inet,addr.host=127.0.0.1,addr.port=5003,reconnect-ms=20" --device virtio-net-pci,netdev=n2,mac=52:54:00:00:02:01 \
        --netdev "dgram,id=n3,local.type=unix,local.path=$WORK/d3a,remote.type=unix,remote.path=$WORK/d3b" \
        --device virtio-net-pci,netdev=n3,mac=52:54:00:00:03:01 --initrd "$INITRD" "$VMLINUX"
}

in_netns_vms() {
    ip link set lo up || return 1
    boot_peer > "$WORK/peer.out" 2>&1 &
    boot_qemu > "$WORK/qemu.out" 2>&1 &
    boot_main
    local rc=$?
    wait
    return $rc
}

# ------------------------------------------------------------------
sum_of() {
    printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^SUM-\([0-9a-f]*\) .*/\1/p'
}

passt_cases() {
check_case "guest 从 passt 得到地址和 65520 的 MTU，经它解析域名"
expect_rc 0
expect_line "MTU-65520"
expect_has "connected, to $WORK/passt/sock"
section "cp /proc/net/pnp"
expect_line "1"
end_case

check_case "经 passt 的 TCP 和 UDP：两个方向的内容都对，网卡没有丢帧"
section "echo UP;"
expect_line "$BIG $(sum_of)"
section "echo DOWN;"
expect_line "$(python3 "$TESTS_DIR/tcp_peer.py" --digest $BIG)  -"
section "echo UDP;"
expect_line "question"
CUR_OUT="$BOOT_OUT"
expect_line "ERRORS-0"
expect_re "netdev n0: rx .* 0 errors; tx .* 0 errors"
end_case

check_case "passt 中途退出时 guest 照常运行、连不出去，重新启动后网络恢复"
expect_has "disconnected from $WORK/passt/sock: it closed the connection"
expect_not "ALONE-RC-0"
section "for i in"
expect_line "$BIG $(sum_of)"
end_case
}

# link_case 用例名 网段编号：ping 一个不丢，两个方向的内容都对
link_case() {
    check_case "$1"
    expect_rc 0
    section "echo PING-$2"
    expect_has "20 packets transmitted, 20 packets received"
    section "echo UP-$2"
    expect_line "$(sum_of)  -"
    # 收到的和对方文件自己的 sha256 相同
    section "echo DOWN-$2"
    expect_same "contents" "$(printf '%s\n' "$CUR_OUT" | grep -aoE '^[0-9a-f]{64}' | uniq -c | awk '{ print $1 }')" 2
    end_case
}

vm_cases() {
link_case "stream，unix：和另一台 mini-vmm 直接相连，连接的一方可以先启动" 0
link_case "dgram，UDP：对方是一块 e1000" 1
link_case "stream，TCP：和 QEMU 直接相连" 2
link_case "dgram，unix：和 QEMU 直接相连" 3

check_case "三台虚拟机的内核都没有收到坏包，字节流上没有丢帧"
expect_line "ERRORS-0"
expect_re "netdev n0: rx .* 0 errors; tx .* 0 errors"
expect_re "netdev n2: rx .* 0 errors; tx .* 0 errors"
CUR_OUT="$(cat "$WORK/peer.out")"
expect_line "ERRORS-0"
expect_re "netdev n0: rx .* 0 errors; tx .* 0 errors"
CUR_OUT="$(cat "$WORK/qemu.out")"
expect_line "ERRORS-0"
end_case
}

# 两组同时跑
auto_tests() {
guest_ready || return
internet_ready net-stream || return
local passt=""
if command -v passt > /dev/null; then
    run_in_internet "$0" --in-netns "$WORK" passt > "$WORK/passt.out" &
    passt=$!
fi

head1 "虚拟机之间"
if command -v qemu-system-x86_64 > /dev/null; then
    BOOT_OUT="$(run_in_internet "$0" --in-netns "$WORK" vms)"
    BOOT_RC=$?
    vm_cases
else
    skip_case "虚拟机之间" "qemu-system-x86_64 is not installed"
fi

head1 "passt"
if [ -z "$passt" ]; then
    skip_case "passt" "passt is not installed"
    return
fi
wait "$passt"
BOOT_RC=$?
BOOT_OUT="$(cat "$WORK/passt.out")"
passt_cases
}

manual_guide() {
guide "和 QEMU、TAP、user 比较吞吐" \
"python3 $TESTS_DIR/net_compare.py --backends passt,qemu-passt,user,tap --offload on" \
"passt 两行的数字接近，说明瓶颈在 passt 和 socket，不在 VMM。机器上不能有别的负载，否则数字没有意义"
}

case "${1:-}" in
--in-netns) WORK="$2"; "in_netns_$3"; exit ;;
esac
WORK="$(mktemp -d "${TMPDIR:-/tmp}/net-stream.XXXXXX")"
chmod 711 "$WORK"
trap 'rm -rf "$WORK"' EXIT
suite_main "$@"
