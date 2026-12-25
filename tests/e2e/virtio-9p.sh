#!/usr/bin/env bash
# tests/e2e/virtio-9p.sh — 里程碑 virtio-9p 的验收
#
#   --device virtio-9p-pci,shared-dir=PATH,tag=NAME 让 guest 用 9P2000.L 挂载一个 host 目
#   录。文件操作的结果和错误码与 host 一致；共享目录之外的东西碰不到；几个共享目录互不
#   影响；卸载或重启后不留下打开的 host 文件
#
# 用法：
#   ./tests/e2e/virtio-9p.sh       全部
#   ./tests/e2e/virtio-9p.sh -a    只跑自动用例
#   ./tests/e2e/virtio-9p.sh -m    只看人工指引
#
# 判据的来源：
#   文件操作、资源和边界的步骤与判据是共享目录共用的一组，见 tests/fs_share.sh，
#     virtio-fs 通过的也是这一组。
#   tag：Linux 的驱动把配置空间里的名字放在 sysfs 的 mount_tag 里。
#   缓存：9P 没有让 guest 的缓存作废的办法。cache=mmap 的挂载在每次打开时重新取得文
#     件，所以 host 的改动在下一次打开时看到；guest 正在映射着的页不会跟着变，这是协议
#     的限制，也是和 virtio-fs 不同的地方，所以不要求。
#
# 名字里的 .. 和 /、伪造的 fid 和长度要由不守规矩的客户端发出，Linux 的驱动做不到，由单
# 元测试 p9_server_test 和 virtio_9p_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$ROOT/tests/fs_share.sh"
trap 'rm -rf "$WORK"' EXIT

MOUNT_9P="mount -t 9p -o trans=virtio,version=9p2000.L"

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

local CASE_TIMEOUT=30

run_case "没有 tag=、tag 太长、共享的不是目录时报错" bash -c "
    touch '$WORK/file'
    for props in shared-dir=/tmp shared-dir=/tmp,tag=\$(printf %0256d 0) \
                 shared-dir='$WORK/none',tag=t shared-dir='$WORK/file',tag=t; do
        '$VMM' --mode linux --mem 64M --device virtio-9p-pci,\$props --initrd '$INITRD' '$VMLINUX'
    done"
expect_rc 1
expect_has "tag="
expect_has "virtio-9p-pci: tag= must be 1 to 255 bytes, got 256"
expect_has "virtio-9p-pci: cannot share $WORK/none: No such file or directory"
expect_has "virtio-9p-pci: cannot share $WORK/file: Not a directory"
expect_not "Linux version"
end_case
}

# ------------------------------------------------------------------
# $1 --device 的类型  $2 tag  $3 设备在 guest 的 /sys/devices 下的路径，正则  $4 挂载参数
# 其余是附加的步骤
share_boot() {
local type="$1" tag="$2" path="$3" opts="$4"
shift 4
fresh_share
share_case "$type（$opts）：两侧的改动互相可见，重启后重新挂载" "$MOUNT_9P,$opts $tag /mnt" \
    --cmd 'echo TAG-$(cat /sys/bus/virtio/drivers/9pnet_virtio/virtio0/mount_tag | tr -d "\0")' \
    --cmd 'flock hello2 echo LOCK-ok; dd if=/dev/zero of=synced bs=4k count=3 conv=fsync 2>/dev/null; echo FSYNC-$?-$(stat -c %s synced)' \
    --cmd 'echo STATFS-$(stat -f -c %t .) $(df . | grep -c /mnt)' "$@" \
    -- "$VMM" --mode linux --smp 2 --mem 512M --device "$type,shared-dir=$SHARE,tag=$tag" \
       --monitor "$MON" --initrd "$INITRD" "$VMLINUX"
expect_share "$path"
expect_has "$type: sharing $SHARE as \"$tag\""
expect_has "$type: mounted by the guest, 9P2000.L"
expect_line "TAG-$tag"
expect_line "LOCK-ok"
expect_line "FSYNC-0-12288"
expect_line "STATFS-1021997 1"
}

share_tests() {
head1 "共享目录"

share_boot virtio-9p-pci share 'pci0000:00/0000:00:[0-9a-f.]+/virtio0' "cache=mmap,msize=500000" \
    "${MAP_GUEST_WRITES[@]}"
expect_map_guest_writes
end_case

share_boot virtio-9p-mmio "$(printf 'a-long-tag-%0244d' 0)" '.*LNRO0005:[0-9]+/virtio0' "cache=none"
end_case
}

# ------------------------------------------------------------------
instance_tests() {
head1 "多个实例"

fresh_share
mkdir "$WORK/second"
echo second > "$WORK/second/name"
boot_case "两个设备各自导出一个目录，同一个设备可以再次挂载" \
    --cmd "dmesg -n 1; mkdir -p /mnt /mnt2; $MOUNT_9P one /mnt; $MOUNT_9P two /mnt2; echo A-\$(cat /mnt/hello) B-\$(cat /mnt2/name)" \
    --cmd "$MOUNT_9P other /mnt2 2>&1 | sed s/^/NOTAG-/" \
    --cmd 'cp /mnt/sub/random /mnt2/copy && cmp /mnt/sub/random /mnt2/copy && echo COPY-ok; mv /mnt/hello /mnt2/hello && echo MOVED-$(ls /mnt | grep -c hello)-$(cat /mnt2/hello)' \
    --cmd 'umount /mnt; cat /mnt2/hello > /dev/null && echo STILL-ok' \
    --cmd "$MOUNT_9P one /mnt && echo REMOUNT-\$(ls /mnt | wc -l)" \
    --host "cmp $SHARE/sub/random $WORK/second/copy && echo HOST-same" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --smp 2 --mem 256M --device virtio-9p-pci,shared-dir="$SHARE",tag=one \
       --device virtio-9p-pci,shared-dir="$WORK/second",tag=two --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_line "A-from the host B-second"
expect_has "NOTAG-mount: mounting other on /mnt2 failed: No such file or directory"
expect_line "COPY-ok"
expect_line "MOVED-0-from the host"
expect_line "STILL-ok"
expect_line "REMOUNT-3"
expect_line "HOST-same"
expect_not "Kernel panic"
end_case
rm -rf "$WORK/second"
}

auto_tests() {
share_ready || return
cmdline_tests
share_tests
instance_tests
head1 "并发与资源"
# 客户端丢掉目录项就收回 fid，不像 FUSE 那样留着，只剩打开的文件占着 fd
resource_case virtio-9p-pci "$MOUNT_9P,cache=mmap" 2
head1 "边界"
bounds_case virtio-9p "$MOUNT_9P"
owner_case virtio-9p "$MOUNT_9P,cache=mmap"
}

manual_guide() {
guide "同一组文件操作，9P 和 FUSE 各要多少次请求、多久" \
"mkdir -p build/tmp/share && cp tests/guest_fs_bench.sh build/tmp/share/
measure() {
  python3 tests/guest_shell.py --timeout 100 \\
    --cmd \"mkdir -p /mnt; mount -t \$2 t /mnt; cd /mnt\" --cmd 'sh guest_fs_bench.sh' \\
    --stop 'poweroff -f' -- build/vmm --mode linux --smp 2 --mem 1G \\
    --device \$1,tag=t,shared-dir=build/tmp/share --initrd build/initramfs.cpio.gz \\
    guest-kernel/vmlinux | grep ^BENCH
}
P='9p -o trans=virtio,version=9p2000.L,msize=500000'
measure virtio-fs-pci virtiofs
measure virtio-9p-pci \"\$P,cache=mmap\"
measure virtio-9p-pci \"\$P,cache=loose\"
measure virtio-9p-pci \"\$P,cache=none\"" \
"小文件：9P 每次操作的请求数是 virtio-fs 的几倍，时间也跟着多。stat-again 一行差别最大，
virtio-fs 在属性的有效期内不用问，9P 每次都问；cache=loose 也不问，代价是看不到 host 的改动。
大块读写：cache=mmap 和 virtio-fs 都是每 1 MiB 一两个请求。cache=none 的请求数取决于 guest 内
核，有的版本每个请求只带一页，这时每 1 MiB 是 256 个"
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
