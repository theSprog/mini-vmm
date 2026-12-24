#!/usr/bin/env bash
# tests/e2e/virtio-fs.sh — 里程碑 virtio-fs 的验收
#
#   virtio-fs-pci / virtio-fs-mmio 把 virtiofsd 导出的 host 目录交给 guest，guest
#   用 mount -t virtiofs 挂载。创建、删除、重命名、权限、链接和 mmap 的结果在两侧
#   一致；guest 重启后能重新挂载；virtiofsd 死掉时 VMM 指名报错、VM 继续运行
#
# 用法：
#   ./tests/e2e/virtio-fs.sh       全部
#   ./tests/e2e/virtio-fs.sh -a    只跑自动用例
#   ./tests/e2e/virtio-fs.sh -m    只看人工指引
#
# 判据的来源：
#   文件操作的步骤和判据是共享目录共用的一组，见 tests/fs_share.sh。
#   hiprio：驱动只把 FORGET 放进 0 号队列，它有中断说明两边对队列编号的理解一致。
#   绕过 VMM：info pci 的 MSI-X 消息数只数 VMM 自己发的，irqfd 直达时是 0。
#
# 要求非 root 也能跑：virtiofsd 自己建 user namespace，把当前用户映射成 guest 的
# root。chown 到别的用户要占用 subuid，那一个用例单独检查条件。
#
# 队列数、配置空间的内容由单元测试 vhost_user_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$ROOT/tests/fs_share.sh"

# 发行版把它装在不同的位置，都不在 PATH 里
find_virtiofsd() {
    local p
    for p in "${VIRTIOFSD:-}" "$(command -v virtiofsd)" /usr/lib/virtiofsd /usr/libexec/virtiofsd \
             /usr/lib/qemu/virtiofsd; do
        [ -n "$p" ] && [ -x "$p" ] && [ ! -d "$p" ] && { echo "$p"; return; }
    done
}
VFSD="$(find_virtiofsd)"

trap 'stop_backend; rm -rf "$WORK"' EXIT
SOCK="$WORK/fs.sock"
BE_LOG="$WORK/virtiofsd.log"
BE_PID=""

# 当前用户在 guest 里是 root
MAP_SELF=(--uid-map ":0:$(id -u):1:" --gid-map ":0:$(id -g):1:")

# 起 virtiofsd，参数是附加的选项。只服务一个连接，VMM 断开后自己退出。它开始监听
# 之后才打印 Waiting
start_backend() {
    rm -f "$SOCK"
    "$VFSD" --socket-path "$SOCK" --shared-dir "$SHARE" "$@" 2>"$BE_LOG" &
    BE_PID=$!
    while ! grep -q "Waiting for vhost-user socket connection" "$BE_LOG"; do
        kill -0 "$BE_PID" 2>/dev/null || { cat "$BE_LOG"; BE_PID=""; return 1; }
        sleep 0.02
    done
}

stop_backend() {
    [ -n "$BE_PID" ] || return 0
    kill "$BE_PID" 2>/dev/null
    wait "$BE_PID" 2>/dev/null
    BE_PID=""
}

# virtiofsd 自己退出时的退出码。时限兜的是它没有退出
backend_rc() {
    local rc
    timeout 30 tail --pid="$BE_PID" -f /dev/null || kill "$BE_PID"
    wait "$BE_PID"; rc=$?
    BE_PID=""
    return $rc
}

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

# 这一组的命令都在启动 guest 之前结束
local CASE_TIMEOUT=30

run_case "缺 tag= 或 vhost-user= 时报错" bash -c "
    for opts in vhost-user=/x tag=t; do
        '$VMM' --mode linux --device virtio-fs-pci,\$opts --initrd '$ROOT/Makefile' '$ROOT/Makefile'
    done"
expect_rc 1
expect_has "missing property 'tag'"
expect_has "virtio-fs-pci: needs either shared-dir= or vhost-user="
end_case

run_case "tag 超过 36 字节时报错" \
    "$VMM" --mode linux --device "virtio-fs-mmio,vhost-user=/x,tag=$(printf 'x%.0s' {1..37})" \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "virtio-fs-mmio: tag= must be 1 to 36 bytes, got 37"
end_case

run_case "不接受 packed=on" \
    "$VMM" --mode linux --device virtio-fs-pci,vhost-user=/x,tag=t,packed=on \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "virtio-fs-pci: packed= does not apply to a vhost-user= device"
end_case

run_case "--device help 列出两种类型" "$VMM" --device help
expect_re 'virtio-fs-pci .*tag=NAME'
expect_re 'virtio-fs-mmio .*tag=NAME'
end_case

run_case "virtiofsd 没有启动时报错" \
    "$VMM" --mode linux --mem 64M --mem-backend memfd \
    --device virtio-fs-pci,vhost-user="$WORK/none",tag=t --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "virtio-fs-pci: cannot connect to the vhost-user back end $WORK/none: No such file or directory"
expect_not "Linux version"
end_case
}

# ------------------------------------------------------------------
# $1 --device 的类型  $2 tag  $3 设备在 guest 的 /sys/devices 下的路径，正则
share_boot() {
fresh_share
start_backend "${MAP_SELF[@]}" || { CUR_NAME="start $VFSD"; CUR_BAD=1; end_case; return; }
share_case "$1：两侧的改动互相可见，重启后重新挂载" "mount -t virtiofs $2 /mnt" \
    --cmd 'echo TAG-$(cat /sys/fs/virtiofs/*/tag)' \
    "${MAP_GUEST_WRITES[@]}" "${MAP_HOST_WRITES[@]}" \
    --cmd "$(irq_counts hiprio requests.0)" \
    --host "$CLIENT $MON 'info pci'" \
    -- "$VMM" --mode linux --smp 2 --mem 512M --mem-backend memfd \
       --device "$1,vhost-user=$SOCK,tag=$2" --monitor "$MON" --initrd "$INITRD" "$VMLINUX"
expect_share "$3"
expect_map_guest_writes
expect_map_host_writes
expect_has "$1: vhost-user back end $SOCK (pid $BE_PID)"
expect_has "$1: file system \"$2\", 1 request queues"
expect_line "TAG-$2"
expect_not "lost the vhost-user back end"
check "virtiofsd exits cleanly after the VMM" backend_rc
}

share_tests() {
head1 "共享目录"

local irqs

share_boot virtio-fs-pci share 'pci0000:00/0000:00:[0-9a-f.]+/virtio0'
irqs="$(tag IRQ | tr '\n' ' ')"
printf '   completions: %s\n' "$irqs"
check "FORGET went through the hiprio queue, requests through the other one ($irqs)" \
    bash -c "[[ '$irqs' =~ ^hiprio\ [1-9][0-9]*\ requests.0\ [1-9][0-9]*\ $ ]]"
check "no MSI-X message went through the VMM" bash -c \
    "printf '%s' \"\$1\" | grep -qE 'virtio-fs-pci: MSI-X .*messages sent 0([^0-9]|\$)'" _ "$CUR_OUT"
end_case

# tag 占满 36 字节时没有结尾的 0
share_boot virtio-fs-mmio "a-tag-that-fills-the-whole-36-bytes." '.*LNRO0005:[0-9]+/virtio0'
end_case
}

# ------------------------------------------------------------------
owner_tests() {
head1 "文件属主"

if ! command -v newuidmap >/dev/null || ! grep -q "^$(id -un):" /etc/subuid /etc/subgid 2>/dev/null; then
    skip_case "chown 到别的用户" "needs newuidmap and a range for $(id -un) in /etc/subuid and /etc/subgid"
    return
fi
local uid gid
uid="$(sed -n "s/^$(id -un):\([0-9]*\):.*/\1/p" /etc/subuid | head -1)"
gid="$(sed -n "s/^$(id -un):\([0-9]*\):.*/\1/p" /etc/subgid | head -1)"
fresh_share
start_backend "${MAP_SELF[@]}" --uid-map ":1:$uid:1000:" --gid-map ":1:$gid:1000:" ||
    { CUR_NAME="start $VFSD"; CUR_BAD=1; end_case; return; }
boot_case "chown 和别的用户新建的文件，在 host 上是映射后的属主" \
    --cmd 'mkdir -p /mnt; mount -t virtiofs t /mnt && cd /mnt && chown 5:6 hello && chmod 777 . && chpst -u 7:8 touch mine; stat -c "OWN-%n %u:%g" hello mine' \
    --host "stat -c 'HOSTOWN-%n %u:%g' $SHARE/hello $SHARE/mine" \
    --cmd 'rm -f hello mine' \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --mem-backend memfd \
       --device virtio-fs-pci,vhost-user="$SOCK",tag=t --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "OWN-hello 5:6"
expect_has "OWN-mine 7:8"
expect_has "HOSTOWN-$SHARE/hello $((uid + 4)):$((gid + 5))"
expect_has "HOSTOWN-$SHARE/mine $((uid + 6)):$((gid + 7))"
backend_rc
end_case
}

# ------------------------------------------------------------------
crash_tests() {
head1 "virtiofsd 崩溃"

fresh_share
start_backend || { CUR_NAME="start $VFSD"; CUR_BAD=1; end_case; return; }
truncate -s 1M "$WORK/other.img"
# Linux 的 virtiofs 驱动不处理 NEEDS_RESET，发给死掉的后端的请求永远等不到回复：访问
# 挂载点的命令放在后台，重启用 -n 跳过 sync，因为 sync 会等每个文件系统
boot_case "virtiofsd 被 kill -9：VMM 指名报错，VM 和别的设备继续工作，重启后没有这个设备" \
    --cmd 'mkdir -p /mnt; mount -t virtiofs t /mnt && echo BEFORE-$(cat /mnt/hello)' \
    --host "kill -9 $BE_PID; while kill -0 $BE_PID 2>/dev/null; do sleep 0.02; done" \
    --cmd 'cat /mnt/mapped > /dev/null 2>&1 &' \
    --cmd 'dd if=/dev/urandom of=/dev/vda bs=4k count=8 oflag=direct 2>/dev/null && echo OTHER-ok' \
    --cmd 'reboot -n -f' \
    --cmd 'mkdir -p /mnt; mount -t virtiofs t /mnt || echo AFTER-none' \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --smp 2 --mem 256M --mem-backend memfd \
       --device virtio-fs-pci,vhost-user="$SOCK",tag=t \
       --drive id=o,file="$WORK/other.img" --device virtio-blk-pci,drive=o \
       --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "BEFORE-from the host"
expect_has "virtio-fs-pci: lost the vhost-user back end $SOCK (pid $BE_PID): it closed the connection"
expect_has "device needs reset: the vhost-user back end is gone"
expect_line "OTHER-ok"
expect_has "FEATURES_OK refused: the vhost-user back end $SOCK is gone"
expect_line "AFTER-none"
expect_not "Kernel panic"
wait "$BE_PID" 2>/dev/null
BE_PID=""
end_case
}

auto_tests() {
share_ready || return
cmdline_tests
if [ -z "$VFSD" ]; then
    skip_case "virtiofsd 用例" "install virtiofsd or set VIRTIOFSD=/path/to/virtiofsd"
    return
fi
share_tests
owner_tests
crash_tests
}

manual_guide() {
guide "host 改了文件，guest 里只看映射的进程什么时候看到" \
"mkdir -p build/tmp/share && echo AAAA > build/tmp/share/m && rm -f build/tmp/fs.sock
/usr/lib/virtiofsd --socket-path build/tmp/fs.sock --shared-dir build/tmp/share &
until [ -S build/tmp/fs.sock ]; do sleep 0.1; done
python3 tests/guest_shell.py --timeout 60 \\
  --cmd 'mkdir -p /mnt; mount -t virtiofs t /mnt; cd /mnt' \\
  --cmd 'mapfile wait m BBBB 5 nostat > /tmp/o & until [ -s /tmp/o ]; do usleep 10000; done' \\
  --host 'printf BBBB | dd of=build/tmp/share/m conv=notrunc 2>/dev/null' \\
  --cmd 'wait; cat /tmp/o; cat m' \\
  --stop 'poweroff -f' -- build/vmm --mode linux --mem 256M --mem-backend memfd \\
  --device virtio-fs-pci,vhost-user=build/tmp/fs.sock,tag=t \\
  --initrd build/initramfs.cpio.gz guest-kernel/vmlinux" \
"映射那边先是 mapped AAAA，5 秒后是 stale AAAA，紧接着的 cat m 却是 BBBB。
映射好的页来自 guest 的页缓存，读它不产生任何请求；打开或 stat 文件时 guest 才向 host 核对。
去掉 nostat 再跑一次：1 秒左右就出现 mapped BBBB"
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
