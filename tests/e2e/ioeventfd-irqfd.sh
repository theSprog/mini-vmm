#!/usr/bin/env bash
# tests/e2e/ioeventfd-irqfd.sh — 里程碑 ioeventfd-irqfd 的验收
#
#   virtio-*-pci 的队列通知走 ioeventfd：guest 写 notify 地址由 KVM 直接唤醒
#   设备线程，不再以 MMIO exit 回到用户态
#   MSI-X 走 GSI 路由 + irqfd：设备线程写 eventfd，KVM 按路由注入；guest 改
#   向量的目标 CPU 时路由跟着更新
#   两条快路各有一个设备属性（ioeventfd=on|off、irqfd=on|off），关掉就是
#   对照组：同一个二进制、同一个 guest，只差这两个属性
#
# 用法：
#   ./tests/e2e/ioeventfd-irqfd.sh       全部
#   ./tests/e2e/ioeventfd-irqfd.sh -a    只跑自动用例
#   ./tests/e2e/ioeventfd-irqfd.sh -m    只看人工指引
#
# 判据的来源：
#   通知：virtio-blk 的每个请求都要 guest 写一次 notify（EVENT_IDX 打开时
#     设备处理期间的请求可以不写）。exit-stats 按设备记用户态 MMIO exit，
#     bar0 的写 exit 里除了初始化时写 common cfg 的那些，就是 notify。快路
#     打开时 notify 不进用户态，bar0 写 exit 远少于 guest 数到的完成中断；
#     关掉时 notify 每次都是一个 exit，写 exit 不少于完成中断。
#   中断：info pci 打印每个设备发出的 MSI-X 消息数，括号里是其中经 irqfd 的
#     那部分；info irqchip 打印 GSI 路由表的条目数和整表提交次数。
#   改路由：blk-mq 的队列向量是内核托管的（managed affinity），写
#     smp_affinity 会被拒绝，所以用 virtio-rng 的 input 向量。guest 改它的
#     目标 CPU 时会先屏蔽这一项、改地址再解除屏蔽，VMM 在解除屏蔽时把新消息
#     写进路由，于是提交次数加一、中断落到新 CPU 上。路由没跟上时 KVM 照旧
#     按旧地址注入，中断还在原来的 CPU 上。
#
# irqfd 摘挂时机和 GSI 表的内容由单元测试 pci_bus_test 验证，ioeventfd 的
# 注册地址和长度由 virtio_pci_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
VMLINUX="${VMLINUX:-}"
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
SOCK="$WORK/mon.sock"

check() {
    local what="$1"; shift
    if ! "$@"; then
        printf '   %sFAIL%s %s\n' "$C_RED" "$C_RST" "$what"
        CUR_BAD=1
    fi
}

boot_case() {
    CUR_NAME="$1"; shift
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 120 "$@" 2>&1 </dev/null)"
    CUR_RC=$?
}

# CUR_OUT 里第一行匹配 $1 的第 $2 个字段（awk 字段号）
field() {
    printf '%s\n' "$CUR_OUT" | tr -d '\r' | awk -v re="$1" -v c="$2" '$0 ~ re { print $c; exit }'
}

# CUR_OUT 里所有 "gsi routing: ... N commits" 行的 N，按出现顺序
commits() {
    printf '%s\n' "$CUR_OUT" | tr -d '\r' | sed -n 's/^  gsi routing: .*, \([0-9]*\) commits$/\1/p'
}

# exit-stats 报告里设备 $2 那一行的第 $3 列
stat_col() {
    awk -v n="$2" -v c="$3" '$1 == n { print $c; exit }' "$1"
}

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

run_case "ioeventfd 和 irqfd 只认 on 和 off" sh -c '
    "$1" --mode linux --device virtio-rng-pci,ioeventfd=maybe --initrd "$2" "$2"; echo "rc=$?"
    "$1" --mode linux --device virtio-rng-pci,irqfd=1 --initrd "$2" "$2"; echo "rc=$?"' _ "$VMM_BIN" "$ROOT/Makefile"
expect_has "property 'ioeventfd' must be 'on' or 'off', not 'maybe'"
expect_has "property 'irqfd' must be 'on' or 'off', not '1'"
check "both rejected with rc 1" test "$(printf '%s\n' "$CUR_OUT" | grep -c '^rc=1$')" -eq 2
end_case
}

# ------------------------------------------------------------------
# 一次启动：virtio-blk（virtio0）读写并数完成中断，virtio-rng（virtio1）的
# 向量改到 CPU1 再读随机数，前后各取一次 info irqchip
#   $1 irqchip 模式  $2 on|off（两个属性同时设）
fastpath_boot() {
local mode="$1" fp="$2" stats="$WORK/stats-$1-$2.txt" disk="$WORK/disk.img"
local props="ioeventfd=$fp,irqfd=$fp"

truncate -s 16M "$disk"
boot_case "[$mode] ioeventfd=$fp irqfd=$fp：virtio-blk 读写，virtio-rng 改目标 CPU" \
    --cmd "dd if=/dev/urandom of=/tmp/a bs=4k count=256 2>/dev/null; dd if=/tmp/a of=/dev/vda bs=4k oflag=direct 2>/dev/null; dd if=/dev/vda of=/tmp/b bs=4k count=256 iflag=direct 2>/dev/null; cmp /tmp/a /tmp/b && echo DATA-SAME" \
    --cmd "dd if=/dev/vda of=/dev/null bs=4k count=500 iflag=direct 2>/dev/null; echo BLK-IRQS \$(awk '/virtio0-req/ {s += \$2 + \$3} END {print s}' /proc/interrupts)" \
    --cmd "irq=\$(awk -F: '/virtio1-input/ {print \$1 + 0}' /proc/interrupts); echo RNG-BEFORE \$(awk '/virtio1-input/ {print \$2, \$3}' /proc/interrupts)" \
    --host "$CLIENT $SOCK 'info irqchip'" \
    --cmd "echo 2 > /proc/irq/\$irq/smp_affinity; dd if=/dev/hwrng of=/dev/null bs=64 count=200 2>/dev/null; echo RNG-AFTER \$(awk '/virtio1-input/ {print \$2, \$3}' /proc/interrupts)" \
    --host "$CLIENT $SOCK 'info irqchip' 'info pci'" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --smp 2 --mem 256M --kernel-irqchip "$mode" \
          --drive id=d0,file="$disk" --device virtio-blk-pci,drive=d0,num-queues=1,"$props" \
          --device virtio-rng-pci,"$props" \
          --monitor "$SOCK" --exit-stats "$stats" \
          --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "guest requested poweroff via ACPI S5"
expect_not "Kernel panic"
expect_line "DATA-SAME"

local blk_irqs bar0_w c0 c1 first last
blk_irqs="$(field '^BLK-IRQS ' 2)"
bar0_w="$(stat_col "$stats" virtio-blk-pci.bar0 4)"
c0=$(( $(field '^RNG-AFTER ' 2) - $(field '^RNG-BEFORE ' 2) ))
c1=$(( $(field '^RNG-AFTER ' 3) - $(field '^RNG-BEFORE ' 3) ))
first="$(commits | head -1)"
last="$(commits | tail -1)"
printf '   blk completions %s, bar0 write exits %s, gsi routing commits %s -> %s\n' \
    "${blk_irqs:-none}" "${bar0_w:-none}" "${first:-none}" "${last:-none}"
check "guest counted virtio-blk completions (got '${blk_irqs:-none}')" test "${blk_irqs:-0}" -ge 500
# 改目标 CPU 之后读 200 次。rng 核心层可能用上一次读剩下的数据，中断数
# 不一定正好 200，但几乎全部落在 CPU1
check "virtio-rng interrupts after re-targeting: CPU0 +$c0, CPU1 +$c1 (CPU1 should take nearly all)" \
    test "$c1" -ge 100 -a "$c0" -lt 10

if [ "$fp" = on ]; then
    expect_has "virtio-blk-pci: queue notifications via ioeventfd, MSI-X via irqfd"
    expect_has "virtio-rng-pci: queue notifications via ioeventfd, MSI-X via irqfd"
    check "bar0 write exits (${bar0_w:-none}) below a tenth of the completions (${blk_irqs:-none})" \
        test $(( ${bar0_w:-1000000} * 10 )) -lt "${blk_irqs:-0}"
    # 每条消息都经 irqfd：括号里的数等于总数
    expect_re '^  00:01\.0 virtio-blk-pci: MSI-X via irqfd, messages sent ([0-9]+) \(irqfd \1\), dropped 0'
    expect_re '^  00:02\.0 virtio-rng-pci: MSI-X via irqfd, messages sent ([1-9][0-9]*) \(irqfd \1\), dropped 0'
    expect_re '^  gsi routing: [0-9]+ base entries, 4 MSI routes \(GSI 24-\)'
    check "re-targeting the rng vector committed the routing table (${first:-none} -> ${last:-none})" \
        test "${last:-0}" -gt "${first:-0}"
else
    expect_has "virtio-blk-pci: queue notifications via MMIO exits, MSI-X via KVM_SIGNAL_MSI"
    # 次数不会正好相等：设备处理队列期间不要求通知，这时提交的请求没有 exit，但有中断。
    # host 越忙这样的请求越多。这里只要和快路差着量级
    check "bar0 write exits (${bar0_w:-none}) at least half of the completions (${blk_irqs:-none})" \
        test $(( ${bar0_w:-0} * 2 )) -ge "${blk_irqs:-1}"
    expect_re '^  00:01\.0 virtio-blk-pci: MSI-X via KVM_SIGNAL_MSI, messages sent [1-9][0-9]* \(irqfd 0\)'
    expect_re '^  gsi routing: [0-9]+ base entries, 0 MSI routes'
    # 没有 MSI 路由时改目标 CPU 不碰路由表
    check "routing table untouched without irqfd (${first:-none} -> ${last:-none})" \
        test "${last:-x}" = "${first:-y}"
fi
end_case
}

auto_tests() {
cmdline_tests

head1 "快路与对照组"
if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}

local mode fp
for mode in on split; do
    for fp in on off; do
        fastpath_boot "$mode" "$fp"
    done
done
}

manual_guide() {
guide "virtio-blk 和 virtio-net 打开、关闭快路的吞吐和 exit 对比" \
"python3 tests/blk_fio.py --devices virtio-blk-pci \\
    --dev-props ioeventfd=on,irqfd=on --dev-props ioeventfd=off,irqfd=off \\
    --dev-props ioeventfd=off,irqfd=on --dev-props ioeventfd=on,irqfd=off
python3 tests/net_iperf.py --devices virtio-net-pci \\
    --dev-props ioeventfd=on,irqfd=on --dev-props ioeventfd=off,irqfd=off \\
    --dev-props ioeventfd=off,irqfd=on --dev-props ioeventfd=on,irqfd=off" \
"ioeventfd=on 的行 dev_exits 接近 0；关掉 ioeventfd 时队列深度 1 每个请求一次 exit，深度大时 EVENT_IDX 省掉一部分，吞吐明显下降。
只关 irqfd 时 exit 次数不变，吞吐差别和反复跑同一组的波动同量级，要多跑几次再下结论"
}

main() {
    local mode="${1:-all}"

    case "$mode" in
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

main "${1:-all}"
