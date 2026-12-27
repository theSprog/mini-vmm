#!/usr/bin/env bash
# tests/e2e/vhost-user-net.sh — --netdev vhost-user：收发队列交给 passt 和 DPDK testpmd，按对数启停，带着没分段的帧在虚拟机之间来往，对方被杀
#
#   第一组：对方是 passt（只有一对队列），它以普通进程的身份待在 tests/internet.sh 的 namespace vmm 里。
#   第二组：对方是 testpmd（net_vhost，两对队列），一个端口，收到的帧原样从同一对队列送回。
#   第三组：同样的 testpmd，两个端口各接一台虚拟机，从一个端口收到的从另一个端口发出。
#
# 用法：
#   ./tests/e2e/vhost-user-net.sh       全部
#   ./tests/e2e/vhost-user-net.sh -a    只跑自动用例
#   ./tests/e2e/vhost-user-net.sh -m    只看人工指引
#
# 判据：传输的内容用 sha256 核对；第二组的 ethloop 逐字节比对，每对队列各自的中断数说明帧走了哪一对。
# passt 和 testpmd 是没有改过的程序，说明协议的格式对。消息的内容、次序和出错的分支由单元测试
# vhost_user_net_test 验证。
#
# 第一组需要非特权 user namespace、passt 和 dnsmasq，后两组需要 dpdk-testpmd，缺了相关用例 SKIP。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$(dirname "${BASH_SOURCE[0]}")/../internet.sh"

HASH_PORT=7000
BYTES_PORT=7001
ECHO_PORT=7002
BIG=$((20 << 20))
LOOPS=200
MAC_A=52:54:00:00:00:01
MAC_B=52:54:00:00:00:02

# VMM 的 I/O 线程（名字是 io）主动睡下的次数，也就是被唤醒的次数
IO_WAKEUPS='i=$(grep -lx io /proc/$VMM_PID/task/*/comm); awk "/^voluntary/{print \"WAKEUPS-\" \$2}" ${i%comm}status'
STAT=/sys/class/net/eth0/statistics
# 每个接收队列的中断总数，"IRQ q0 q1"。驱动重新绑定后设备名会变，所以不认编号
GUEST_IRQS="irqs() { awk '/virtio[0-9]+-input/ { s = 0; for (i = 2; i <= NF && \$i ~ /^[0-9]+\$/; i++) s += \$i; r = r \" \" s } END { print \"IRQ\" r }' /proc/interrupts; }"
REBIND='D=$(basename $(readlink -f /sys/class/net/eth0/device/..)); cd /sys/bus/pci/drivers/virtio-pci; echo $D > unbind; echo $D > bind; cd'

# ------------------------------------------------------------------ 第一组：passt
# 不带 -f 的 passt 准备好 socket、写好 pid 文件才转入后台，命令返回就能连了
start_passt() {
    ip netns exec vmm passt -q --vhost-user -s "$WORK/passt/sock" -P "$WORK/passt/pid"
}

passt_guest() {
    python3 "$GUEST_SHELL" --timeout 60 "$@" -- \
        "$VMM" --mode linux --smp 2 --mem 512M --mem-backend memfd \
        --netdev "vhost-user,id=n0,path=$WORK/passt/sock,queues=${QUEUES:-1}" --device virtio-net-pci,netdev=n0 \
        --drive "id=d0,file=$WORK/disk" --device virtio-blk-pci,drive=d0 \
        --append ip=dhcp --initrd "$INITRD" "$VMLINUX"
}

in_netns_passt() {
    # 没有默认路由时 passt 不提供 DHCP
    build_internet && ip -n vmm route add default via $R1 && start_dns $FAR $FAR &&
        start_peer far tcp_peer.py $FAR:$HASH_PORT=hash $FAR:$BYTES_PORT=bytes &&
        start_peer far udp_peer.py $FAR:$ECHO_PORT && mkdir -m 777 "$WORK/passt" && start_passt || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    head -c $BIG /dev/urandom > "$WORK/disk"
    echo "DISK-$(sha256sum < "$WORK/disk")"
    passt_guest \
        --cmd "echo MTU-\$(cat /sys/class/net/eth0/mtu); head -c $BIG /dev/urandom > /tmp/up; echo SUM-\$(sha256sum < /tmp/up)" \
        --cmd "cp /proc/net/pnp /etc/resolv.conf; nslookup far.test | grep -c 'Address.*$FAR\$'" \
        --cmd "echo UP; nc $FAR $HASH_PORT < /tmp/up; cat $STAT/rx_packets | sed 's/^/FRAMES-/'" \
        --host "$IO_WAKEUPS" \
        --cmd "echo DOWN; echo $BIG | nc $FAR $BYTES_PORT | sha256sum; cat $STAT/rx_packets | sed 's/^/FRAMES-/'" \
        --host "$IO_WAKEUPS" \
        --cmd "echo UDP; echo question | nc -u -w 2 $FAR $ECHO_PORT" \
        --cmd "reboot -f" \
        --cmd "echo REBOOTED; echo $BIG | nc $FAR $BYTES_PORT | sha256sum" \
        --host "kill -9 \$(cat $WORK/passt/pid)" \
        --cmd "for i in \$(seq 100); do [ \$(cat /sys/class/net/eth0/carrier) = 0 ] && break; sleep 0.1; done; echo CARRIER-\$(cat /sys/class/net/eth0/carrier); sha256sum < /dev/vda" \
        --cmd "$REBIND; ip link set eth0 up; echo REBOUND-\$(cat /sys/class/net/eth0/carrier)" \
        --stop 'poweroff -f'
    local rc=$?
    # passt 只有一对队列
    start_passt
    QUEUES=2 passt_guest --stop 'poweroff -f' > "$WORK/pairs.out"
    echo "PAIRS-RC-$?" >> "$WORK/pairs.out"
    return $rc
}

# ------------------------------------------------------------------ testpmd
# start_testpmd 名字 socket...：每个 socket 一个端口。不用大页、不碰 PCI 设备时它不需要特权，但要在自己
# 的 network namespace 里，否则会去找 host 的网卡。标准输入的写端留在 fd 9，关上它就退出。
# legacy-ol-flags：收到的帧上“校验和没算、没分段”的标记照发送的用法记，转发出去时才不会丢
start_testpmd() {
    local name="$1" vdevs=() n=0 s; shift
    for s; do
        vdevs+=(--vdev "net_vhost$n,iface=$s,queues=2,tso=1,legacy-ol-flags=1")
        n=$((n + 1))
    done
    mkfifo "$WORK/$name.in"
    unshare -Unc dpdk-testpmd --no-huge -m 256 --no-pci -l 0-1 --file-prefix="$(basename "$WORK")-$name" \
        "${vdevs[@]}" -- -i --nb-cores=1 --rxq=2 --txq=2 --total-num-mbufs=4096 --auto-start \
        < "$WORK/$name.in" > "$WORK/$name.log" 2>&1 &
    TESTPMD=$!
    exec 9> "$WORK/$name.in"
    # 打出提示符时端口已经在监听。它没有别的办法告诉外面，循环的次数兜的是它起不来
    for _ in $(seq 200); do
        grep -q '^testpmd> ' "$WORK/$name.log" && return 0
        kill -0 "$TESTPMD" 2> /dev/null || break
        sleep 0.1
    done
    echo "TESTPMD-NOT-READY"
    tail -n 20 "$WORK/$name.log"
    return 1
}

stop_testpmd() {
    exec 9>&-
    wait "$TESTPMD"
}

# testpmd_guest 设备 socket MAC guest_shell.py 的步骤...
testpmd_guest() {
    local dev="$1" sock="$2" mac="$3"; shift 3
    python3 "$GUEST_SHELL" --timeout 60 "$@" --stop 'poweroff -f' -- \
        "$VMM" --mode linux --smp 2 --mem 256M --mem-backend memfd \
        --netdev "vhost-user,id=n0,path=$sock,queues=2" --device "$dev,netdev=n0,mac=$mac" \
        --initrd "$INITRD" "$VMLINUX" 2>&1 < /dev/null
}

# 在 CPU $1 上发 $LOOPS 帧并等它们回来，前后各记一次各接收队列的中断数，标签是 $2。每对队列归一个
# CPU，在哪个 CPU 上发就用哪一对
loop_step() {
    echo "echo LOOP-$2; irqs; taskset -c $1 ethloop eth0 $LOOPS; irqs"
}

run_loop() {
    start_testpmd loop "$WORK/loop.sock" || return
    BOOT_OUT="$(testpmd_guest virtio-net-pci "$WORK/loop.sock" $MAC_A \
        --cmd "$GUEST_IRQS; ip link set eth0 up; ethchan eth0" \
        --cmd "$(loop_step 0 cpu0)" --cmd "$(loop_step 1 cpu1)" \
        --cmd "ethchan eth0 1" --cmd "$(loop_step 1 one)" \
        --cmd "ethchan eth0 2" --cmd "$(loop_step 1 two)" \
        --cmd "$REBIND; ip link set eth0 up" --cmd "ethchan eth0; $(loop_step 1 rebound)")"
    BOOT_RC=$?
    MMIO_OUT="$(testpmd_guest virtio-net-mmio "$WORK/loop.sock" $MAC_A \
        --cmd "ip link set eth0 up" --cmd "ethloop eth0 $LOOPS")"
    MMIO_RC=$?
    stop_testpmd
}

run_vms() {
    start_testpmd vms "$WORK/a.sock" "$WORK/b.sock" || return
    testpmd_guest virtio-net-pci "$WORK/b.sock" $MAC_B \
        --cmd "ip link set eth0 up; ip addr add 10.1.0.2/24 dev eth0" \
        --cmd "echo SERVE; nc -l -p $HASH_PORT -e /usr/bin/sha256sum; echo FRAMES-\$(cat $STAT/rx_packets)" \
        --cmd "nc -l -p $BYTES_PORT -e /bin/true" > "$WORK/b.out" &
    local b=$!
    BOOT_OUT="$(testpmd_guest virtio-net-pci "$WORK/a.sock" $MAC_A \
        --cmd "ip link set eth0 up; ip addr add 10.1.0.1/24 dev eth0; head -c $BIG /dev/urandom > /tmp/up; echo SUM-\$(sha256sum < /tmp/up)" \
        --cmd "echo UP; for i in \$(seq 300); do nc 10.1.0.2 $HASH_PORT < /tmp/up && break; sleep 0.1; done" \
        --cmd "for i in \$(seq 300); do nc 10.1.0.2 $BYTES_PORT < /dev/null && break; sleep 0.1; done")"
    BOOT_RC=$?
    wait "$b"
    B_RC=$?
    stop_testpmd
}

# ------------------------------------------------------------------
# 输出里第 $2 个 "$1<数字>" 的数字
nth() {
    printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n "s/^$1\([0-9]*\)\$/\1/p" | sed -n "$2p"
}

sum_of() {
    printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n "s/^$1-\([0-9a-f]*\) .*/\1/p"
}

passt_cases() {
local frames wakeups bytes_sum
bytes_sum="$(python3 "$TESTS_DIR/tcp_peer.py" --digest $BIG)"

check_case "guest 从 passt 得到地址和 65520 的 MTU，经它解析域名"
expect_rc 0
expect_line "MTU-65520"
expect_has "1 queue pair handled by the vhost-user back end $WORK/passt/sock"
section "cp /proc/net/pnp"
expect_line "1"
end_case

check_case "经 passt 的 TCP 和 UDP：两个方向的内容都对"
section "echo UP;"
expect_line "$BIG $(sum_of SUM)"
section "echo DOWN;"
expect_line "$bytes_sum  -"
section "echo UDP;"
expect_line "question"
end_case

# I/O 线程只为串口的输入输出醒来，帧和中断都不经过它
frames="$(($(nth FRAMES- 2) - $(nth FRAMES- 1)))"
wakeups="$(($(nth WAKEUPS- 2) - $(nth WAKEUPS- 1)))"
check_case "收发不经过 VMM：下载收到 $frames 帧，I/O 线程醒来 $wakeups 次"
expect_test "want at least 100 frames" "$frames" -ge 100
expect_test "want fewer than a tenth of the frames, got $wakeups" $((wakeups * 10)) -lt "$frames"
end_case

check_case "guest 重启后从同一个 passt 再次得到地址，照常收发"
section "echo REBOOTED;"
expect_line "$bytes_sum  -"
end_case

check_case "passt 被杀：VMM 说清丢了谁，guest 看到网线断开，磁盘照常，驱动能重新绑定"
expect_re "lost the vhost-user back end $WORK/passt/sock \(pid [0-9]+\): it closed the connection"
expect_line "CARRIER-0"
expect_line "$(sum_of DISK)  -"
expect_line "REBOUND-0"
end_case

BOOT_OUT="$(cat "$WORK/pairs.out")"
check_case "queues= 多于 passt 提供的一对时拒绝启动"
CUR_OUT="$BOOT_OUT"
expect_line "PAIRS-RC-1"
expect_has "2 queue pairs requested, the vhost-user back end $WORK/passt/sock has 1"
end_case
}

# loop_case 用例名 标签 接收队列：帧全部回来，中断都在这个队列上
loop_case() {
    local q0 q1
    check_case "$1"
    expect_rc 0
    section "echo LOOP-$2"
    expect_line "ETHLOOP-ok-$LOOPS-bad-0-lost-0"
    # 内核自己偶尔发的帧（邻居发现）也会被送回来，走哪一对都有可能
    read -r q0 q1 <<< "$(printf '%s\n' "$CUR_OUT" | awk '/^IRQ / { a = $2 - x; b = $3 - y; x = $2; y = $3 } END { print a, b }')"
    if [ "$3" = 0 ]; then
        expect_test "want the interrupts on queue 0, got $q0 and $q1" "$q0" -gt $((q1 * 5))
    else
        expect_test "want the interrupts on queue 1, got $q0 and $q1" "$q1" -gt $((q0 * 5))
    fi
    end_case
}

testpmd_cases() {
head1 "testpmd，一个端口，帧原样送回"
run_loop
loop_case "两对队列：CPU 0 发的帧经第 0 对来回" cpu0 0
loop_case "两对队列：CPU 1 发的帧经第 1 对来回" cpu1 1
loop_case "只用一对时都走第 0 对" one 0
loop_case "再用两对时第 1 对重新工作" two 1
loop_case "驱动重新绑定后，两对照常" rebound 1
BOOT_OUT="$MMIO_OUT"
BOOT_RC=$MMIO_RC
# 只有一条中断线，看不出走哪一对
check_case "virtio-net-mmio，接在前一个 VMM 用过的端口上"
expect_rc 0
expect_line "ETHLOOP-ok-$LOOPS-bad-0-lost-0"
end_case

head1 "testpmd，两个端口，两台虚拟机"
run_vms
check_case "两台虚拟机经 testpmd 相连：内容对，一帧平均带着几个 MTU 的数据"
expect_rc 0
expect_same "exit status of the other VMM" "$B_RC" 0
BOOT_OUT="$BOOT_OUT"$'\n'"$(cat "$WORK/b.out")"
section "echo UP;"
expect_line "$(sum_of SUM)  -"
expect_test "want fewer than $((BIG / 1500 / 4)) frames" "$(nth FRAMES- 1)" -lt $((BIG / 1500 / 4))
end_case
}

refusals() {
head1 "命令行"
vu_case() {
    run_case "$1" "$VMM" --mode linux --mem 256M "${@:3}" --initrd "$INITRD" "$VMLINUX"
    expect_rc 1
    expect_has "$2"
    end_case
}
vu_case "内存不能共享时拒绝启动，说出要加的选项" "--mem-backend memfd" \
    --netdev vhost-user,id=n0,path=/nonexistent --device virtio-net-pci,netdev=n0
vu_case "对方没有在监听" "/nonexistent" --mem-backend memfd \
    --netdev vhost-user,id=n0,path=/nonexistent --device virtio-net-pci,netdev=n0
vu_case "e1000 没有可以交出去的队列" "needs a virtio NIC" --mem-backend memfd \
    --netdev vhost-user,id=n0,path=/nonexistent --device e1000,netdev=n0
}

# 前两组同时跑
auto_tests() {
guest_ready || return
refusals
local passt=""
if ! command -v passt > /dev/null; then
    skip_case "passt" "passt is not installed"
elif internet_ready passt; then
    run_in_internet "$0" --in-netns "$WORK" passt > "$WORK/passt.out" &
    passt=$!
fi
if ! command -v dpdk-testpmd > /dev/null; then
    skip_case "testpmd" "dpdk-testpmd is not installed"
elif ! unshare -Unc true 2> /dev/null; then
    skip_case "testpmd" "unprivileged user namespaces are disabled"
else
    testpmd_cases
fi
[ -n "$passt" ] || return
head1 "passt"
wait "$passt"
BOOT_RC=$?
BOOT_OUT="$(cat "$WORK/passt.out")"
passt_cases
}

manual_guide() {
guide "和 stream、vhost-net、QEMU 比较吞吐和 CPU" \
"python3 $TESTS_DIR/net_compare.py --backends passt-vu,passt,tap-vhost,qemu-passt-vu --offload on" \
"同一个 passt，vhost-user 比 stream 少一次复制和 VMM 的系统调用。机器上不能有别的负载，否则数字没有意义"
}

case "${1:-}" in
--in-netns) WORK="$2"; "in_netns_$3"; exit ;;
esac
WORK="$(mktemp -d "${TMPDIR:-/tmp}/vhost-user-net.XXXXXX")"
chmod 711 "$WORK"
trap 'exec 9>&-; rm -rf "$WORK"' EXIT
suite_main "$@"
