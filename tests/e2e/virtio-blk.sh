#!/usr/bin/env bash
# tests/e2e/virtio-blk.sh — 里程碑 virtio-blk 的验收
#
#   没改过的 Linux virtio_blk 驱动绑上 virtio-blk-pci：
#     --smp 4 时 4 个队列，各用自己的中断向量，各自的计数在涨
#     读写、flush、discard（fstrim 之后镜像的占用变小）、write zeroes 的结果
#     由 host 直接核对镜像；后端出错时 guest 收到 I/O 错误并继续可用
#     从 /dev/vda 启动；整机复位后重新探测；pci=nomsi 时退回 INTx
#
# 用法：
#   ./tests/e2e/virtio-blk.sh       全部
#   ./tests/e2e/virtio-blk.sh -a    只跑自动用例
#   ./tests/e2e/virtio-blk.sh -m    只看人工指引
#
# 请求格式、检查、落盘时机和分批由单元测试 virtio_blk_test 验证；和 AHCI 的
# exit 次数与吞吐对比见人工指引。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

BOOT_OUT=""
BOOT_RC=0

boot() {
    BOOT_OUT="$(python3 "$GUEST_SHELL" --timeout 90 "$@" 2>&1)"
    BOOT_RC=$?
}

check_case() {
    CUR_NAME="$1"
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    CUR_OUT="$BOOT_OUT"
    CUR_RC=$BOOT_RC
}

sha_of() { sha256sum < "$1" | cut -d' ' -f1; }

# guest 输出里以 TAG- 开头的那一行的 sha256；取不到时返回一个必然对不上的词
sha_tag() {
    local v
    v="$(printf '%s\n' "$BOOT_OUT" | sed -n "s/^$1-\([0-9a-f]\{64\}\) .*/\1/p" | head -1)"
    echo "${v:-guest-reported-no-sha}"
}

auto_tests() {
head1 "命令行约束"

# 参数检查发生在读内核和 initramfs 之前，拿任意可读文件顶替就够了
local spec
for spec in "virtio-blk-pci" "virtio-blk-pci,drive=d0,num-queues=0" \
            "virtio-blk-pci,drive=d0,num-queues=33" "virtio-blk-pci,drive=d0,queues=2"; do
    run_case "--device $spec 在创建 VM 之前报错" \
        "$VMM" --mode linux --drive id=d0,file=x.img --device "$spec" \
        --initrd "$ROOT/Makefile" "$ROOT/Makefile"
    expect_rc 1
    case "$spec" in
    *num-queues=*) expect_has "property 'num-queues' must be an integer in 1..32" ;;
    *queues=2)     expect_has "unknown property 'queues' (valid: driver, drive, num-queues, vdpa, ioeventfd, irqfd, packed)" ;;
    *)             expect_has "drive" ;;
    esac
    expect_not "KVM API"
    end_case
done

if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}
queue_tests
data_tests
discard_tests
error_tests
root_tests
reset_tests
nomsi_tests
}

# 哪个 CPU 用哪个队列由 guest 内核决定，从 mq/N/cpu_list 取；在那个 CPU 上直读，
# 只有队列 N 的向量应该涨够次数
queue_tests() {
head1 "多队列"

local n args=()
truncate -s 64M "$WORK/q.img"
for n in 0 1 2 3; do
    args+=(--cmd "a=\$(awk '/virtio0-req\\.$n\$/ {for (i=2; i<6; i++) s += \$i} END {print s+0}' /proc/interrupts)")
    args+=(--cmd "c=\$((1 << \$(cat /sys/block/vda/mq/$n/cpu_list))); i=0; while [ \$i -lt 40 ]; do taskset \$c dd if=/dev/vda of=/dev/null bs=4k skip=\$((i * 64)) count=1 iflag=direct 2>/dev/null; i=\$((i + 1)); done")
    args+=(--cmd "b=\$(awk '/virtio0-req\\.$n\$/ {for (i=2; i<6; i++) s += \$i} END {print s+0}' /proc/interrupts); echo Q$n-\$([ \$b -ge \$((a + 40)) ] && echo grew || echo \$a-\$b)")
done
boot --cmd "echo NQ-\$(ls -d /sys/block/vda/mq/* | wc -l)-CPUS-\$(nproc)" \
     --cmd "echo MAP-\$(cat /sys/block/vda/mq/*/cpu_list | sort | tr -d ' \n')" \
     --cmd "grep -a virtio0 /proc/interrupts" "${args[@]}" \
     --cmd "echo NR-\$(cat /sys/block/vda/queue/nr_requests)-SEG-\$(cat /sys/block/vda/queue/max_segments)" \
     --cmd "echo SERIAL-\$(cat /sys/block/vda/serial)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 4 --mem 512M --drive id=q0,file="$WORK/q.img" \
        --device virtio-blk-pci,drive=q0 --initrd "$INITRD" "$VMLINUX"

check_case "--smp 4：4 个硬件队列，每个 CPU 映射到一个，各有自己的 MSI-X 向量"
expect_rc 0
expect_has "virtio-blk: drive q0 (131072 sectors), 4 queues"
expect_has "NQ-4-CPUS-4"
expect_has "MAP-0123"
for n in 0 1 2 3; do
    expect_re "PCI-MSIX-0000:00:01.0 +$((n + 1))-edge +virtio0-req\\.$n"
    expect_has "Q$n-grew"
done
expect_has "NR-256-SEG-254"
expect_has "SERIAL-q0"
end_case

boot --cmd "echo NQ-\$(ls -d /sys/block/vda/mq/* | wc -l)" --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 4 --mem 512M --drive id=q0,file="$WORK/q.img" \
        --device virtio-blk-pci,drive=q0,num-queues=2 --initrd "$INITRD" "$VMLINUX"
check_case "num-queues=2：两个硬件队列"
expect_rc 0
expect_has "NQ-2"
end_case
}

# d0 由 host 准备、guest 只读挂载后读；d1 由 guest mkfs 并写入，host 核对。数据
# 的生产者和校验者分处 VMM 两侧，LBA、长度或方向弄错都对不上
data_tests() {
head1 "guest 读写磁盘，host 核对镜像"

local src="$WORK/src" blob_sha d0_sha wr_sha
mkdir -p "$src"
head -c 4M /dev/urandom > "$src/blob"
blob_sha="$(sha_of "$src/blob")"
mke2fs -q -F -t ext2 -d "$src" "$WORK/d0.img" 64M
d0_sha="$(sha_of "$WORK/d0.img")"
truncate -s 32M "$WORK/d1.img"

boot --cmd "mkdir -p /m1 /m2; mount -o ro -t ext2 /dev/vda /m1" \
     --cmd "echo RO-\$(cat /sys/block/vda/ro)\$(cat /sys/block/vdb/ro)" \
     --cmd "echo RAW-\$(dd if=/dev/vda bs=1M iflag=direct 2>/dev/null | sha256sum)" \
     --cmd "echo RD-\$(sha256sum < /m1/blob)" \
     --cmd "mkfs.ext2 /dev/vdb >/dev/null && mount -t ext2 /dev/vdb /m2" \
     --cmd "dd if=/dev/urandom of=/m2/up bs=1M count=8 2>/dev/null" \
     --cmd "echo WR-\$(sha256sum < /m2/up)" \
     --cmd "umount /m2 && umount /m1 && echo UMOUNT-\$(echo ok)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M \
        --drive id=d0,file="$WORK/d0.img",readonly=on --device virtio-blk-pci,drive=d0 \
        --drive id=d1,file="$WORK/d1.img" --device virtio-blk-pci,drive=d1 \
        --initrd "$INITRD" "$VMLINUX"
wr_sha="$(sha_tag WR)"

check_case "读：只读盘整盘直读和文件内容都与 host 的镜像一致"
expect_rc 0
expect_has "RO-10"
expect_has "RAW-$d0_sha"
expect_has "RD-$blob_sha"
expect_re 'drive d0: read [1-9][0-9]* ops [0-9]+ bytes, write 0 ops 0 bytes, [0-9]+ flushes, 0 errors'
end_case

check_case "写：mkfs 之后写入文件，卸载时的 flush 到达后端，全程没有 I/O 错误"
expect_has "UMOUNT-ok"
expect_re 'drive d1: read [0-9]+ ops [0-9]+ bytes, write [1-9][0-9]* ops [0-9]+ bytes, [1-9][0-9]* flushes, 0 errors'
end_case
run_case "host 用 debugfs 取出的文件与 guest 写的一致，e2fsck 无错" \
    bash -c 'debugfs -R "dump /up $1" "$2" 2>/dev/null; sha256sum < "$1"; e2fsck -fn "$2" >/dev/null 2>&1; echo "fsck=$?"' \
    _ "$WORK/up" "$WORK/d1.img"
expect_has "$wr_sha"
expect_has "fsck=0"
end_case
}

# 先写满再删除，fstrim 让 ext2 把空闲块丢弃，镜像在 host 上的占用应当降下来。
# 缩小多少取决于 host 文件系统的分配方式，所以只要求比写满时少一半以上
discard_tests() {
head1 "discard"

local full after
truncate -s 64M "$WORK/t.img"
boot --cmd "mkfs.ext2 /dev/vda >/dev/null; mkdir -p /m; mount -t ext2 /dev/vda /m" \
     --cmd "dd if=/dev/urandom of=/m/big bs=1M count=48 2>/dev/null; sync" \
     --host "stat -c %b '$WORK/t.img' > '$WORK/full'" \
     --cmd "rm /m/big; sync; fstrim -v /m" \
     --cmd "echo keep > /m/keep; umount /m; echo DONE-\$(echo ok)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --mem 512M --drive id=t0,file="$WORK/t.img" \
        --device virtio-blk-pci,drive=t0 --initrd "$INITRD" "$VMLINUX"
full="$(cat "$WORK/full" 2>/dev/null || echo 0)"
after="$(stat -c %b "$WORK/t.img")"

check_case "fstrim：丢弃到达后端，镜像在 host 上的占用变小（$full -> $after 个 512 字节块）"
expect_rc 0
expect_re '/m: [1-9][0-9]+ bytes trimmed'
expect_re 'drive t0: discard [1-9][0-9]* ops [1-9][0-9]* bytes'
expect_has "DONE-ok"
[ "$full" -gt 0 ] && [ $((after * 2)) -lt "$full" ] || \
    { CUR_BAD=1; echo "   FAIL image blocks: $full before fstrim, $after after"; }
end_case
run_case "丢弃之后文件系统完好，没有丢掉还在用的数据" \
    bash -c 'e2fsck -fn "$1" >/dev/null 2>&1; echo "fsck=$?"; debugfs -R "cat /keep" "$1" 2>/dev/null' _ "$WORK/t.img"
expect_has "fsck=0"
expect_has "keep"
end_case

zeroes_tests
}

# 两段各清 2 MiB：punch 允许释放空间（virtio 请求带 UNMAP），zero 要求保留分配
zeroes_tests() {
head1 "write zeroes"

head -c 16M /dev/urandom > "$WORK/z.img"
cp "$WORK/z.img" "$WORK/z.before"
sync "$WORK/z.img"
stat -c %b "$WORK/z.img" > "$WORK/b0"
boot --cmd "blkzero zero /dev/vda \$((4 * 1048576)) \$((2 * 1048576)); echo ZERO-\$?; sync" \
     --host "sync '$WORK/z.img'; stat -c %b '$WORK/z.img' > '$WORK/b1'" \
     --cmd "blkzero punch /dev/vda \$((8 * 1048576)) \$((2 * 1048576)); echo PUNCH-\$?; sync" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --mem 512M --drive id=z0,file="$WORK/z.img" \
        --device virtio-blk-pci,drive=z0 --initrd "$INITRD" "$VMLINUX"
local b0 b1 b2
b0="$(cat "$WORK/b0")"; b1="$(cat "$WORK/b1" 2>/dev/null || echo 0)"
b2="$(stat -c %b "$WORK/z.img")"
check_case "zero 保留 host 上的分配，punch 释放它（$b0 -> $b1 -> $b2 个 512 字节块）"
expect_rc 0
expect_has "ZERO-0"
expect_has "PUNCH-0"
expect_re 'drive z0: discard 0 ops 0 bytes, write zeroes [1-9][0-9]* ops 4194304 bytes'
[ "$b1" -ge "$b0" ] && [ $((b1 - b2)) -ge 4000 ] || \
    { CUR_BAD=1; echo "   FAIL image blocks: $b0, after zero $b1, after punch $b2"; }
end_case
run_case "两段都读出全 0，其余数据原样不变" \
    bash -c 'for p in 0:4 6:2 10:6; do
                 cmp -i $((${p%:*} << 20)) -n $((${p#*:} << 20)) "$1" "$2" || exit 1
             done
             for p in 4 8; do cmp -n 2097152 -i $((p << 20)):0 "$1" /dev/zero || exit 1; done
             echo same' _ "$WORK/z.img" "$WORK/z.before"
expect_has "same"
end_case
}

# guest 运行中 host 把镜像截短，读后半段时后端报错：请求的状态是 IOERR，
# guest 得到 I/O 错误，设备照常服务后面的请求
error_tests() {
head1 "后端出错"

truncate -s 64M "$WORK/e.img"
boot --cmd "dd if=/dev/vda of=/dev/null bs=1M count=4 iflag=direct 2>/dev/null; echo PRE-\$?" \
     --host "truncate -s 32M '$WORK/e.img'" \
     --cmd "dd if=/dev/vda of=/dev/null bs=4k skip=12288 count=1 iflag=direct 2>/dev/null; echo RC-\$?" \
     --cmd "echo OK-\$(dd if=/dev/vda bs=4k count=1 iflag=direct 2>/dev/null | wc -c)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --mem 512M --drive id=e0,file="$WORK/e.img" \
        --device virtio-blk-pci,drive=e0 --initrd "$INITRD" "$VMLINUX"
check_case "读出错：guest 报 I/O error，之后的读照常完成，设备没有要求复位"
expect_rc 0
expect_has "PRE-0"
expect_re 'I/O error, dev vda, sector 98304'
expect_has "RC-1"
expect_has "OK-4096"
expect_re 'drive e0: read [0-9]+ ops [0-9]+ bytes, write 0 ops 0 bytes, [0-9]+ flushes, 1 errors'
expect_not "needs reset"
end_case
}

# 做法与 emu-blk suite 的同名用例相同：rdinit 指向不存在的路径，内核转去挂 root=
root_tests() {
head1 "从 /dev/vda 启动"

local rootfs="$WORK/rootfs"
mkdir -p "$rootfs"
( cd "$rootfs" && zcat "$INITRD" | cpio -idm --quiet -f './dev/console' )
echo minivmm-disk-root > "$rootfs/disk-root"
mke2fs -q -F -t ext2 -d "$rootfs" "$WORK/root.img" 64M

boot --cmd "echo ROOT-\$(cat /disk-root)" --cmd "grep -a ' / ' /proc/mounts" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M --drive id=r0,file="$WORK/root.img" \
        --device virtio-blk-pci,drive=r0 \
        --append "root=/dev/vda rdinit=/nonexistent init=/init" --initrd "$INITRD" "$VMLINUX"
check_case "root=/dev/vda：内核从 virtio 盘挂根，init 和 shell 来自磁盘"
expect_rc 0
expect_re 'VFS: Mounted root \(ext2 filesystem\) on device [0-9]+:0\.'
expect_has "ROOT-minivmm-disk-root"
expect_re '^/dev/root / ext2 rw'
expect_has "guest requested poweroff via ACPI S5"
end_case
}

# 复位发生在设备用过之后：队列、feature 协商和中断都要回到初始状态，驱动才能
# 重新探测
reset_tests() {
head1 "整机复位"

truncate -s 32M "$WORK/s.img"
boot --cmd "echo marker > /tmp/m; dd if=/tmp/m of=/dev/vda bs=512 count=1 conv=sync oflag=direct 2>/dev/null; sync" \
     --cmd 'reboot -f' \
     --cmd "echo AGAIN-\$(dd if=/dev/vda bs=512 count=1 iflag=direct 2>/dev/null | head -c 6)" \
     --cmd "echo NQ-\$(ls -d /sys/block/vda/mq/* | wc -l)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 4 --mem 512M --drive id=s0,file="$WORK/s.img" \
        --device virtio-blk-pci,drive=s0 --initrd "$INITRD" "$VMLINUX"
check_case "reboot -f 之后 4 个队列重新可用，读回复位前写的数据"
expect_rc 0
expect_has "AGAIN-marker"
expect_has "NQ-4"
expect_not "Kernel panic"
end_case
}

nomsi_tests() {
head1 "没有 MSI-X"

truncate -s 32M "$WORK/n.img"
boot --cmd "dd if=/dev/vda of=/dev/null bs=1M count=8 iflag=direct 2>/dev/null; echo RD-\$?" \
     --cmd "grep -a virtio0 /proc/interrupts" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M --drive id=n0,file="$WORK/n.img" \
        --device virtio-blk-pci,drive=n0 --append "pci=nomsi" --initrd "$INITRD" "$VMLINUX"
check_case "pci=nomsi：所有队列共用 INTx，读数据照常"
expect_rc 0
expect_has "RD-0"
expect_re 'IO-APIC +[0-9]+-fasteoi +virtio0'
expect_not "PCI-MSIX"
end_case
}

manual_guide() {
guide "和 AHCI 对比每次 I/O 的 exit 次数与吞吐" \
"ARCH_DISTRO_BASELINE=1 BASELINE_RUNS=blk ./tests/e2e/arch-distro.sh -a" \
"同一镜像、同一 fio 负载下 ahci 和 virtio-blk 两组行，队列深度 1 和 32"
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
