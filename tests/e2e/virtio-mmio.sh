#!/usr/bin/env bash
# tests/e2e/virtio-mmio.sh — 里程碑 virtio-mmio 的验收
#
#   virtio-blk / virtio-net / virtio-rng 的设备代码不变，挂到 MMIO transport
#   上（--device virtio-*-mmio），没改过的 Linux virtio_mmio 驱动经 DSDT 或
#   内核命令行找到它们，和挂在 PCI 上的同类设备用同一个设备驱动：
#     读写的数据由 host 直接核对镜像；网卡两个方向传随机数据比对哈希
#     ACPI 描述的设备用 IOAPIC 20 起的脚、电平触发；命令行描述的用 ISA
#     IRQ、边沿触发；两种中断控制器放置方式（--kernel-irqchip on/split）都通
#     ioeventfd=on 时队列通知不再退出到用户态
#     reboot -f 之后两种发现方式都重新探测，数据还在
#     vdpa= 的磁盘挂在 MMIO 上：中断经本进程转发，数据照样正确
#
# 用法：
#   ./tests/e2e/virtio-mmio.sh       全部
#   ./tests/e2e/virtio-mmio.sh -a    只跑自动用例
#   ./tests/e2e/virtio-mmio.sh -m    只看人工指引
#
# 寄存器语义、访问宽度、InterruptACK 之后补边沿、地址和中断线的分配由单元
# 测试 virtio_mmio_test 验证；DSDT 里的 Device 由 boot_tables_test 检查、
# tables suite 交给 iasl 反汇编。
#
# 判据的来源：
#   exit 次数：exit-stats 按设备记用户态 MMIO exit。MMIO 设备的中断处理每次
#     读一次 InterruptStatus、写一次 InterruptACK，所以读和写的 exit 都和
#     完成中断差不多多；队列通知另外再加一次写。写减读的差就是通知的次数：
#     ioeventfd=on 时它远小于完成中断，off 时和完成中断相当。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
NET_PEER="$ROOT/tests/net_peer.py"
SETUP_HINT="run 'sudo tools/setup_vdpa.sh' (devices vanish on reboot)"

HOST_IP=10.0.2.1
GUEST_IP=10.0.2.15
UPLOAD_MIB=8
GUEST_WAIT_CARRIER="for i in \$(seq 100); do [ \"\$(cat /sys/class/net/eth0/carrier 2>/dev/null)\" = 1 ] && break; sleep 0.1; done; echo CARRIER-\$(cat /sys/class/net/eth0/carrier)"
GUEST_UP="ip link set eth0 up; ip addr add $GUEST_IP/24 dev eth0; $GUEST_WAIT_CARRIER"

# ------------------------------------------------------------------
# 网卡用例在 unshare -rn 里重新执行本脚本：建 TAP、起对端、启动 guest
net_in_netns() {
    local ready up peer_out

    ip link set lo up &&
    ip tuntap add dev tap0 mode tap &&
    ip link set tap0 up &&
    ip addr add "$HOST_IP/24" dev tap0 || { echo "NETNS-SETUP-FAILED"; return 1; }

    # 对端在两个端口都 listen 之后才打印 ready，读到这一行再启动 guest
    coproc PEER { exec python3 -u "$NET_PEER" --addr "$HOST_IP" --blob-mib 16 --timeout 150; }
    # coproc 一退出 bash 就清掉 PEER 数组，先把读端复制到自己的 fd 上
    exec {peer_out}<&"${PEER[0]}"
    if ! read -r -t 60 -u "$peer_out" ready; then
        echo "PEER-NOT-READY"
        return 1
    fi
    echo "HOST $ready"
    python3 "$GUEST_SHELL" --timeout 150 \
        --cmd "echo DRV-\$(basename \$(readlink /sys/class/net/eth0/device/driver))-ON-\$(basename \$(readlink -f /sys/class/net/eth0/device/..))" \
        --cmd "$GUEST_UP" \
        --cmd "ping -c 3 -W 2 $HOST_IP" \
        --host "ping -c 3 -W 2 $GUEST_IP" \
        --cmd "echo DOWN-\$(wget -q -O - http://$HOST_IP:8080/blob | sha256sum | cut -c1-64)" \
        --cmd "dd if=/dev/urandom of=/tmp/up bs=1M count=$UPLOAD_MIB 2>/dev/null; echo UPSRC-\$(sha256sum /tmp/up | cut -c1-64)" \
        --cmd "nc $HOST_IP 9000 < /tmp/up; echo NC-RC-\$?" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev tap,id=n0,ifname=tap0 \
               --device virtio-net-mmio,netdev=n0,discovery="$1" --initrd "$INITRD" "$VMLINUX"
    echo "GUEST-RC-$?"
    if read -r -t 30 -u "$peer_out" up; then
        echo "HOST $up"
    else
        echo "PEER-NO-UPLOAD"
    fi
}

if [ "${1:-}" = "--in-netns" ]; then
    net_in_netns "$2"
    exit $?
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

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
    CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 150 "$@" 2>&1 </dev/null)"
    CUR_RC=$?
}

# CUR_OUT 里第一行匹配 $1 的第 $2 个字段
field() {
    printf '%s\n' "$CUR_OUT" | tr -d '\r' | awk -v re="$1" -v c="$2" '$0 ~ re { print $c; exit }'
}

# exit-stats 报告里设备 $2 那一行的第 $3 列
stat_col() {
    awk -v n="$2" -v c="$3" '$1 == n { print $c; exit }' "$1"
}

sha_of() { sha256sum < "$1" | cut -d' ' -f1; }

# guest 输出里 TAG-<64 位十六进制> 的那个哈希；取不到时返回一个必然对不上的词
sha_tag() {
    local v
    v="$(printf '%s\n' "$CUR_OUT" | tr -d '\r' | sed -n "s/^$1-\([0-9a-f]\{64\}\).*/\1/p" | head -1)"
    echo "${v:-guest-reported-no-sha}"
}

# 往 DISK_ARGS 里加几条 guest 命令：给容量为 $1 扇区的那块盘写 4 MiB 随机数据、
# direct I/O 读回比对，再报写入数据的哈希：TAG $2。分成几条是因为每条命令
# 要放得进 guest 串口的接收 FIFO
disk_args() {
    DISK_ARGS+=(--cmd "d=; for b in /sys/block/vd*; do [ \$(cat \$b/size) = $1 ] && d=/dev/\${b##*/}; done; echo $2-DEV-\$d")
    DISK_ARGS+=(--cmd "dd if=/dev/urandom of=/tmp/$2 bs=64k count=64 2>/dev/null; dd if=/tmp/$2 of=\$d bs=64k oflag=direct 2>/dev/null")
    DISK_ARGS+=(--cmd "dd if=\$d of=/tmp/$2.r bs=64k count=64 iflag=direct 2>/dev/null; cmp /tmp/$2 /tmp/$2.r && echo $2-SAME; echo $2-\$(sha256sum < /tmp/$2 | cut -c1-64)")
}

# 每块 virtio 盘：容量、绑定的驱动、上一级设备（ACPI 的 LNRO0005:nn、命令行
# 的 virtio-mmio.n，或 PCI 地址）
DISKS_CMD="for b in /sys/block/vd*; do echo DISK-\$(cat \$b/size)-\$(basename \$(readlink \$b/device/driver))-ON-\$(basename \$(readlink -f \$b/device/..)); done"

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

run_case "discovery= 只认 acpi 和 cmdline" \
    "$VMM" --mode linux --device virtio-rng-mmio,discovery=dsdt --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "discovery=dsdt: expected acpi or cmdline"
end_case

# 中断必须经过本进程（InterruptStatus），MMIO 设备没有 irqfd 这个属性
run_case "irqfd= 不属于 MMIO 设备" \
    "$VMM" --mode linux --device virtio-rng-mmio,irqfd=on --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "unknown property 'irqfd' (valid: driver, ioeventfd, discovery, packed)"
end_case

run_case "最多 4 个 virtio-mmio 设备，第 5 个在启动前报错" \
    "$VMM" --mode linux --device virtio-rng-mmio --device virtio-rng-mmio --device virtio-rng-mmio \
    --device virtio-rng-mmio --device virtio-rng-mmio,discovery=cmdline \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "virtio-rng-mmio: at most 4 virtio-mmio devices are supported"
expect_not "entering guest"
end_case
}

# ------------------------------------------------------------------
# 同一台 VM 里：ACPI 描述的盘 a、命令行描述的盘 c、PCI 上的盘 p（容量各不
# 相同，guest 里按容量认盘），再加 ACPI 描述的熵设备
#   $1 irqchip 模式
mixed_boot() {
local mode="$1" DISK_ARGS=()

truncate -s 32M "$WORK/a.img"
truncate -s 48M "$WORK/c.img"
truncate -s 64M "$WORK/p.img"
disk_args 65536 A
disk_args 98304 C
disk_args 131072 P
boot_case "[$mode] 两种发现方式的 virtio-blk-mmio、virtio-rng-mmio 和 virtio-blk-pci 并存" \
    --cmd "$DISKS_CMD" \
    "${DISK_ARGS[@]}" \
    --cmd "echo RNG-\$(cat /sys/class/misc/hw_random/rng_current)-\$(dd if=/dev/hwrng bs=512 count=8 2>/dev/null | wc -c)" \
    --cmd "grep -a virtio /proc/interrupts | tr -s ' ' | sed 's/^/IRQ /'" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 512M --kernel-irqchip "$mode" \
       --drive id=a,file="$WORK/a.img" --drive id=c,file="$WORK/c.img" --drive id=p,file="$WORK/p.img" \
       --device virtio-blk-mmio,drive=a --device virtio-blk-mmio,drive=c,discovery=cmdline \
       --device virtio-rng-mmio --device virtio-blk-pci,drive=p \
       --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_not "Kernel panic"
expect_has "virtio-blk-mmio: virtio-mmio at 0xfeb00000, GSI 20 (ACPI)"
expect_has "virtio-blk-mmio: virtio-mmio at 0xfeb01000, IRQ 6 (kernel command line)"
expect_has "virtio-rng-mmio: virtio-mmio at 0xfeb02000, GSI 22 (ACPI)"
expect_has "virtio_mmio.device=0x1000@0xfeb01000:6"
# 三块盘都由 virtio_blk 驱动，挂在三种不同的上一级设备下
expect_re  '^DISK-65536-virtio_blk-ON-LNRO0005:00'
expect_re  '^DISK-98304-virtio_blk-ON-virtio-mmio\.0'
expect_re  '^DISK-131072-virtio_blk-ON-0000:00:0[0-9a-f]\.0'
expect_has "A-SAME"
expect_has "C-SAME"
expect_has "P-SAME"
check "disk a on the host holds what the guest wrote" test "$(sha_tag A)" = "$(head -c 4M "$WORK/a.img" | sha256sum | cut -d' ' -f1)"
check "disk c on the host holds what the guest wrote" test "$(sha_tag C)" = "$(head -c 4M "$WORK/c.img" | sha256sum | cut -d' ' -f1)"
expect_re  '^RNG-virtio_rng\.[0-9]-4096'
# 电平触发对 ACPI 描述的两个设备，边沿触发对命令行描述的那个
expect_re  '^IRQ +20: [0-9]+ IO-APIC 20-fasteoi virtio'
expect_re  '^IRQ +22: [0-9]+ IO-APIC 22-fasteoi virtio'
expect_re  '^IRQ +6: [0-9]+ IO-APIC 6-edge virtio'
end_case
}

# ------------------------------------------------------------------
#   $1 on|off
ioeventfd_boot() {
local fp="$1" stats="$WORK/stats-$1.txt" irqs reads writes

truncate -s 16M "$WORK/e.img"
boot_case "ioeventfd=$fp：读 500 次，比较 MMIO 写 exit 和完成中断" \
    --cmd "dd if=/dev/vda of=/dev/null bs=4k count=500 iflag=direct 2>/dev/null; echo BLK-IRQS \$(awk '/virtio0/ {print \$2}' /proc/interrupts)" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --drive id=e,file="$WORK/e.img" \
       --device virtio-blk-mmio,drive=e,ioeventfd="$fp" --exit-stats "$stats" \
       --initrd "$INITRD" "$VMLINUX"
expect_rc 0
irqs="$(field '^BLK-IRQS ' 2)"
reads="$(stat_col "$stats" virtio-blk-mmio 3)"
writes="$(stat_col "$stats" virtio-blk-mmio 4)"
printf '   completions %s, MMIO exits: reads %s, writes %s\n' "${irqs:-none}" "${reads:-none}" "${writes:-none}"
check "guest counted completions (got '${irqs:-none}')" test "${irqs:-0}" -ge 500
if [ "$fp" = on ]; then
    expect_has "virtio-blk-mmio: virtio-mmio at 0xfeb00000, GSI 20 (ACPI), queue notifications via ioeventfd"
    check "writes minus reads ($(( ${writes:-0} - ${reads:-0} ))) below a tenth of the completions" \
        test $(( (${writes:-1000000} - ${reads:-0}) * 10 )) -lt "${irqs:-0}"
else
    expect_has "queue notifications via MMIO exits"
    check "writes minus reads ($(( ${writes:-0} - ${reads:-0} ))) at least nine tenths of the completions" \
        test $(( (${writes:-0} - ${reads:-0}) * 10 )) -ge $(( ${irqs:-1} * 9 ))
fi
end_case
}

# ------------------------------------------------------------------
reset_boot() {
truncate -s 32M "$WORK/ra.img"
truncate -s 48M "$WORK/rc.img"
boot_case "reboot -f 之后两种发现方式都重新探测，读回复位前写的数据" \
    --cmd "for s in 65536 98304; do for b in /sys/block/vd*; do [ \$(cat \$b/size) = \$s ] && echo mark\$s | dd of=/dev/\${b##*/} bs=512 count=1 conv=sync oflag=direct 2>/dev/null; done; done; sync" \
    --cmd 'reboot -f' \
    --cmd "for s in 65536 98304; do for b in /sys/block/vd*; do [ \$(cat \$b/size) = \$s ] && echo AGAIN-\$(dd if=/dev/\${b##*/} bs=512 count=1 iflag=direct 2>/dev/null | head -c 9); done; done" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M \
       --drive id=a,file="$WORK/ra.img" --drive id=c,file="$WORK/rc.img" \
       --device virtio-blk-mmio,drive=a --device virtio-blk-mmio,drive=c,discovery=cmdline \
       --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_not "Kernel panic"
expect_has "AGAIN-mark65536"
expect_has "AGAIN-mark98304"
check "the command-line device is registered on both boots" \
    test "$(printf '%s\n' "$CUR_OUT" | grep -c 'virtio-mmio: Registering device virtio-mmio.0 at 0xfeb01000')" -eq 2
end_case
}

# ------------------------------------------------------------------
net_boot() {
local disc="$1"

printf '%s->%s %s\n' "$C_CYA" "$C_RST" "virtio-net-mmio（discovery=$disc）：互相 ping 通，两个方向传随机数据"
printf '   $ unshare -rn %s --in-netns %s\n' "$0" "$disc"
CUR_NAME="virtio-net-mmio discovery=$disc"
CUR_BAD=0
CUR_OUT="$(unshare -rn bash "$0" --in-netns "$disc" 2>&1 </dev/null)"
CUR_RC=0
expect_has "GUEST-RC-0"
expect_re  '^DRV-virtio_net-ON-(LNRO0005:00|virtio-mmio\.0)'
expect_re  '3 packets transmitted, 3 (packets )?received'
local blob down up_src up_host
blob="$(printf '%s\n' "$CUR_OUT" | sed -n 's/^HOST ready blob_bytes=[0-9]* blob_sha256=\([0-9a-f]*\).*/\1/p')"
down="$(sha_tag DOWN)"
up_src="$(sha_tag UPSRC)"
up_host="$(printf '%s\n' "$CUR_OUT" | sed -n 's/^HOST upload bytes=[0-9]* sha256=\([0-9a-f]*\).*/\1/p')"
check "host -> guest blob hash matches (${blob:-none} vs $down)" test -n "$blob" -a "$blob" = "$down"
check "guest -> host upload hash matches ($up_src vs ${up_host:-none})" test -n "$up_host" -a "$up_src" = "$up_host"
end_case
}

# ------------------------------------------------------------------
# vDPA 设备 $1 的 /dev 节点；没有、没绑到 vhost_vdpa 或当前用户打不开时为空
vdpa_node() {
    local d node
    for d in /sys/bus/vdpa/devices/"$1"/vhost-vdpa-*; do
        [ -e "$d" ] || continue
        node="/dev/${d##*/}"
        [ -r "$node" ] && [ -w "$node" ] && echo "$node"
    done
}

vdpa_boot() {
local node
node="$(vdpa_node vdpa-blk0)"
if [ -z "$node" ]; then
    skip_case "vdpa= 的磁盘挂在 MMIO 上" "no usable vdpa-blk0; $SETUP_HINT"
    return
fi
boot_case "vdpa=$node 的 virtio-blk-mmio：中断经本进程转发，读写一致" \
    --cmd "echo SIZE-\$(cat /sys/block/vda/size)" \
    --cmd "dd if=/dev/urandom of=/tmp/a bs=4k count=1024 2>/dev/null; dd if=/tmp/a of=/dev/vda bs=4k oflag=direct 2>/dev/null; dd if=/dev/vda of=/tmp/b bs=4k count=1024 iflag=direct 2>/dev/null; cmp /tmp/a /tmp/b && echo DATA-SAME" \
    --cmd "echo BLK-IRQS \$(awk '/virtio0/ {print \$2}' /proc/interrupts)" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --mem-backend memfd \
       --device virtio-blk-mmio,vdpa="$node" --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_not "Kernel panic"
expect_has "DATA-SAME"
check "guest counted at least 2048 completions (got '$(field '^BLK-IRQS ' 2)')" test "$(field '^BLK-IRQS ' 2)" -ge 2048
end_case
}

auto_tests() {
cmdline_tests

if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}
head1 "发现、读写、中断（--kernel-irqchip on / split）"
mixed_boot on
mixed_boot split
head1 "ioeventfd"
ioeventfd_boot on
ioeventfd_boot off
head1 "整机复位"
reset_boot
head1 "网卡（unshare -rn，TAP $HOST_IP <-> guest $GUEST_IP）"
if unshare -rn true 2>/dev/null; then
    net_boot acpi
    net_boot cmdline
else
    skip_case "virtio-net-mmio" "unprivileged user namespaces are not available (unshare -rn)"
fi
head1 "vhost-vdpa"
vdpa_boot
}

manual_guide() {
guide "和 virtio-blk-pci 对比每次 I/O 的 exit" \
"truncate -s 64M /tmp/m.img
for t in pci mmio; do
  python3 tests/guest_shell.py --timeout 120 \\
    --cmd 'dd if=/dev/vda of=/dev/null bs=4k count=20000 iflag=direct' --stop 'poweroff -f' \\
    -- build/vmm --mode linux --mem 256M --drive id=d,file=/tmp/m.img --device virtio-blk-\$t,drive=d \\
       --exit-stats /tmp/stats-\$t.txt --initrd build/initramfs.cpio.gz guest-kernel/vmlinux >/dev/null
  grep virtio-blk /tmp/stats-\$t.txt
done" \
"pci 那一行的读写 exit 只有初始化时的几十次：通知经 ioeventfd，中断经 MSI-X 和 irqfd。
mmio 那一行读和写各有两万左右：每个完成中断都要读一次 InterruptStatus、写一次
InterruptACK，这两次访问必须由本进程回答。dd 的吞吐 mmio 那一行更低。"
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

main "$@"
