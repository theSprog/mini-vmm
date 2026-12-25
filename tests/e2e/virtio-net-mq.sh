#!/usr/bin/env bash
# tests/e2e/virtio-net-mq.sh — 里程碑 virtio-net-mq 的验收
#
# 用法：
#   ./tests/e2e/virtio-net-mq.sh       全部
#   ./tests/e2e/virtio-net-mq.sh -a    只跑自动用例
#   ./tests/e2e/virtio-net-mq.sh -m    只看人工指引
#
# 队列编号、控制队列的位置、VQ_PAIRS_SET 的检查由单元测试 virtio_net_test
# 验证，多队列 TAP 的分流和挂摘由 netdev_test 在真实 TAP 上验证；这里验证
# 真实的 vmm 程序、真实的多队列 TAP 和真实的 Linux 驱动之间的配合。
#
# guest 用例不需要 root：每次启动都用 `unshare -rn` 把脚本自己再执行一次，
# 进入新的 user + net namespace，在里面建多队列 TAP（10.0.2.1）、起对端
# tests/net_peer.py，再启动 VMM（guest 是 10.0.2.15）。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
NET_PEER="$ROOT/tests/net_peer.py"

HOST_IP=10.0.2.1
GUEST_IP=10.0.2.15
GUEST_MAC=52:54:00:ab:cd:ef
PAIRS=4
BLOB_MIB=16
# host 发给 guest 的流的条数。tun 对没有流表记录的流按哈希选队列，64 条流
# 全部避开某一个队列的概率是 4 x (3/4)^64，可以忽略
HOST_FLOWS=64

# 每条流一个 socket（源端口不同），各发一个 UDP 包到 guest 上没人监听的端口
FLOWS_PY='import socket, sys
for i in range(int(sys.argv[2])):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.sendto(b"x" * 18, (sys.argv[1], 9))
    s.close()
print("FLOWS-SENT")'

# Linux 驱动协商到的 feature：virtio-net 套件里单队列网卡的那一组；多队列
# 再加 MQ（22）
NEGOTIATED_BITS="0 1 2 5 7 8 11 12 15 16 17 18 23 28 29 32"
NEGOTIATED_BITS_MQ="0 1 2 5 7 8 11 12 15 16 17 18 22 23 28 29 32"

# guest 里每个接收队列的中断总数（各 CPU 列相加），打印成
# "input.0:N input.1:N ..."。驱动重新绑定后设备名从 virtio0 变成 virtio1，
# 所以不认编号
IRQ_AWK='/virtio[0-9]+-input/ { s = 0; for (i = 2; i <= NF && $i ~ /^[0-9]+$/; i++) s += $i; n = $NF; sub(/.*-input/, "input", n); printf "%s:%d ", n, s } END { print "" }'
# 先在 guest 里定义成函数 irqs，后面的命令只写函数名
GUEST_IRQS_FN="irqs() { awk '$IRQ_AWK' /proc/interrupts; }"
GUEST_IRQS=irqs
GUEST_UP="ip link set eth0 up; ip addr add $GUEST_IP/24 dev eth0; for i in \$(seq 100); do [ \"\$(cat /sys/class/net/eth0/carrier 2>/dev/null)\" = 1 ] && break; sleep 0.1; done"
FEAT_AWK='{ s = substr($0, 1, 64); r = substr($0, 65); gsub(/0/, "", r); print "FEAT-" s (r == "" ? "" : "-EXTRA") }'
GUEST_FEAT="awk '$FEAT_AWK' /sys/class/net/eth0/device/features"
# host 侧：TAP 上挂着几个队列、摘下几个（iproute2 打印 tun 的
# IFLA_TUN_NUM_QUEUES / IFLA_TUN_NUM_DISABLED_QUEUES）
HOST_TAPQ="ip -d link show tap0 | grep -o 'numqueues [0-9]* numdisabled [0-9]*' | tr ' ' -"

# 绑在 CPU $1 上下载一次，前后各记一次各接收队列的中断数，标签是 $2
pinned_download() {
    echo "echo IRQ-$2-B \$($GUEST_IRQS); echo DOWN-$2-\$(taskset -c $1 wget -q -O - http://$HOST_IP:8080/blob | sha256sum | cut -c1-64); echo IRQ-$2-A \$($GUEST_IRQS)"
}

# ------------------------------------------------------------------
# 在新的 user + net namespace 里执行：建多队列 TAP、起对端、按场景启动 guest。
in_netns() {
    local scenario="$1" ready mq=multi_queue

    # 多队列属性在建接口时定下，打开时必须一致（tun_set_iff）
    [ "$scenario" = single ] && mq=
    ip link set lo up &&
    ip tuntap add dev tap0 mode tap $mq &&
    ip link set tap0 up &&
    ip addr add "$HOST_IP/24" dev tap0 || { echo "NETNS-SETUP-FAILED"; return 1; }

    coproc PEER { exec python3 -u "$NET_PEER" --addr "$HOST_IP" --blob-mib "$BLOB_MIB" --timeout 300; }
    if ! read -r -t 60 -u "${PEER[0]}" ready; then
        echo "PEER-NOT-READY"
        return 1
    fi
    echo "HOST $ready"

    "boot_$scenario"
    echo "GUEST-RC-$?"
    kill "$PEER_PID" 2>/dev/null
}

boot_mq() {
    local k steps=()

    for k in $(seq 0 $((PAIRS - 1))); do
        steps+=(--cmd "$(pinned_download "$k" "cpu$k")")
    done
    python3 "$GUEST_SHELL" --timeout 300 \
        --cmd "$GUEST_IRQS_FN" \
        --cmd "$GUEST_FEAT" \
        --cmd 'ethchan eth0' \
        --cmd "grep -ac virtio0-input /proc/interrupts | sed s/^/INPUT-VECTORS-/" \
        --cmd "$GUEST_UP" \
        --host "echo TAPQ-START-\$($HOST_TAPQ)" \
        "${steps[@]}" \
        --cmd "echo IRQ-flows-B \$($GUEST_IRQS)" \
        --host "python3 -I -c '$FLOWS_PY' $GUEST_IP $HOST_FLOWS && ping -c 1 -W 5 $GUEST_IP >/dev/null && echo MARK-flows" \
        --cmd "echo IRQ-flows-A \$($GUEST_IRQS)" \
        --cmd 'ethchan eth0 1' \
        --host "echo TAPQ-ONE-\$($HOST_TAPQ)" \
        --cmd "$(pinned_download 2 one)" \
        --cmd 'ethchan eth0 4' \
        --host "echo TAPQ-FOUR-\$($HOST_TAPQ)" \
        --cmd "$(pinned_download 3 four)" \
        --cmd 'D=$(basename $(readlink -f /sys/class/net/eth0/device/..)); echo $D > /sys/bus/pci/drivers/virtio-pci/unbind; echo UNBOUND-$D' \
        --host "echo TAPQ-UNBOUND-\$($HOST_TAPQ)" \
        --cmd 'echo $D > /sys/bus/pci/drivers/virtio-pci/bind; ethchan eth0' \
        --cmd "$GUEST_UP" \
        --host "echo TAPQ-REBOUND-\$($HOST_TAPQ)" \
        --cmd "$(pinned_download 1 rebound)" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --smp "$PAIRS" --mem 512M \
        --netdev "tap,id=n0,ifname=tap0,queues=$PAIRS" \
        --device "virtio-net-pci,netdev=n0,mac=$GUEST_MAC" \
        --initrd "$INITRD" "$VMLINUX"
}

boot_single() {
    python3 "$GUEST_SHELL" --timeout 120 \
        --cmd "$GUEST_FEAT" \
        --cmd 'ethchan eth0' \
        --cmd "$GUEST_UP" \
        --cmd "echo DOWN-single-\$(wget -q -O - http://$HOST_IP:8080/blob | sha256sum | cut -c1-64)" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --smp "$PAIRS" --mem 512M \
        --netdev "tap,id=n0,ifname=tap0,queues=1" \
        --device "virtio-net-pci,netdev=n0,mac=$GUEST_MAC" \
        --initrd "$INITRD" "$VMLINUX"
}

# ------------------------------------------------------------------
BOOT_OUT=""
BOOT_RC=0

netns_boot() {
    printf '   $ unshare -rn %s --in-netns %s\n' "$0" "$1"
    BOOT_OUT="$(unshare -rn bash "$0" --in-netns "$1" 2>&1 </dev/null)"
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

bits_string() {
    local s="" i

    for i in $(seq 0 63); do
        case " $1 " in
        *" $i "*) s+=1 ;;
        *)        s+=0 ;;
        esac
    done
    echo "$s"
}

# 标签 $1 那一次的前后两行里，接收队列 $2 的中断增量
irq_delta() {
    local b a

    b="$(printf '%s\n' "$BOOT_OUT" | grep -a "^IRQ-$1-B " | tail -n1 | grep -o "input\.$2:[0-9]*" | cut -d: -f2)"
    a="$(printf '%s\n' "$BOOT_OUT" | grep -a "^IRQ-$1-A " | tail -n1 | grep -o "input\.$2:[0-9]*" | cut -d: -f2)"
    [ -n "$b" ] && [ -n "$a" ] && echo $((a - b))
}

# 每个接收队列的增量，"0:N 1:N ..."，放进用例标题
irq_deltas() {
    local q s=""

    for q in $(seq 0 $((PAIRS - 1))); do
        s+="$q:$(irq_delta "$1" "$q") "
    done
    echo "${s% }"
}

# ------------------------------------------------------------------
auto_tests() {

head1 "命令行约束"

run_case "queues= 超出范围" \
    "$VMM" --mode linux --netdev tap,id=n0,ifname=t0,queues=17 --device virtio-net-pci,netdev=n0 \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "queues"
expect_not "KVM API"
end_case

run_case "--netdev help 列出 queues" "$VMM" --netdev help
expect_rc 0
expect_re '^  tap .*queues'
end_case

guest_tests
}

guest_tests() {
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

head1 "e1000 只有一对队列"
run_case "e1000 拒绝 queues>1 的 netdev" \
    "$VMM" --mode linux --mem 256M --netdev tap,id=n0,ifname=t0,queues=2 --device e1000,netdev=n0 \
    --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "the 82540EM has one"
end_case

head1 "queues=1：guest 看到的设备不变（unshare -rn，多队列 TAP 上只用一个队列）"
netns_boot single

check_case "单队列：不提供 MQ，协商结果和单队列网卡相同，驱动只看到一个通道"
expect_has "GUEST-RC-0"
expect_same "negotiated features" "$(field FEAT-)" "$(bits_string "$NEGOTIATED_BITS")"
expect_has "CHANNELS max=1 combined=1"
expect_same "sha256" "$(field DOWN-single-)" "$(field blob_sha256=)"
end_case

head1 "queues=$PAIRS，--smp $PAIRS（unshare -rn，TAP $HOST_IP <-> guest $GUEST_IP）"
netns_boot mq

check_case "驱动协商 MQ，用满 $PAIRS 对，每个接收队列一个 MSI-X 向量，TAP 挂着 $PAIRS 个队列"
expect_has "GUEST-RC-0"
expect_same "negotiated features" "$(field FEAT-)" "$(bits_string "$NEGOTIATED_BITS_MQ")"
expect_has "CHANNELS max=$PAIRS combined=$PAIRS"
expect_has "INPUT-VECTORS-$PAIRS"
expect_same "TAP queues" "$(field TAPQ-START-)" "numqueues-$PAIRS-numdisabled-0"
end_case

# 绑在 CPU k 上的 wget 从发送队列 k 发出请求（驱动按 CPU 设置 XPS），TAP
# 记下这条流来自队列 k，回包都进 TAP 队列 k，也就是接收队列 k。别的接收队列
# 只会收到零星的无关帧，所以队列 k 的中断增量必须超过其余队列之和
local k d other q
for k in $(seq 0 $((PAIRS - 1))); do
    check_case "绑在 CPU $k 的下载，回包进接收队列 $k（各队列中断增量 $(irq_deltas "cpu$k")）"
    expect_same "sha256" "$(field "DOWN-cpu$k-")" "$(field blob_sha256=)"
    d="$(irq_delta "cpu$k" "$k")"
    other=0
    for q in $(seq 0 $((PAIRS - 1))); do
        [ "$q" = "$k" ] || other=$((other + $(irq_delta "cpu$k" "$q" || echo 0)))
    done
    expect_test "want input.$k delta ${d:-?} > other queues' $other" "${d:-0}" -gt "$other"
    end_case
done

check_case "host 发来 $HOST_FLOWS 条流：每个接收队列都有中断（$(irq_deltas flows)）"
expect_line "MARK-flows"
for q in $(seq 0 $((PAIRS - 1))); do
    expect_test "want input.$q interrupts > 0" "$(irq_delta flows "$q")" -gt 0
done
end_case

# 只用一对时设备只往接收队列 0 放包（spec 规定 VQ_PAIRS_SET 生效之后不能往
# 别的接收队列放），其余接收队列的增量必须正好是 0
check_case "ethtool -L combined 1：TAP 摘下其余队列，下载只用接收队列 0（$(irq_deltas one)）"
expect_has "CHANNELS max=$PAIRS combined=1"
expect_same "TAP queues" "$(field TAPQ-ONE-)" "numqueues-1-numdisabled-$((PAIRS - 1))"
expect_same "sha256" "$(field DOWN-one-)" "$(field blob_sha256=)"
expect_test "want input.0 interrupts > 0" "$(irq_delta one 0)" -gt 0
for q in $(seq 1 $((PAIRS - 1))); do
    expect_same "input.$q delta" "$(irq_delta one "$q")" 0
done
end_case

check_case "ethtool -L combined $PAIRS：TAP 队列重新挂上，回包又进绑定 CPU 的队列（$(irq_deltas four)）"
expect_has "CHANNELS max=$PAIRS combined=$PAIRS"
expect_same "TAP queues" "$(field TAPQ-FOUR-)" "numqueues-$PAIRS-numdisabled-0"
expect_same "sha256" "$(field DOWN-four-)" "$(field blob_sha256=)"
expect_test "want input.3 delta > 0" "$(irq_delta four 3)" -gt 0
end_case

# 解绑时驱动复位设备（写 status 0），复位后只用第一对，TAP 跟着只挂第一个
# 队列；重新绑定后驱动再协商、再发 VQ_PAIRS_SET
check_case "驱动解绑（设备复位）后 TAP 只挂一个队列，重新绑定后回到 $PAIRS 对（$(irq_deltas rebound)）"
expect_has "UNBOUND-"
expect_same "TAP queues after unbind" "$(field TAPQ-UNBOUND-)" "numqueues-1-numdisabled-$((PAIRS - 1))"
expect_same "TAP queues after rebind" "$(field TAPQ-REBOUND-)" "numqueues-$PAIRS-numdisabled-0"
expect_same "sha256" "$(field DOWN-rebound-)" "$(field blob_sha256=)"
expect_test "want input.1 delta > 0" "$(irq_delta rebound 1)" -gt 0
expect_not "needs reset"
end_case

local tx_q
check_case "host 侧每个 TAP 队列都有收发（netdev 关闭时的分队列计数）"
for q in $(seq 0 $((PAIRS - 1))); do
    tx_q="$(printf '%s\n' "$BOOT_OUT" | grep -a "netdev n0: queue $q rx" | tail -n1 | sed 's/.*tx \([0-9]*\) frames/\1/')"
    expect_test "want tx frames on queue $q > 0" "${tx_q:-0}" -gt 0
    expect_re "netdev n0: queue $q rx [1-9][0-9]* frames"
done
end_case
}

manual_guide() {
guide "单队列与多队列的吞吐对比（Arch guest，iperf3 -P）" \
"python3 tests/net_iperf.py --help" \
"同一镜像分别用 queues=1 和 queues=N（--smp N），跑 iperf3 -P N 两个方向；
网卡没有写 iothreads= 时，各对队列都在同一个 I/O 线程上处理，多队列不会带来明显的吞吐提升"
}

main() {
    local mode="${1:-all}"

    case "$mode" in
    --in-netns) in_netns "$2"; return ;;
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
