#!/usr/bin/env bash
# tests/e2e/vhost-net.sh — 里程碑 vhost-net 的验收
#
# 用法：
#   ./tests/e2e/vhost-net.sh       全部
#   ./tests/e2e/vhost-net.sh -a    只跑自动用例
#   ./tests/e2e/vhost-net.sh -m    只看人工指引
#
# 交给 vhost 的参数、停止和恢复的次序由单元测试 vhost_net_test 验证，TAP 的过滤
# 和排空由 netdev_test 在真实 TAP 上验证；这里验证真实的 vmm、vhost-net、多队列
# TAP 和 Linux 驱动之间的配合，并和 vhost=off 对照：guest 看到的设备相同，
# 而 VMM 的 I/O 线程不再为收发醒来。
#
# guest 用例不需要 root：每次启动都用 `unshare -rn` 把脚本自己再执行一次，
# 进入新的 user + net namespace，在里面建多队列 TAP（10.0.2.1）、起对端
# tests/net_peer.py，再启动 VMM（guest 是 10.0.2.15）。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
NET_PEER="$ROOT/tests/net_peer.py"
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"

HOST_IP=10.0.2.1
GUEST_IP=10.0.2.15
GUEST_MAC=52:54:00:ab:cd:ef
NEW_MAC=52:54:00:ab:cd:01
FOREIGN_MAC=52:54:00:99:99:99
PAIRS=4
BLOB_MIB=16
UPLOAD_MIB=8
FILTER_PKTS=200
HOST_FLOWS=64

# $2 个 UDP 包，每个一条流（源端口不同），发到 guest 上没人监听的端口
FLOWS_PY='import socket, sys
for i in range(int(sys.argv[2])):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.sendto(b"x" * 18, (sys.argv[1], 9))
    s.close()
print("FLOWS-SENT")'

# 每个接收队列的中断总数，打印成 "input.0:N input.1:N ..."。驱动重新绑定后
# 设备名会变，所以不认编号
IRQ_AWK='/virtio[0-9]+-input/ { s = 0; for (i = 2; i <= NF && $i ~ /^[0-9]+$/; i++) s += $i; n = $NF; sub(/.*-input/, "input", n); printf "%s:%d ", n, s } END { print "" }'
GUEST_IRQS_FN="irqs() { awk '$IRQ_AWK' /proc/interrupts; }"
FEAT_AWK='{ print "FEAT-" $0 }'
GUEST_FEAT="awk '$FEAT_AWK' /sys/class/net/eth0/device/features"
GUEST_UP="ip link set eth0 up; ip addr add $GUEST_IP/24 dev eth0; for i in \$(seq 100); do [ \"\$(cat /sys/class/net/eth0/carrier 2>/dev/null)\" = 1 ] && break; sleep 0.1; done"
GUEST_RXP='$(cat /sys/class/net/eth0/statistics/rx_packets)'
HOST_TAPQ="ip -d link show tap0 | grep -o 'numqueues [0-9]* numdisabled [0-9]*' | tr ' ' -"

# 线程主动睡下的次数，也就是被唤醒处理事件的次数：VMM 的 I/O 线程（名字是 io）
# 和所有 vhost 线程。vhost 线程名是 vhost-<打开 /dev/vhost-net 的线程号>，随内核
# 配置是 VMM 进程里的一个线程或者独立的内核线程，两处都找；线程号是最外层 pid
# namespace 里的，VMM 自己的线程里只认前缀
HOST_WORK='c=0; n=0; for f in $(grep -l "^vhost-" /proc/$VMM_PID/task/*/comm; grep -slx "vhost-$VMM_PID" /proc/[0-9]*/comm); do n=$((n + 1)); c=$((c + $(awk "/^voluntary/{print \$2}" ${f%comm}status))); done; i=$(grep -lx io /proc/$VMM_PID/task/*/comm); echo WAKEUPS-$T io:$(awk "/^voluntary/{print \$2}" ${i%comm}status) vhost:$c threads:$n'

download() { echo "echo DOWN-$1-\$(wget -q -O - http://$HOST_IP:8080/blob | sha256sum | cut -c1-64)"; }

# 绑在 CPU $1 上下载一次，前后各记一次各接收队列的中断数，标签是 $2
pinned_download() {
    echo "echo IRQ-$2-B \$(irqs); echo DOWN-$2-\$(taskset -c $1 wget -q -O - http://$HOST_IP:8080/blob | sha256sum | cut -c1-64); echo IRQ-$2-A \$(irqs)"
}

# 上传之后对端进程就退出，所以放在每个场景的最后
UPLOAD="dd if=/dev/urandom of=/tmp/up bs=1M count=$UPLOAD_MIB 2>/dev/null; echo UPSRC-\$(sha256sum /tmp/up | cut -c1-64); nc $HOST_IP 9000 < /tmp/up"

# 往 MAC $1 发 $FILTER_PKTS 个包，再用 MAC $2 ping 一次。帧在一条流里按顺序到达，
# ping 的应答回来时前面那些已经处理过了
filter_round() {
    echo "ip neigh replace $GUEST_IP lladdr $1 dev tap0 && python3 -I -c '$FLOWS_PY' $GUEST_IP $FILTER_PKTS && ip neigh replace $GUEST_IP lladdr $2 dev tap0 && ping -c 3 -W 2 $GUEST_IP | sed 's/^/$3 /'"
}

# ------------------------------------------------------------------
# 在新的 user + net namespace 里执行：建多队列 TAP、起对端、按场景启动 guest。
in_netns() {
    local ready up peer_out

    ip link set lo up &&
    ip tuntap add dev tap0 mode tap multi_queue &&
    ip link set tap0 up &&
    ip addr add "$HOST_IP/24" dev tap0 || { echo "NETNS-SETUP-FAILED"; return 1; }

    coproc PEER { exec python3 -u "$NET_PEER" --addr "$HOST_IP" --blob-mib "$BLOB_MIB" --timeout 300; }
    # coproc 一退出 bash 就清掉 PEER 数组，先把读端复制到自己的 fd 上
    exec {peer_out}<&"${PEER[0]}"
    if ! read -r -t 60 -u "$peer_out" ready; then
        echo "PEER-NOT-READY"
        return 1
    fi
    echo "HOST $ready"

    "boot_$1" "$2"
    echo "GUEST-RC-$?"
    if read -r -t 30 -u "$peer_out" up; then
        echo "HOST $up"
    else
        echo "PEER-NO-UPLOAD"
    fi
    kill "$PEER_PID" 2>/dev/null
}

# 用 vhost=$1 启动，其余参数是 guest_shell 的步骤和 "--" 之后追加的设备属性
run_guest() {
    local vhost="$1" dev="$2"

    shift 2
    python3 "$GUEST_SHELL" --timeout 300 --cmd "$GUEST_IRQS_FN" "$@" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --smp "$PAIRS" --mem 512M \
        --netdev "tap,id=n0,ifname=tap0,queues=$PAIRS,vhost=$vhost" \
        --device "$dev,netdev=n0,mac=$GUEST_MAC" --monitor "$SOCK" \
        --initrd "$INITRD" "$VMLINUX"
}

# 两种后端跑同一组步骤，结果互相对照
boot_compare() {
    run_guest "$1" virtio-net-pci \
        --cmd "$GUEST_FEAT" \
        --cmd 'ethchan eth0' \
        --cmd "$GUEST_UP" \
        --host "T=before; $HOST_WORK" \
        --cmd "$(download plain)" \
        --host "T=after; $HOST_WORK" \
        --host "$CLIENT $SOCK 'info pci'" \
        --cmd "$UPLOAD"
}

boot_control() {
    local k steps=()

    for k in $(seq 0 $((PAIRS - 1))); do
        steps+=(--cmd "$(pinned_download "$k" "cpu$k")")
    done
    run_guest on virtio-net-pci \
        --cmd "$GUEST_UP" \
        "${steps[@]}" \
        --cmd 'ethchan eth0 1' \
        --host "echo TAPQ-ONE-\$($HOST_TAPQ)" \
        --cmd "echo IRQ-one-B \$(irqs)" \
        --host "python3 -I -c '$FLOWS_PY' $GUEST_IP $HOST_FLOWS" \
        --cmd "$(download one); echo IRQ-one-A \$(irqs)" \
        --cmd 'ethchan eth0 4' \
        --host "echo TAPQ-FOUR-\$($HOST_TAPQ)" \
        --cmd "$(pinned_download 3 four)" \
        --cmd "B=$GUEST_RXP" \
        --host "$(filter_round "$FOREIGN_MAC" "$GUEST_MAC" OWNMAC)" \
        --cmd "echo FILTERED-\$(($GUEST_RXP - B)); ip link set eth0 promisc on; B=$GUEST_RXP" \
        --host "$(filter_round "$FOREIGN_MAC" "$GUEST_MAC" PROMISC)" \
        --cmd "echo PROMISC-\$(($GUEST_RXP - B)); ip link set eth0 promisc off" \
        --cmd "ip link set eth0 address $NEW_MAC && echo MACSET-\$(cat /sys/class/net/eth0/address)" \
        --host "$(filter_round "$FOREIGN_MAC" "$NEW_MAC" NEWMAC)" \
        --cmd 'ethfeat eth0 rx-gro-hw off' \
        --cmd "$(download nogro)" \
        --cmd "$UPLOAD"
}

# 复位时 host 一直在往 guest 发包：vhost 没停干净的话会往新内核的内存里写
boot_reset() {
    run_guest on virtio-net-pci \
        --cmd "$GUEST_UP" \
        --cmd "$(download first)" \
        --cmd 'D=$(basename $(readlink -f /sys/class/net/eth0/device/..)); echo $D > /sys/bus/pci/drivers/virtio-pci/unbind; echo UNBOUND-$D' \
        --host "echo TAPQ-UNBOUND-\$($HOST_TAPQ)" \
        --cmd 'echo $D > /sys/bus/pci/drivers/virtio-pci/bind; ethchan eth0' \
        --cmd "$GUEST_UP" \
        --cmd "$(download rebound)" \
        --host "ping -f -q -w 60 $GUEST_IP >/dev/null 2>&1 & echo PINGING" \
        --cmd 'reboot -f' \
        --cmd "$GUEST_UP" \
        --cmd "$(download rebooted)" \
        --cmd "$UPLOAD"
}

boot_noirqfd() {
    run_guest on virtio-net-pci,irqfd=off,ioeventfd=off \
        --cmd "$GUEST_UP" --cmd "$(download plain)" --host "$CLIENT $SOCK 'info pci'" \
        --cmd "$UPLOAD"
}

boot_mmio() {
    run_guest on virtio-net-mmio \
        --cmd "$GUEST_FEAT" --cmd "$GUEST_UP" --cmd "$(download plain)" --cmd "$UPLOAD"
}

# ------------------------------------------------------------------
BOOT_OUT=""
BOOT_RC=0

netns_boot() {
    printf '   $ unshare -rn %s --in-netns %s\n' "$0" "$*"
    BOOT_OUT="$(unshare -rn bash "$0" --in-netns "$1" "${2:-}" 2>&1 </dev/null)"
    BOOT_RC=$?
}

check_case() {
    CUR_NAME="$1"
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    CUR_OUT="$BOOT_OUT"
    CUR_RC=$BOOT_RC
}

# 从输出里取出 "<前缀><值>" 的值
field() {
    printf '%s\n' "$BOOT_OUT" | grep -ao -- "$1[0-9a-zA-Z-]*" | tail -n1 | cut -c$((${#1} + 1))-
}

expect_same() {
    if [ -z "$2" ] || [ "$2" != "$3" ]; then
        printf '   %sFAIL%s %s: "%s" != "%s"\n' "$C_RED" "$C_RST" "$1" "$2" "$3"
        CUR_BAD=1
    fi
}

expect_test() {
    local why="$1"

    shift
    if ! [ "$@" ] 2>/dev/null; then
        printf '   %sFAIL%s %s\n' "$C_RED" "$C_RST" "$why"
        CUR_BAD=1
    fi
}

# 标签 $1 前后两行里，接收队列 $2 的中断增量
irq_delta() {
    local b a

    b="$(printf '%s\n' "$BOOT_OUT" | grep -a "^IRQ-$1-B " | tail -n1 | grep -o "input\.$2:[0-9]*" | cut -d: -f2)"
    a="$(printf '%s\n' "$BOOT_OUT" | grep -a "^IRQ-$1-A " | tail -n1 | grep -o "input\.$2:[0-9]*" | cut -d: -f2)"
    [ -n "$b" ] && [ -n "$a" ] && echo $((a - b))
}

irq_deltas() {
    local q s=""

    for q in $(seq 0 $((PAIRS - 1))); do
        s+="$q:$(irq_delta "$1" "$q") "
    done
    echo "${s% }"
}

# WAKEUPS-<$1> 那一行里 $2 的值
wakeups() {
    printf '%s\n' "$BOOT_OUT" | grep -a "^WAKEUPS-$1 " | tail -n1 | grep -o "$2:[0-9]*" | cut -d: -f2
}

wakeup_delta() { echo $(($(wakeups after "$1") - $(wakeups before "$1"))); }

# info pci 里网卡最后一次报出的 MSI-X 消息数（VMM 自己发出的）
msix_sent() {
    printf '%s\n' "$BOOT_OUT" | tr -d '\r' |
        sed -n 's/^  [0-9a-f:.]* virtio-net-pci: MSI-X .*messages sent \([0-9]*\).*/\1/p' | tail -n1
}

expect_download() { expect_same "sha256 of download '$1'" "$(field "DOWN-$1-")" "$(field blob_sha256=)"; }

expect_upload() {
    expect_same "sha256 of the upload" "$(field UPSRC-)" "$(field "upload bytes=$((UPLOAD_MIB << 20)) sha256=")"
}

# ------------------------------------------------------------------
auto_tests() {

head1 "命令行约束"

run_case "--netdev help 列出 vhost" "$VMM" --netdev help
expect_rc 0
expect_has "vhost=on|off"
end_case

guest_tests
}

guest_tests() {
if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}

run_case "vhost=on 和 packed=on 不能一起用" \
    "$VMM" --mode linux --mem 256M --netdev tap,id=n0,ifname=t0,vhost=on \
    --device virtio-net-pci,netdev=n0,packed=on --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "only implements split virtqueues"
end_case

run_case "e1000 不能用 vhost=on 的 netdev" \
    "$VMM" --mode linux --mem 256M --netdev tap,id=n0,ifname=t0,vhost=on \
    --device e1000,netdev=n0 --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "vhost=on needs a virtio NIC"
end_case

if ! unshare -rn true 2>/dev/null; then
    skip_case "guest 网络用例" "unprivileged user namespaces are disabled (sysctl kernel.unprivileged_userns_clone / user.max_user_namespaces)"
    return
fi
if ! { : <>/dev/vhost-net; } 2>/dev/null; then
    skip_case "vhost-net 用例" "cannot open /dev/vhost-net: load the vhost_net module and give this user read-write access"
    return
fi

local q d other off_io on_io off_feat on_feat

head1 "同一组步骤，vhost=off 与 vhost=on（--smp $PAIRS，queues=$PAIRS）"
netns_boot compare off
check_case "vhost=off：收发由 I/O 线程处理，没有 vhost 线程"
off_io="$(wakeup_delta io)"
off_feat="$(field FEAT-)"
expect_has "GUEST-RC-0"
expect_download plain
expect_upload
expect_same "vhost threads" "$(wakeups after threads)" 0
end_case

netns_boot compare on
on_io="$(wakeup_delta io)"
on_feat="$(field FEAT-)"
check_case "vhost=on：guest 协商到的 feature 和通道数与 vhost=off 相同，两个方向的数据完整"
expect_has "GUEST-RC-0"
expect_same "negotiated features" "$on_feat" "$off_feat"
expect_has "CHANNELS max=$PAIRS combined=$PAIRS"
expect_download plain
expect_upload
end_case

# 下载 $BLOB_MIB MiB 期间 I/O 线程只为串口输入和 monitor 醒来，用户态后端则每批
# 帧、每次补 buffer 都要醒，相差两个数量级以上，这里只要求十倍
check_case "每对队列一个 vhost 线程；下载期间 I/O 线程醒来 $on_io 次（vhost=off 时 $off_io 次），vhost 线程醒来 $(wakeup_delta vhost) 次"
expect_same "vhost threads" "$(wakeups after threads)" "$PAIRS"
expect_test "want I/O thread wakeups $on_io * 10 < $off_io" $((${on_io:-0} * 10)) -lt "${off_io:-0}"
expect_test "want vhost wakeups > 0" "$(wakeup_delta vhost)" -gt 0
end_case

check_case "中断由 vhost 经 irqfd 直接进 KVM：VMM 自己发出的 MSI-X 消息数是 0"
expect_same "MSI-X messages sent by the VMM" "$(msix_sent)" 0
end_case

head1 "控制命令（控制队列仍在 VMM 里处理）"
netns_boot control
for q in $(seq 0 $((PAIRS - 1))); do
    check_case "绑在 CPU $q 的下载，回包进接收队列 $q（各队列中断增量 $(irq_deltas "cpu$q")）"
    expect_download "cpu$q"
    d="$(irq_delta "cpu$q" "$q")"
    other=0
    for k in $(seq 0 $((PAIRS - 1))); do
        [ "$k" = "$q" ] || other=$((other + $(irq_delta "cpu$q" "$k" || echo 0)))
    done
    expect_test "want input.$q delta ${d:-?} > other queues' $other" "${d:-0}" -gt "$other"
    end_case
done

# 命令归还之后设备不能再往多出来的接收队列放包，所以增量必须正好是 0
check_case "ethtool -L combined 1：host 发 $HOST_FLOWS 条流加一次下载，只有接收队列 0 有中断（$(irq_deltas one)）"
expect_has "GUEST-RC-0"
expect_has "FLOWS-SENT"
expect_same "TAP queues" "$(field TAPQ-ONE-)" "numqueues-1-numdisabled-$((PAIRS - 1))"
expect_download one
expect_test "want input.0 interrupts > 0" "$(irq_delta one 0)" -gt 0
for q in $(seq 1 $((PAIRS - 1))); do
    expect_same "input.$q delta" "$(irq_delta one "$q")" 0
done
end_case

check_case "ethtool -L combined $PAIRS：接收队列 3 又在接收（$(irq_deltas four)）"
expect_same "TAP queues" "$(field TAPQ-FOUR-)" "numqueues-$PAIRS-numdisabled-0"
expect_download four
expect_test "want input.3 delta > 0" "$(irq_delta four 3)" -gt 0
end_case

local filtered promisc
filtered="$(field FILTERED-)"
promisc="$(field PROMISC-)"
check_case "接收过滤：$FILTER_PKTS 个发往别人 MAC 的帧在 TAP 上被丢掉（guest 多收 $filtered 帧），promisc 之后全部收到（多收 $promisc 帧）"
expect_re "^OWNMAC 3 packets transmitted, 3 received"
expect_re "^PROMISC 3 packets transmitted, 3 received"
expect_test "want fewer than $((FILTER_PKTS / 2)) frames past the filter" "${filtered:-$FILTER_PKTS}" -lt $((FILTER_PKTS / 2))
expect_test "want at least $FILTER_PKTS frames in promisc mode" "${promisc:-0}" -ge "$FILTER_PKTS"
end_case

check_case "运行中改 MAC：host 按新 MAC $NEW_MAC 发的 ping 得到应答"
expect_has "MACSET-$NEW_MAC"
expect_re "^NEWMAC 3 packets transmitted, 3 received, 0% packet loss"
end_case

check_case "关掉 rx-gro-hw（GUEST_OFFLOADS_SET）之后下载和上传照样完整"
expect_has "rx-gro-hw: off"
expect_download nogro
expect_upload
end_case

head1 "复位"
netns_boot reset
check_case "驱动解绑后 TAP 只挂一个队列，重新绑定后照常收发"
expect_same "TAP queues after unbind" "$(field TAPQ-UNBOUND-)" "numqueues-1-numdisabled-$((PAIRS - 1))"
expect_has "CHANNELS max=$PAIRS combined=$PAIRS"
expect_download first
expect_download rebound
end_case

check_case "host 不停发包时 reboot -f，新内核照常启动和收发"
expect_has "GUEST-RC-0"
expect_has "PINGING"
expect_download rebooted
expect_upload
expect_not "needs reset"
end_case

head1 "中断和通知经过 VMM 的两种情形"
netns_boot noirqfd
check_case "irqfd=off,ioeventfd=off：中断由 I/O 线程中转（VMM 发出 $(msix_sent) 个 MSI-X 消息），数据完整"
expect_has "GUEST-RC-0"
expect_download plain
expect_upload
expect_test "want MSI-X messages > 0" "$(msix_sent)" -gt 0
end_case

netns_boot mmio
check_case "virtio-net-mmio：同一套 vhost 代码换 transport，feature 相同，数据完整"
expect_has "GUEST-RC-0"
expect_same "negotiated features" "$(field FEAT-)" "$off_feat"
expect_download plain
expect_upload
end_case
}

manual_guide() {
guide "用户态后端与 vhost-net 的吞吐对比（Arch guest，iperf3）" \
"python3 tests/net_iperf.py --devices virtio-net-pci --netdev-props vhost=off --netdev-props vhost=on" \
"同一镜像分别用两种后端跑 TCP 两个方向和 UDP 小包，每行给出吞吐和每单位流量的 exit 次数"
}

main() {
    local mode="${1:-all}"

    case "$mode" in
    --in-netns)
        SOCK="$(mktemp -d)/mon.sock"
        in_netns "$2" "${3:-}"
        rm -rf "$(dirname "$SOCK")"
        return ;;
    -m|--manual) manual_guide; return 0 ;;
    -a|--auto)   ;;
    all|"")      ;;
    *) echo "用法: $0 [-a 只跑自动 | -m 只看人工指引]"; return 2 ;;
    esac

    need_kvm
    need_build
    auto_tests

    local rc=0
    summary || rc=1

    if [ "$mode" != "-a" ] && [ "$mode" != "--auto" ]; then
        manual_guide
    fi
    return $rc
}

main "$@"
