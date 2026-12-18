#!/usr/bin/env bash
# tests/e2e/virtqueue-packed.sh — 里程碑 virtqueue-packed 的验收
#
#   packed=on 的 virtio 设备提供 VIRTIO_F_RING_PACKED，没改过的 Linux 驱动
#   协商它，同一组设备代码在 packed ring 上照常工作：
#     PCI 和 MMIO 上的磁盘、熵设备都协商到第 34 位，packed=off 的盘没有
#     磁盘读写由 host 直接核对镜像；几千个请求让环绕过很多圈
#     --kernel-irqchip on 和 split 都通（中断路径不经过 ring 格式，换个放置
#     方式确认没有隐含假设）
#     reboot -f 之后重新协商 packed，复位前写的数据还在
#     网卡两个方向传随机数据比对哈希
#     vdpa= 的设备不接受 packed=，在创建 VM 之前报错
#
# 用法：
#   ./tests/e2e/virtqueue-packed.sh       全部
#   ./tests/e2e/virtqueue-packed.sh -a    只跑自动用例
#   ./tests/e2e/virtqueue-packed.sh -m    只看人工指引
#
# 环的解析、wrap 计数、乱序完成、批量发布、event suppression 和各种畸形环
# 由单元测试 virtqueue_packed_test 验证（含和 split 的差分），任意环内容由
# fuzz suite 的 virtqueue target 覆盖；transport 上的特性提供和非 2 的幂
# Queue Size 由 virtio_pci_test 验证。
#
# 判据的来源：
#   /sys/bus/virtio/devices/*/features 是驱动协商结果，第 n 个字符是第 n 位
#   （Linux drivers/virtio/virtio.c 的 features_show），第 34 位是
#   VIRTIO_F_RING_PACKED（VirtIO 1.3 第 6 章）。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
NET_PEER="$ROOT/tests/net_peer.py"

HOST_IP=10.0.2.1
GUEST_IP=10.0.2.15
UPLOAD_MIB=8
GUEST_WAIT_CARRIER="for i in \$(seq 100); do [ \"\$(cat /sys/class/net/eth0/carrier 2>/dev/null)\" = 1 ] && break; sleep 0.1; done; echo CARRIER-\$(cat /sys/class/net/eth0/carrier)"
GUEST_UP="ip link set eth0 up; ip addr add $GUEST_IP/24 dev eth0; $GUEST_WAIT_CARRIER"

# 每个 virtio 设备一行：FEAT-<设备 ID>-<第 34 位>-ON-<上一级设备>
FEAT_CMD="for v in /sys/bus/virtio/devices/virtio*; do echo FEAT-\$(cat \$v/device)-\$(cut -c35 \$v/features)-ON-\$(basename \$(readlink -f \$v/..)); done"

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
        --cmd "$FEAT_CMD" \
        --cmd "$GUEST_UP" \
        --cmd "ping -c 3 -W 2 $HOST_IP" \
        --host "ping -c 3 -W 2 $GUEST_IP" \
        --cmd "echo DOWN-\$(wget -q -O - http://$HOST_IP:8080/blob | sha256sum | cut -c1-64)" \
        --cmd "dd if=/dev/urandom of=/tmp/up bs=1M count=$UPLOAD_MIB 2>/dev/null; echo UPSRC-\$(sha256sum /tmp/up | cut -c1-64)" \
        --cmd "nc $HOST_IP 9000 < /tmp/up; echo NC-RC-\$?" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev tap,id=n0,ifname=tap0 \
               --device "$1,netdev=n0,packed=on" --initrd "$INITRD" "$VMLINUX"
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
    CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 180 "$@" 2>&1 </dev/null)"
    CUR_RC=$?
}

# guest 输出里 TAG-<64 位十六进制> 的那个哈希；取不到时返回一个必然对不上的词
sha_tag() {
    local v
    v="$(printf '%s\n' "$CUR_OUT" | tr -d '\r' | sed -n "s/^$1-\([0-9a-f]\{64\}\).*/\1/p" | head -1)"
    echo "${v:-guest-reported-no-sha}"
}

# 往 DISK_ARGS 里加几条 guest 命令：给容量为 $1 扇区的那块盘写 4 MiB 随机数据、
# direct I/O 读回比对，再按 4 KiB 读 3000 次（每次一个请求，环绕很多圈），
# 最后报写入数据的哈希：TAG $2。分成几条是因为每条命令要放得进 guest 串口
# 的接收 FIFO
disk_args() {
    DISK_ARGS+=(--cmd "d=; for b in /sys/block/vd*; do [ \$(cat \$b/size) = $1 ] && d=/dev/\${b##*/}; done; echo $2-DEV-\$d")
    DISK_ARGS+=(--cmd "dd if=/dev/urandom of=/tmp/$2 bs=64k count=64 2>/dev/null; dd if=/tmp/$2 of=\$d bs=64k oflag=direct 2>/dev/null")
    DISK_ARGS+=(--cmd "dd if=\$d of=/tmp/$2.r bs=64k count=64 iflag=direct 2>/dev/null; cmp /tmp/$2 /tmp/$2.r && echo $2-SAME; echo $2-\$(sha256sum < /tmp/$2 | cut -c1-64)")
    DISK_ARGS+=(--cmd "dd if=\$d of=/dev/null bs=4k count=3000 iflag=direct 2>/dev/null && echo $2-MANY-OK")
}

# 复位后：容量为 $1 扇区的盘头 4 MiB 的哈希，TAG $2
disk_again_args() {
    DISK_ARGS+=(--cmd "for b in /sys/block/vd*; do [ \$(cat \$b/size) = $1 ] && echo $2-\$(dd if=/dev/\${b##*/} bs=64k count=64 iflag=direct 2>/dev/null | sha256sum | cut -c1-64); done")
}

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

run_case "packed= 是布尔属性" \
    "$VMM" --mode linux --device virtio-rng-pci,packed=maybe --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "packed"
expect_not "KVM API"
end_case

# vDPA 设备自己决定 ring 格式；不存在的节点也先报 packed=，说明检查在打开设备之前
for spec in "virtio-blk-pci,vdpa=/nonexistent,packed=on" "virtio-net-mmio,vdpa=/nonexistent,packed=on"; do
    run_case "--device $spec 在打开 vDPA 设备之前报错" \
        "$VMM" --mode linux --device "$spec" --initrd "$ROOT/Makefile" "$ROOT/Makefile"
    expect_rc 1
    expect_has "packed= does not apply to a vdpa= device"
    expect_not "/nonexistent"
    end_case
done
}

# ------------------------------------------------------------------
# 同一台 VM 里：PCI 上的 packed 盘 p、MMIO 上的 packed 盘 m、PCI 上的 split
# 盘 s（容量各不相同，guest 里按容量认盘），加一个 packed 的熵设备。写完
# reboot -f，第二次启动重新协商，再读回
#   $1 irqchip 模式
blk_boot() {
local mode="$1" DISK_ARGS=() n

truncate -s 32M "$WORK/p.img"
truncate -s 48M "$WORK/m.img"
truncate -s 64M "$WORK/s.img"
disk_args 65536 P
disk_args 98304 M
disk_args 131072 S
DISK_ARGS+=(--cmd "echo RNG-\$(dd if=/dev/hwrng bs=512 count=8 2>/dev/null | wc -c)")
DISK_ARGS+=(--cmd 'reboot -f' --cmd "$FEAT_CMD")
disk_again_args 65536 PA
disk_again_args 98304 MA
boot_case "[$mode] PCI 与 MMIO 上的 packed 盘、packed 熵设备和一块 split 盘，读写后重启" \
    --cmd "$FEAT_CMD" \
    "${DISK_ARGS[@]}" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 512M --kernel-irqchip "$mode" \
       --drive id=p,file="$WORK/p.img" --drive id=m,file="$WORK/m.img" --drive id=s,file="$WORK/s.img" \
       --device virtio-blk-pci,drive=p,packed=on --device virtio-blk-mmio,drive=m,packed=on \
       --device virtio-blk-pci,drive=s --device virtio-rng-pci,packed=on \
       --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_not "Kernel panic"
expect_not "a virtqueue is broken"
# 设备 ID 2 是块设备、4 是熵设备；MMIO 的上一级是 ACPI 设备 LNRO0005:nn
n="$(printf '%s\n' "$CUR_OUT" | grep -c '^FEAT-0x0002-1-ON-0000:')"
check "the packed PCI disk negotiated bit 34 on both boots (got $n lines)" test "$n" -eq 2
n="$(printf '%s\n' "$CUR_OUT" | grep -c '^FEAT-0x0002-1-ON-LNRO0005')"
check "the packed MMIO disk negotiated bit 34 on both boots (got $n lines)" test "$n" -eq 2
n="$(printf '%s\n' "$CUR_OUT" | grep -c '^FEAT-0x0002-0-ON-0000:')"
check "the split disk did not negotiate bit 34 (got $n lines)" test "$n" -eq 2
expect_re '^FEAT-0x0004-1-ON-0000:'
for t in P M S; do
    expect_has "$t-SAME"
    expect_has "$t-MANY-OK"
done
expect_has "RNG-4096"
check "disk p on the host holds what the guest wrote" test "$(sha_tag P)" = "$(head -c 4M "$WORK/p.img" | sha256sum | cut -d' ' -f1)"
check "disk m on the host holds what the guest wrote" test "$(sha_tag M)" = "$(head -c 4M "$WORK/m.img" | sha256sum | cut -d' ' -f1)"
check "disk s on the host holds what the guest wrote" test "$(sha_tag S)" = "$(head -c 4M "$WORK/s.img" | sha256sum | cut -d' ' -f1)"
check "disk p reads back the same after reboot" test "$(sha_tag PA)" = "$(sha_tag P)"
check "disk m reads back the same after reboot" test "$(sha_tag MA)" = "$(sha_tag M)"
end_case
}

# ------------------------------------------------------------------
#   $1 网卡的 --device 驱动名
net_boot() {
local drv="$1"

printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$drv,packed=on：互相 ping 通，两个方向传随机数据"
printf '   $ unshare -rn %s --in-netns %s\n' "$0" "$drv"
CUR_NAME="$drv packed=on"
CUR_BAD=0
CUR_OUT="$(unshare -rn bash "$0" --in-netns "$drv" 2>&1 </dev/null)"
CUR_RC=0
expect_has "GUEST-RC-0"
expect_re  '^FEAT-0x0001-1-ON-'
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
head1 "磁盘与熵设备（--kernel-irqchip on / split）"
blk_boot on
blk_boot split
head1 "网卡（unshare -rn，TAP $HOST_IP <-> guest $GUEST_IP）"
if unshare -rn true 2>/dev/null; then
    net_boot virtio-net-pci
    net_boot virtio-net-mmio
else
    skip_case "virtio-net packed=on" "unprivileged user namespaces are not available (unshare -rn)"
fi
}

manual_guide() {
guide "split 和 packed 的每次 I/O exit 与吞吐对比" \
"python3 tests/blk_fio.py --devices virtio-blk-pci --dev-props packed=off --dev-props packed=on \\
  --rw randread --depths 1,32" \
"两行的 dev_exits 都接近 0：通知经 ioeventfd、中断经 irqfd。
kvm_exits 和 irqs 两种格式应当相当：协商了 EVENT_IDX 时 packed 用 DESC 只请求一次 kick、
一次中断，和 split 的 avail_event / used_event 等价；packed 明显偏多说明通知抑制没起作用。
IOPS 的差别通常在多次运行的波动以内。"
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
