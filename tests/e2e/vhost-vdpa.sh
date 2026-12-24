#!/usr/bin/env bash
# tests/e2e/vhost-vdpa.sh — 里程碑 vhost-vdpa 的验收
#
#   virtio-net-pci / virtio-blk-pci 加 vdpa=/dev/vhost-vdpa-N 时，设备的
#   feature、配置空间和数据路径都来自 vDPA 设备：guest 的驱动和它直接对话，
#   kick 经 ioeventfd、中断经 irqfd 由内核接力，数据路径上没有用户态 exit；
#   guest 复位（reboot）之后重新协商，设备照常工作
#
# 用法：
#   ./tests/e2e/vhost-vdpa.sh       全部
#   ./tests/e2e/vhost-vdpa.sh -a    只跑自动用例
#   ./tests/e2e/vhost-vdpa.sh -m    只看人工指引
#
# 设备是内核的 vDPA 模拟器（vdpa_sim）：网卡把发出的帧原样送回，磁盘是一块
# 内存盘。它们要 root 创建、重启后消失，由 tools/setup_vdpa.sh 建好并交给
# 普通用户；不在或打不开时 guest 用例 SKIP 并给出这条命令。
#
# 判据的来源：
#   数据：磁盘写随机数据、direct I/O 读回比对，重启后再读一遍（内存盘的内容
#     不随设备复位消失）；网卡用 tools/guest/ethloop 发帧、收回逐字节比对。
#   MAC 和容量：guest 看到的与 vdpa 工具从内核读到的设备配置一致。
#   绕过用户态：info pci 的 MSI-X 消息数只数 VMM 自己发的。中断由内核经
#     irqfd 直接注入时它保持 0，而 guest 数到的完成中断有成百上千；irqfd=off
#     时中断改由 I/O 线程中转，消息数随之增长，是对照组。kick 同理看
#     exit-stats 里 bar0 的写 exit：只有初始化时写 common cfg 的那些，远少于
#     完成中断。
#
# 控制路径的次序（队列在 DRIVER_OK 之前交给设备、复位时转发、call eventfd
# 跟着 MSI-X 屏蔽切换）由单元测试 vdpa_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
VMLINUX="${VMLINUX:-}"
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"
SETUP_HINT="run 'sudo tools/setup_vdpa.sh' (devices vanish on reboot)"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
SOCK="$WORK/mon.sock"

# 磁盘用例写读的数据量，4 KiB 一次 direct I/O，每次一个完成中断
BLK_BLOCKS=2048
LOOP_FRAMES=2000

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
    rm -f "$SOCK"
    CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 180 "$@" 2>&1 </dev/null)"
    CUR_RC=$?
}

# CUR_OUT 里所有匹配 $1 的行的第 $2 个字段，按出现顺序
fields() {
    printf '%s\n' "$CUR_OUT" | tr -d '\r' | awk -v re="$1" -v c="$2" '$0 ~ re { print $c }'
}

# info pci 里设备 $1 最后一次报出的 MSI-X 消息数（VMM 自己发出的）
msix_sent() {
    printf '%s\n' "$CUR_OUT" | tr -d '\r' |
        sed -n "s/^  [0-9a-f:.]* $1: MSI-X .*messages sent \([0-9]*\).*/\1/p" | tail -1
}

# exit-stats 报告里设备 $2 那一行的第 $3 列
stat_col() {
    awk -v n="$2" -v c="$3" '$1 == n { print $c; exit }' "$1"
}

# vDPA 设备 $1 的 /dev 节点；没有、没绑到 vhost_vdpa 或当前用户打不开时为空
vdpa_node() {
    local d node
    for d in /sys/bus/vdpa/devices/"$1"/vhost-vdpa-*; do
        [ -e "$d" ] || continue
        node="/dev/${d##*/}"
        [ -r "$node" ] && [ -w "$node" ] && echo "$node"
    done
}

# vdpa 工具读到的设备配置里 $2 的值
vdpa_cfg() {
    vdpa -j dev config show "$1" 2>/dev/null |
        python3 -I -c 'import json, sys; c = json.load(sys.stdin)["config"][sys.argv[1]]; print(c.get(sys.argv[2], ""))' "$1" "$2"
}

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

run_case "vdpa= 和 netdev=、mac= 不能同时给" \
    "$VMM" --mode linux --device virtio-net-pci,vdpa=/dev/null,mac=52:54:00:00:00:01 \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "virtio-net-pci: vdpa= takes the NIC from the vDPA device, netdev= and mac= do not apply"
end_case

run_case "vdpa= 和 drive=、num-queues= 不能同时给" \
    "$VMM" --mode linux --device virtio-blk-pci,vdpa=/dev/null,num-queues=2 \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "virtio-blk-pci: vdpa= takes the disk from the vDPA device, drive=, vhost-user= and num-queues= do not apply"
end_case

# 匿名私有内存交给 use_va 的设备时 vhost-vdpa 不报错、映射却是空的，所以
# 在打开设备之前就拒绝，不需要真的设备
run_case "guest RAM 不是 memfd 时启动报错并给出改法" \
    "$VMM" --mode linux --mem 64M --device virtio-blk-pci,vdpa=/dev/vhost-vdpa-none \
    --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "virtio-blk-pci: a vDPA device needs guest RAM in shared memory (--mem-backend memfd)"
expect_not "Linux version"
end_case

run_case "设备节点打不开时启动报错" \
    "$VMM" --mode linux --mem 64M --mem-backend memfd \
    --device virtio-net-pci,vdpa=/dev/vhost-vdpa-none --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "virtio-net-pci: cannot open /dev/vhost-vdpa-none: No such file or directory"
end_case

run_case "--device help 写出 vdpa=" "$VMM" --device help
expect_re 'virtio-net-pci .*vdpa=/dev/vhost-vdpa-N'
expect_re 'virtio-blk-pci .*vdpa=/dev/vhost-vdpa-N'
end_case
}

# ------------------------------------------------------------------
# 网卡节点 $1 交给磁盘设备：类型不符在启动时报错
mismatch_case() {
run_case "vDPA 设备的类型和前端不符时启动报错" \
    "$VMM" --mode linux --mem 64M --mem-backend memfd \
    --device virtio-blk-pci,vdpa="$1" --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "virtio-blk-pci: the vDPA device has virtio device ID 1, this device type needs 2"
expect_not "Linux version"
end_case
}

# 磁盘：写、读回比对、数完成中断，重启后读回同一份数据
#   $1 节点  $2 irqfd=on|off
blk_boot() {
local node="$1" irqfd="$2" stats="$WORK/blk-$2.txt"
local wr="dd if=/dev/urandom of=/tmp/a bs=4k count=$BLK_BLOCKS 2>/dev/null; dd if=/tmp/a of=/dev/vda bs=4k oflag=direct 2>/dev/null"
local rd="dd if=/dev/vda of=/tmp/b bs=4k count=$BLK_BLOCKS iflag=direct 2>/dev/null; cmp /tmp/a /tmp/b && echo DATA-SAME"
local irqs="echo BLK-IRQS \$(awk '/virtio0-req/ {s += \$2} END {print s}' /proc/interrupts)"

boot_case "virtio-blk-pci,vdpa=$node,irqfd=$irqfd：读写、重启后重新协商、数据还在" \
    --cmd "echo SECTORS-\$(cat /sys/block/vda/size)" \
    --cmd "$wr" \
    --cmd "$rd" \
    --cmd "echo SUM-\$(sha256sum < /tmp/a | cut -c1-64)" \
    --cmd "$irqs" \
    --host "$CLIENT $SOCK 'info pci'" \
    --cmd 'reboot -f' \
    --cmd "echo SUM2-\$(dd if=/dev/vda bs=4k count=$BLK_BLOCKS iflag=direct 2>/dev/null | sha256sum | cut -c1-64)" \
    --cmd "$irqs" \
    --host "$CLIENT $SOCK 'info pci'" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --mem-backend memfd \
          --device virtio-blk-pci,vdpa="$node",irqfd="$irqfd" \
          --monitor "$SOCK" --exit-stats "$stats" --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "guest requested reset via i8042"
expect_has "guest requested poweroff via ACPI S5"
expect_not "Kernel panic"
expect_not "needs reset"
expect_has "virtio-blk-pci: vDPA device"
expect_line "DATA-SAME"
# 模拟器的容量是固定的 128 MiB，guest 读到的就是设备配置空间里的 capacity
expect_has "SECTORS-262144"

local sum1 sum2 irq1 irq2 msgs bar0_w
sum1="$(fields '^SUM-' 1 | head -1)"; sum1="${sum1#SUM-}"
sum2="$(fields '^SUM2-' 1 | head -1)"; sum2="${sum2#SUM2-}"
irq1="$(fields '^BLK-IRQS ' 2 | head -1)"
irq2="$(fields '^BLK-IRQS ' 2 | tail -1)"
msgs="$(msix_sent virtio-blk-pci)"
bar0_w="$(stat_col "$stats" virtio-blk-pci.bar0 4)"
printf '   completions %s before and %s after reboot, VMM-sent MSI-X messages %s, bar0 write exits %s\n' \
    "${irq1:-none}" "${irq2:-none}" "${msgs:-none}" "${bar0_w:-none}"
check "data read after reboot matches (${sum1:-none} vs ${sum2:-none})" \
    test -n "$sum1" -a "$sum1" = "$sum2"
check "guest counted completions before (${irq1:-none}) and after (${irq2:-none}) reboot" \
    test "${irq1:-0}" -ge "$BLK_BLOCKS" -a "${irq2:-0}" -ge "$BLK_BLOCKS"
check "bar0 write exits (${bar0_w:-none}) below a tenth of the completions (${irq1:-none})" \
    test $(( ${bar0_w:-1000000} * 10 )) -lt "${irq1:-0}"
if [ "$irqfd" = on ]; then
    check "no MSI-X message went through the VMM (${msgs:-none})" test "${msgs:-x}" = 0
else
    check "every completion was relayed by the VMM (${msgs:-none} messages, ${irq1:-none}+${irq2:-none} completions)" \
        test "${msgs:-0}" -ge $(( ${irq1:-0} + ${irq2:-0} ))
fi
end_case
}

# 网卡：MAC 来自设备，环回收发逐字节比对，重启后再来一遍
net_boot() {
local node="$1" mac="$2"
local loop="ethloop eth0 $LOOP_FRAMES; echo IRQS \$(awk '/virtio0-input/ {s += \$2} END {print s}' /proc/interrupts)"

boot_case "virtio-net-pci,vdpa=$node：MAC 来自设备、环回帧逐字节比对、重启后重新协商" \
    --cmd "echo MAC-\$(cat /sys/class/net/eth0/address); ip link set eth0 up" \
    --cmd "$loop" \
    --host "$CLIENT $SOCK 'info pci'" \
    --cmd 'reboot -f' \
    --cmd "ip link set eth0 up; $loop" \
    --host "$CLIENT $SOCK 'info pci'" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --mem-backend memfd \
          --device virtio-net-pci,vdpa="$node" \
          --monitor "$SOCK" --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "guest requested reset via i8042"
expect_has "guest requested poweroff via ACPI S5"
expect_not "Kernel panic"
expect_not "needs reset"
expect_has "virtio-net-pci: vDPA device"
expect_has "MAC-$mac"

local oks irqs msgs
oks="$(fields '^ETHLOOP-ok-' 1 | grep -c "^ETHLOOP-ok-$LOOP_FRAMES-bad-0-lost-0$")"
irqs="$(fields '^IRQS ' 2 | tail -1)"
msgs="$(msix_sent virtio-net-pci)"
printf '   %s\n' "$(fields '^ETHLOOP [0-9]' 0 | tr '\n' ' ')"
printf '   rx interrupts after reboot %s, VMM-sent MSI-X messages %s\n' "${irqs:-none}" "${msgs:-none}"
check "all $LOOP_FRAMES frames came back intact, before and after reboot ($oks of 2 rounds)" \
    test "$oks" -eq 2
check "rx interrupts counted after reboot (${irqs:-none})" test "${irqs:-0}" -gt 0
check "no MSI-X message went through the VMM (${msgs:-none})" test "${msgs:-x}" = 0
end_case
}

guest_tests() {
head1 "vdpa_sim 上的 Linux guest"

if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}

local net blk mac
blk="$(vdpa_node vdpa-blk0)"
if [ -n "$blk" ]; then
    blk_boot "$blk" on
    blk_boot "$blk" off
else
    skip_case "vdpa_sim 磁盘用例" "vdpa-blk0 missing or not accessible: $SETUP_HINT"
fi

net="$(vdpa_node vdpa-net0)"
mac="$(vdpa_cfg vdpa-net0 mac)"
if [ -z "$net" ]; then
    skip_case "vdpa_sim 网卡用例" "vdpa-net0 missing or not accessible: $SETUP_HINT"
    return
fi
mismatch_case "$net"
if [ -z "$mac" ] || [ "$mac" = 00:00:00:00:00:00 ]; then
    skip_case "vdpa_sim 网卡收发" "vdpa-net0 has no MAC address: $SETUP_HINT"
    return
fi
net_boot "$net" "$mac"
}

auto_tests() {
cmdline_tests
guest_tests
}

manual_guide() {
guide "vDPA 磁盘与用户态 virtio-blk 的 exit、VMM CPU 时间和吞吐对比" \
"sudo tools/setup_vdpa.sh
D=/dev/\$(basename /sys/bus/vdpa/devices/vdpa-blk0/vhost-vdpa-*)
mkdir -p build/tmp && truncate -s 128M build/tmp/blk.img
for dev in \"virtio-blk-pci,vdpa=\$D\" \"virtio-blk-pci,drive=d0 --drive id=d0,file=build/tmp/blk.img\"; do
  rm -f build/tmp/cmp.sock
  python3 tests/guest_shell.py --timeout 180 \\
    --cmd 'dd if=/dev/vda of=/dev/null bs=4k count=20000 iflag=direct' \\
    --cmd 'dd if=/dev/zero of=/dev/vda bs=4k count=20000 oflag=direct' \\
    --host 'python3 tests/monitor_client.py --timeout 10 build/tmp/cmp.sock \"info pci\"' \\
    --host 'for t in /proc/\$VMM_PID/task/*; do echo \$(cat \$t/comm) utime+stime \$(cut -d\" \" -f14,15 \$t/stat); done' \\
    --stop 'poweroff -f' -- build/vmm --mode linux --mem 256M --mem-backend memfd \\
    --device \$dev --monitor build/tmp/cmp.sock --exit-stats build/tmp/cmp.txt \\
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux | grep -aE 'copied|messages sent|utime'
  grep virtio-blk-pci.bar0 build/tmp/cmp.txt
done" \
"bar0 的写 exit 两边一样，只有初始化的几十次：用户态后端同样经 ioeventfd 收 kick，vCPU 不退出。
区别在 VMM 进程自己：vDPA 下 info pci 的 messages sent 是 0、io 线程的 utime+stime 是 0，请求和中断全在内核里；用户态后端每个请求一条消息（经 irqfd 写出），io 线程的 CPU 时间随请求数增长。
吞吐只作参考：vdpa_sim 在内核线程里逐个拷贝，不代表硬件 vDPA 的性能"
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
