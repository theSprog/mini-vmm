#!/usr/bin/env bash
# tests/e2e/virtio-fs-server.sh — 里程碑 virtio-fs-server 的验收
#
#   --device virtio-fs-pci,shared-dir=PATH 由 VMM 自己执行 guest 的 FUSE 请求，不需要
#   virtiofsd，也不需要共享的 guest 内存。guest 看到的文件系统和 virtiofsd 提供的一
#   样；共享目录之外的东西碰不到；卸载或重启后不留下打开的 host 文件
#
# 用法：
#   ./tests/e2e/virtio-fs-server.sh       全部
#   ./tests/e2e/virtio-fs-server.sh -a    只跑自动用例
#   ./tests/e2e/virtio-fs-server.sh -m    只看人工指引
#
# 判据的来源：
#   文件操作、资源和边界的步骤与判据是共享目录共用的一组，见 tests/fs_share.sh，外部的
#     virtiofsd 通过的也是同一组文件操作。
#   队列：每个 vCPU 一个请求队列，每个队列上都有中断，说明 guest 真的分开用了。
#
# 伪造的节点编号、名字里的 .. 和 / 要由不守规矩的客户端发出，Linux 的驱动做不到，由
# 单元测试 fuse_server_test 和 hostdir_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$ROOT/tests/fs_share.sh"
trap 'rm -rf "$WORK"' EXIT

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

local CASE_TIMEOUT=30

run_case "shared-dir= 和 vhost-user= 同时给出时报错" \
    "$VMM" --mode linux --device virtio-fs-pci,shared-dir=/tmp,vhost-user=/x,tag=t \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "virtio-fs-pci: needs either shared-dir= or vhost-user="
end_case

run_case "owner= 只用于 shared-dir=" \
    "$VMM" --mode linux --device virtio-fs-pci,vhost-user=/x,tag=t,owner=1000 \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "virtio-fs-pci: owner= goes with shared-dir="
end_case

touch "$WORK/file"
run_case "共享的不是目录时报错" bash -c "
    for dir in '$WORK/none' '$WORK/file'; do
        '$VMM' --mode linux --mem 64M --device virtio-fs-mmio,shared-dir=\$dir,tag=t \
            --initrd '$INITRD' '$VMLINUX'
    done"
expect_rc 1
expect_has "virtio-fs-mmio: cannot share $WORK/none: No such file or directory"
expect_has "virtio-fs-mmio: cannot share $WORK/file: Not a directory"
expect_not "Linux version"
end_case
}

# ------------------------------------------------------------------
# $1 --device 的类型  $2 tag  $3 设备在 guest 的 /sys/devices 下的路径，正则
# 其余是附加的步骤
share_boot() {
local type="$1" tag="$2" path="$3"
shift 3
fresh_share
share_case "$type：两侧的改动互相可见，重启后重新挂载" "mount -t virtiofs $tag /mnt" \
    --cmd 'echo TAG-$(cat /sys/fs/virtiofs/*/tag)' \
    "${MAP_GUEST_WRITES[@]}" "${MAP_HOST_WRITES[@]}" "$@" \
    -- "$VMM" --mode linux --smp 2 --mem 512M --device "$type,shared-dir=$SHARE,tag=$tag" \
       --monitor "$MON" --initrd "$INITRD" "$VMLINUX"
expect_share "$path"
expect_map_guest_writes
expect_map_host_writes
expect_has "$type: sharing $SHARE"
expect_has "$type: file system \"$tag\", 2 request queues"
expect_line "TAG-$tag"
}

share_tests() {
head1 "共享目录"

local irqs

share_boot virtio-fs-pci share 'pci0000:00/0000:00:[0-9a-f.]+/virtio0' \
    --cmd 'for c in 0 1; do taskset $((1 << c)) sh -c "ls -lR > /dev/null"; done' \
    --cmd "$(irq_counts hiprio requests.0 requests.1)"
irqs="$(tag IRQ | tr '\n' ' ')"
printf '   completions: %s\n' "$irqs"
check "FORGET went through the hiprio queue, requests through one queue per CPU ($irqs)" \
    bash -c "[[ '$irqs' =~ ^hiprio\ [1-9][0-9]*\ requests.0\ [1-9][0-9]*\ requests.1\ [1-9][0-9]*\ $ ]]"
end_case

# tag 占满 36 字节时没有结尾的 0
share_boot virtio-fs-mmio "a-tag-that-fills-the-whole-36-bytes." '.*LNRO0005:[0-9]+/virtio0'
end_case
}

auto_tests() {
share_ready || return
cmdline_tests
share_tests
head1 "并发与资源"
# FUSE 客户端把看过的文件留在缓存里，每个占一个 fd，直到它归还
resource_case virtio-fs-pci "mount -t virtiofs" 700
head1 "边界"
bounds_case virtio-fs "mount -t virtiofs"
owner_case virtio-fs "mount -t virtiofs"
}

manual_guide() {
guide "同一件事由 VMM 自己做和交给 virtiofsd 做，各要多久" \
"mkdir -p build/tmp/share && rm -f build/tmp/fs.sock
measure() {
  python3 tests/guest_shell.py --timeout 60 \\
    --cmd 'mkdir -p /mnt; mount -t virtiofs t /mnt; cd /mnt; for i in 1 2 3 4; do dd if=/dev/zero of=f bs=1M count=256 conv=notrunc; done; dd if=f of=/dev/null bs=4k count=20000 iflag=direct; rm f' \\
    --stop 'poweroff -f' -- build/vmm --mode linux --smp 2 --mem 1G --mem-backend memfd \\
    --device virtio-fs-pci,tag=t,\$1 --initrd build/initramfs.cpio.gz guest-kernel/vmlinux | grep copied
}
measure shared-dir=build/tmp/share
/usr/lib/virtiofsd --socket-path build/tmp/fs.sock --shared-dir build/tmp/share &
until [ -S build/tmp/fs.sock ]; do sleep 0.1; done
measure vhost-user=build/tmp/fs.sock" \
"两边的第一次写都明显比后三次慢：guest 的页缓存第一次用到这些内存，每页都要 host 现分配。
后三次和最后的小块读才是后端的差别，内置的不慢于 virtiofsd"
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
