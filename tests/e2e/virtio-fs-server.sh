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
#   文件操作的步骤和判据是共享目录共用的一组，见 tests/fs_share.sh，外部的 virtiofsd
#     通过的也是这一组。
#   队列：每个 vCPU 一个请求队列，每个队列上都有中断，说明 guest 真的分开用了。
#   资源：/proc/VMM_PID/fd 的条数。挂载前是基线，两次比较之间 guest 全部归还。
#   属主：VMM 以普通用户运行，只能新建属于自己的文件，它在 guest 里就是 root；别人的
#     文件显示为 65534，权限由 host 内核检查。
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
    --cmd 'echo TAG-$(cat /sys/fs/virtiofs/*/tag)' "$@" \
    -- "$VMM" --mode linux --smp 2 --mem 512M --device "$type,shared-dir=$SHARE,tag=$tag" \
       --monitor "$MON" --initrd "$INITRD" "$VMLINUX"
expect_share "$path"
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

# ------------------------------------------------------------------
# 每个进程各写各读一批文件，请求在两个队列里交错。校验和不对、少一个文件或残留都会
# 改变输出
PARALLEL='work() { mkdir p$1; for i in $(seq 60); do head -c $((i * 3000)) /dev/urandom > p$1/$i; sha256sum p$1/$i >> /tmp/sums$1; mv p$1/$i p$1/m$i; done; sed -i "s# p$1/# p$1/m#" /tmp/sums$1; sha256sum -c /tmp/sums$1 | grep -c OK; }'

COUNT_FDS='echo FDS-$(ls /proc/$VMM_PID/fd | wc -l)'

resource_tests() {
head1 "并发与资源"

local fds n

fresh_share
mkdir "$SHARE/many"
(cd "$SHARE/many" && seq 700 | xargs touch)
boot_case "多个进程同时读写；卸载、开着文件重启之后 VMM 的 fd 都回到挂载前的数量" \
    --cmd 'mkdir -p /mnt' --host "$COUNT_FDS" \
    --cmd 'mount -t virtiofs t /mnt && cd /mnt && echo MANY-$(ls -l many | grep -c "^-")' --host "$COUNT_FDS" \
    --cmd "$PARALLEL; for p in 1 2 3 4; do work \$p > /tmp/ok\$p & done; wait; echo OK-\$(cat /tmp/ok?)" \
    --cmd "$(manifest G1 /mnt)" --host "$(host_manifest H1)" \
    --cmd 'exec 3<hello; rm -r p? hello; read -r l <&3; echo UNLINKED-$l; exec 3<&-; cd /; umount /mnt; echo UMOUNT-$?' \
    --host "$COUNT_FDS" \
    --cmd 'mount -t virtiofs t /mnt && cd /mnt && ls -l many > /dev/null; exec 3<mapped' --host "$COUNT_FDS" \
    --cmd 'reboot -f' \
    --cmd 'echo BACK' --host "$COUNT_FDS" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --smp 2 --mem 512M --device virtio-fs-pci,shared-dir="$SHARE",tag=t \
       --initrd "$INITRD" "$VMLINUX"
fds="$(tag FDS | tr '\n' ' ')"
printf '   fds before, mounted, unmounted, mounted again, after a reboot: %s\n' "$fds"
expect_rc 0
expect_line "MANY-700"
expect_line "OK-60 60 60 60"
expect_same G1 H1
expect_line "UNLINKED-from the host"
expect_line "UMOUNT-0"
check "the guest gave everything back" bash -c '
    [ $# = 5 ] && [ $2 -gt $(($1 + 700)) ] && [ $3 = $1 ] && [ $4 -gt $(($1 + 700)) ] && [ $5 = $1 ]' _ $fds
expect_not "Kernel panic"
end_case
}

# ------------------------------------------------------------------
owner_tests() {
head1 "边界"

if [ "$(id -u)" = 0 ]; then
    skip_case "属主与共享目录之外的文件" "run as an ordinary user"
    return
fi
fresh_share
echo secret > "$WORK/secret"
ln -s "$WORK/secret" "$SHARE/abs"
ln -s ../secret "$SHARE/rel"
mkfifo "$SHARE/pipe"
boot_case "两个共享目录：属主的映射，符号链接和 .. 走不出去" \
    --cmd 'mkdir -p /mnt /etc2; mount -t virtiofs t /mnt && mount -t virtiofs etc /etc2 && cd /mnt && stat -c "OWN-%n %u:%g" hello /etc2/passwd' \
    --cmd 'cat rel 2>&1 | sed s/^/OUT-/; echo LINK-$(readlink abs); ls /mnt/.. | grep -c secret | sed s/^/UP-/' \
    --cmd 'touch /etc2/x 2>&1 | sed s/^/DENIED-/; cat /etc2/shadow 2>&1 | sed s/^/DENIED-/' \
    --cmd 'chown 5:6 hello 2>&1 | sed s/^/DENIED-/; chmod 777 .; chpst -u 7:8 touch mine 2>&1 | sed s/^/DENIED-/' \
    --cmd 'mknod disk b 254 0 2>&1 | sed s/^/DENIED-/' \
    --cmd '(cat pipe | sed s/^/PIPE-/) & echo through > pipe; wait' \
    --host "$BUSYBOX ls $SHARE | tr '\\n' ' ' | sed 's/^/HOST-/'; echo" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --device virtio-fs-pci,shared-dir="$SHARE",tag=t \
       --device virtio-fs-mmio,shared-dir=/etc,tag=etc --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_line "OWN-hello 0:0"
expect_line "OWN-/etc2/passwd 65534:65534"
expect_has "OUT-cat: can't open 'rel': No such file or directory"
expect_line "LINK-$WORK/secret"
expect_line "UP-0"
expect_has "DENIED-touch: /etc2/x: Permission denied"
expect_has "DENIED-cat: can't open '/etc2/shadow': Permission denied"
expect_has "DENIED-chown: hello: Operation not permitted"
expect_has "DENIED-touch: mine: Operation not permitted"
expect_has "DENIED-mknod: disk: Operation not permitted"
expect_line "PIPE-through"
expect_line "HOST-abs hello link mapped pipe rel sub "
expect_not "Kernel panic"
end_case
}

auto_tests() {
share_ready || return
cmdline_tests
share_tests
resource_tests
owner_tests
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
