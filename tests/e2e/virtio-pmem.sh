#!/usr/bin/env bash
# tests/e2e/virtio-pmem.sh — 里程碑 virtio-pmem 的验收
#
#   没改过的 Linux virtio_pmem、nd_pmem 驱动和 ext4 的 DAX：
#     以 -o dax 挂载后，对文件映射的一次 store 立刻出现在 host 的镜像文件里，host 改
#     镜像也立刻被 guest 看到；同一个镜像接在 virtio-blk 上作对照，要 fsync 才出现
#     fsync 到达设备，host 的 fdatasync 没有返回之前它也不返回，失败时它报错
#     别的设备（本进程的、另一个进程里的）可以对这段内存做 DMA
#     PCI 与 MMIO、从 /dev/pmem0 启动、整机复位
#
# 用法：
#   ./tests/e2e/virtio-pmem.sh       全部
#   ./tests/e2e/virtio-pmem.sh -a    只跑自动用例
#   ./tests/e2e/virtio-pmem.sh -m    只看人工指引
#
# 请求的每个字段和畸形的请求由单元测试 virtio_pmem_test 验证，内存布局由 mem_test
# 验证。
#
# host 怎样知道一个文件在镜像里的位置：文件由 mke2fs -d 放进镜像，数据块连续，块号由
# debugfs 读出。guest 只覆盖已有的内容，不会重新分配块。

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

# 建一个 ext4 镜像 $1，里面有 $2 MiB 的随机文件 /data
make_fs() {
    local dir="$WORK/tree"
    mkdir -p "$dir"
    head -c "$2M" /dev/urandom > "$dir/data"
    rm -f "$1"
    mke2fs -q -F -t ext4 -b 4096 -d "$dir" "$1" 64M
}

# 镜像 $1 里 /data 的第一个字节的偏移
data_offset() { echo $(( $(debugfs -R "bmap /data 0" "$1" 2>/dev/null) * 4096 )); }

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

local CASE_TIMEOUT=30
run_case "--device virtio-pmem-pci 没有 drive= 时在创建 VM 之前报错" \
    "$VMM" --mode linux --device virtio-pmem-pci --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "drive"
expect_not "KVM API"
end_case

if ! guest_ready; then return; fi
truncate -s 2M "$WORK/ok.img"
truncate -s 3M "$WORK/odd.img"
run_case "只读盘、大小不是 2 MiB 的整数倍、排在 vhost-user 设备后面时报错" bash -c '
    vmm=$1; w=$2; initrd=$3; kernel=$4; back=$5; shift 5
    run() { "$vmm" --mode linux --mem 64M --mem-backend memfd "$@" --initrd "$initrd" "$kernel"; echo "RC-$?"; }
    run --drive id=d,file=$w/ok.img,readonly=on --device virtio-pmem-pci,drive=d
    run --drive id=d,file=$w/odd.img --device virtio-pmem-mmio,drive=d
    "$back" --socket-path=$w/s --blk-file=$w/odd.img 2>/dev/null &
    until [ -S $w/s ]; do sleep 0.05; done
    run --device virtio-blk-pci,vhost-user=$w/s --drive id=d,file=$w/ok.img --device virtio-pmem-pci,drive=d
    wait' _ "$VMM" "$WORK" "$INITRD" "$VMLINUX" "$ROOT/build/vhost-user-blk"
expect_has "drive d is read-only, and virtio-pmem cannot tell the guest so"
expect_has "the size must be a multiple of 2 MiB, got 3145728 bytes"
expect_has "virtio-blk-pci already got its copy of the guest memory layout"
expect_line "RC-1"
expect_not "RC-0"
expect_not "Linux version"
end_case
}

# ------------------------------------------------------------------
# 同一个镜像先后接成两种设备，guest 里做同样的事：读一遍文件，不 fsync 地改映射，host
# 看镜像；然后 fsync，host 再看一次
SEE='head -c $((OFF + 11)) "$IMG" | tail -c 11 | tr -c "[:print:]" . | sed "s/^/HOST-$TAG-/"; echo'

share_boot() {      # $1 设备类型，$2 guest 里的设备，$3 挂载选项，$4 镜像，$5 命令序列里额外的 host 步骤
    local off="$(data_offset "$4")" env
    env="OFF=$off IMG='$4'"
    boot --cmd "mkdir -p /m; mount -t ext4 -o $3 $2 /m; echo MOUNT-\$?-\$(grep -c 'ext4.*dax=always' /proc/mounts)" \
         --cmd 'c() { awk "/^Cached/{print \$2}" /proc/meminfo; }; a=$(c); echo SHA-$(sha256sum < /m/data | cut -c1-64); b=$(c); echo CACHED-$([ $((b - a)) -ge 15000 ] && echo grew || echo same)' \
         --cmd 'mapfile store /m/data store-only-; echo STORED-$?' \
         --host "$env TAG=store; $SEE" \
         --cmd 'mapfile write /m/data after-fsync; echo SYNCED-$?' \
         --host "$env TAG=fsync; $SEE" \
         "${@:5}" \
         --stop 'umount /m; poweroff -f' \
         -- "$VMM" --mode linux --smp 2 --mem 512M --drive id=p0,file="$4" \
            --device "$1",drive=p0 --initrd "$INITRD" "$VMLINUX"
}

share_tests() {
head1 "一次 store 直接到达 host 的文件，virtio-blk 作对照"

local img="$WORK/share.img" sha
make_fs "$img" 16
sha="$(sha_of "$WORK/tree/data")"

share_boot virtio-pmem-pci /dev/pmem0 dax "$img" \
     --cmd '(mapfile wait /m/data from-host-! 20 nostat > /tmp/wait; echo done >> /tmp/wait) & until [ -s /tmp/wait ]; do sleep 0.1; done; echo WAITING-$(cat /tmp/wait)' \
     --host "printf from-host-! | dd of='$img' bs=1 seek=$(data_offset "$img") conv=notrunc status=none" \
     --cmd 'wait; echo SAW-$(tail -n 2 /tmp/wait | tr "\n" " ")'

check_case "/dev/pmem0 以 -o dax 挂载，内容与 host 放进去的一致，不占 guest 的页缓存"
expect_rc 0
expect_line "MOUNT-0-1"
expect_line "SHA-$sha"
expect_line "CACHED-same"
expect_re 'virtio-pmem-pci: drive p0 at GPA 0x100000000, 64 MiB'
end_case

check_case "store 之后没有任何系统调用，host 的文件里已经是新内容；反过来 host 的写 guest 也看到"
expect_line "STORED-0"
expect_line "HOST-store-store-only-"
expect_line "HOST-fsync-after-fsync"
expect_line "WAITING-mapped after-fsync"
expect_line "SAW-mapped from-host-! done"
end_case

check_case "数据不经过设备：后端没有读写，只有 flush"
expect_re 'drive p0: read 0 ops 0 bytes, write 0 ops 0 bytes, [1-9][0-9]* flushes, 0 errors'
expect_not "needs reset"
end_case

run_case "host 上 e2fsck 无错" e2fsck -fn "$img"
expect_rc 0
end_case

make_fs "$img" 16
share_boot virtio-blk-pci /dev/vda defaults "$img"
check_case "对照：virtio-blk 上同样的 store 停在 guest 的页缓存里，fsync 之后才到 host"
expect_rc 0
expect_line "MOUNT-0-0"
expect_line "CACHED-grew"
expect_line "STORED-0"
expect_not "HOST-store-store-only-"
expect_line "HOST-fsync-after-fsync"
end_case
}

# ------------------------------------------------------------------
# VMM 在 strace 下运行，每次 fdatasync 推迟 0.5 秒。guest 用单调时钟量 fsync 的耗时
flush_tests() {
head1 "fsync 等到 host 落盘"

if ! strace -o /dev/null -f --seccomp-bpf -e trace=fdatasync true 2>/dev/null; then
    skip_case "推迟或弄坏 host 的 fdatasync" "strace with --seccomp-bpf is not usable here"
    return
fi
local img="$WORK/flush.img" t='t() { awk "/^now at/{print int(\$3 / 1000000)}" /proc/timer_list; }'
truncate -s 64M "$img"
boot --cmd "$t" --cmd 'dmesg -n 1' \
     --cmd 'dd if=/dev/zero of=/dev/pmem0 bs=4k count=1 conv=fsync 2>/dev/null; a=$(t); dd if=/dev/zero of=/dev/pmem0 bs=4k count=1 conv=fsync 2>/dev/null; echo RC-$?; b=$(t); echo SLOW-$([ $((b - a)) -ge 500 ] && echo yes || echo $((b - a)))' \
     --stop 'poweroff -f' \
     -- strace -o "$WORK/slow.txt" -f --seccomp-bpf -e trace=fdatasync -e inject=fdatasync:delay_enter=500000 \
        "$VMM" --mode linux --mem 512M --drive id=p0,file="$img" \
        --device virtio-pmem-pci,drive=p0 --initrd "$INITRD" "$VMLINUX"
check_case "host 的 fdatasync 慢 0.5 秒，guest 的 fsync 也至少慢 0.5 秒"
expect_rc 0
expect_line "RC-0"
expect_line "SLOW-yes"
end_case

boot --cmd 'dmesg -n 1' \
     --cmd 'dd if=/dev/zero of=/dev/pmem0 bs=4k count=1 conv=fsync 2>/tmp/err; echo RC-$?; cat /tmp/err' \
     --stop 'poweroff -f' \
     -- strace -o "$WORK/fail.txt" -f --seccomp-bpf -e trace=fdatasync -e inject=fdatasync:error=EIO \
        "$VMM" --mode linux --mem 512M --drive id=p0,file="$img" \
        --device virtio-pmem-pci,drive=p0 --initrd "$INITRD" "$VMLINUX"
check_case "host 的 fdatasync 失败，guest 的 fsync 报告 I/O 错误"
expect_rc 0
expect_has "drive p0: fdatasync: Input/output error"
expect_line "RC-1"
expect_re 'I/O error'
end_case
}

# ------------------------------------------------------------------
# DAX 映射的页有 struct page，O_DIRECT 时磁盘直接对它们做 DMA。本进程里的 virtio-blk 经
# gpa_to_hva 访问，vhost-user 后端是另一个进程，靠交给它的内存表映射同一个文件
dma_tests() {
head1 "对持久内存做 DMA"

local img="$WORK/dma.img" d
make_fs "$img" 4
for d in a b; do head -c 4M /dev/urandom > "$WORK/disk-$d.img"; cp "$WORK/disk-$d.img" "$WORK/disk-$d.orig"; done
"$ROOT/build/vhost-user-blk" --socket-path="$WORK/blk.sock" --blk-file="$WORK/disk-b.img" 2>/dev/null &
local back=$!
until [ -S "$WORK/blk.sock" ] || ! kill -0 "$back" 2>/dev/null; do sleep 0.05; done
boot --cmd 'mkdir -p /m; mount -t ext4 -o dax /dev/pmem0 /m; cp /m/data /tmp/data' \
     --cmd 'for d in vda vdb; do mapfile fromdisk /m/data /dev/$d; echo FROM-$d-$?-$(sha256sum < /m/data | cut -c1-64); done' \
     --cmd 'cat /tmp/data > /m/data; for d in vda vdb; do mapfile todisk /m/data /dev/$d; echo TO-$d-$?; done' \
     --stop 'umount /m; poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M --mem-backend memfd \
        --drive id=p0,file="$img" --device virtio-pmem-pci,drive=p0 \
        --drive id=a,file="$WORK/disk-a.img" --device virtio-blk-pci,drive=a \
        --device virtio-blk-pci,vhost-user="$WORK/blk.sock" --initrd "$INITRD" "$VMLINUX"
wait "$back"

check_case "磁盘读进 DAX 映射、从 DAX 映射写到磁盘：进程内和 vhost-user 后端都对"
expect_rc 0
expect_line "FROM-vda-0-$(sha_of "$WORK/disk-a.orig")"
expect_line "FROM-vdb-0-$(sha_of "$WORK/disk-b.orig")"
expect_line "TO-vda-0"
expect_line "TO-vdb-0"
for d in a b; do
    cmp -s "$WORK/disk-$d.img" "$WORK/tree/data" || \
        { CUR_BAD=1; echo "   FAIL disk $d does not hold the file written from the mapping"; }
done
expect_not "needs reset"
end_case
}

# ------------------------------------------------------------------
# 根文件系统经 MMIO，第二块经 PCI：virtio-mmio 总线先于 PCI 探测，pmem0 总是 MMIO 上的
# 那块，与命令行的先后无关。reboot -f 不做 sync：没有 fsync 过的 store
# 也留了下来，因为它们早就在 host 的文件里，整机复位不影响 host
root_tests() {
head1 "从 MMIO 上的 /dev/pmem0 启动，整机复位，第二个设备在 PCI 上"

local rootfs="$WORK/rootfs"
mkdir -p "$rootfs"
( cd "$rootfs" && zcat "$INITRD" | cpio -idm --quiet -f './dev/console' )
echo minivmm-pmem-root > "$rootfs/disk-root"
echo untouched-- > "$rootfs/mark"
mke2fs -q -F -t ext4 -b 4096 -d "$rootfs" "$WORK/root.img" 64M
truncate -s 6M "$WORK/second.img"

boot --cmd 'echo ROOT-$(cat /disk-root)-$(cat /mark); mapfile store /mark stored-only; dd if=/dev/urandom of=/dev/pmem1 bs=64k count=3 oflag=direct 2>/dev/null; echo SECOND-$(blockdev --getsize64 /dev/pmem1)-$(head -c 196608 /dev/pmem1 | sha256sum | cut -c1-64)' \
     --cmd 'reboot -f' \
     --cmd "echo AGAIN-\$(cat /mark)-\$(cat /disk-root)" \
     --cmd "grep -a ' / ' /proc/mounts; readlink -f /sys/block/pmem0 | grep -c LNRO0005 | sed s/^/MMIO-/" \
     --stop 'mount -o remount,ro /; poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M \
        --drive id=r0,file="$WORK/root.img" --device virtio-pmem-mmio,drive=r0 \
        --drive id=s0,file="$WORK/second.img" --device virtio-pmem-pci,drive=s0 \
        --append "root=/dev/pmem0 rootfstype=ext4 rootflags=dax rw rdinit=/nonexistent init=/init" \
        --initrd "$INITRD" "$VMLINUX"
check_case "root=/dev/pmem0：根文件系统用 DAX；没有 fsync 过的 store 经过 reboot -f 还在"
expect_rc 0
expect_line "ROOT-minivmm-pmem-root-untouched--"
expect_line "AGAIN-stored-only-minivmm-pmem-root"
expect_re '^/dev/root / ext4 rw.*dax=always'
expect_line "MMIO-1"
expect_not "Kernel panic"
expect_not "needs reset"
end_case

check_case "第二个设备在 PCI 上，GPA 不与第一个重叠，内容到达自己的镜像"
expect_re 'virtio-pmem-pci: drive s0 at GPA 0x140000000, 6 MiB'
expect_line "SECOND-6291456-$(head -c 196608 "$WORK/second.img" | sha256sum | cut -d' ' -f1)"
end_case
}

guest_ready() {
    if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
        skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
        return 1
    fi
    initrd_ready "$INITRD" || {
        skip_case "initramfs" "tools/build_initramfs.sh failed"
        return 1
    }
}

auto_tests() {
cmdline_tests
guest_ready || return
share_tests
flush_tests
dma_tests
root_tests
}

manual_guide() {
guide "看一次访问引起的 host 缺页，和同样的访问在 virtio-blk 上引起的 exit" \
"truncate -s 1G pmem.img
    ./build/vmm --mode linux --mem 1G --exit-stats --drive id=p0,file=pmem.img --device virtio-pmem-pci,drive=p0 --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
    在 guest 里：dd if=/dev/pmem0 of=/dev/null bs=1M; poweroff -f，看关机时打印的统计；再换成 virtio-blk-pci 和 /dev/vda" \
"virtio-pmem 没有数据面的 exit，EPT/NPT 缺页由 KVM 处理；virtio-blk 每批请求一次通知和一次中断"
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
