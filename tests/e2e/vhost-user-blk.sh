#!/usr/bin/env bash
# tests/e2e/vhost-user-blk.sh — 里程碑 vhost-user-blk 的验收
#
#   virtio-blk-pci / virtio-blk-mmio 加 vhost-user=SOCKET 时，磁盘由另一个进程
#   提供：它映射同一块 guest 内存，自己处理队列；kick 经 ioeventfd、中断经 irqfd
#   直达，数据路径不经过 VMM。guest 复位后重新交出队列；后端进程死掉时 VMM 报出
#   是哪一个、VM 继续运行
#
# 用法：
#   ./tests/e2e/vhost-user-blk.sh       全部
#   ./tests/e2e/vhost-user-blk.sh -a    只跑自动用例
#   ./tests/e2e/vhost-user-blk.sh -m    只看人工指引
#
# 协议两头都是自己写的，互相测只能证明两边一致，不能证明符合协议。所以各拿一个
# 独立实现对照：
#   VMM（front end）         对 qemu-storage-daemon
#   build/vhost-user-blk     对 QEMU 的 vhost-user-blk-pci
#   两个自己的               合起来
# 没有装 QEMU 的这两个程序时，对应的用例 SKIP。
#
# 判据的来源：
#   数据：guest 写随机数据，host 直接核对镜像文件，重启后 guest 再读一遍。
#   绕过 VMM：info pci 的 MSI-X 消息数只数 VMM 自己发的，irqfd 直达时保持 0，而
#     guest 数到了成百上千次完成中断；irqfd=off 时由 I/O 线程中转，消息数随之增
#     长，是对照组。kick 同理看 exit-stats 里 bar0 的写 exit。
#   复位时的在途请求：qemu-storage-daemon 限速，保证重启时一定有没做完的请求；
#     VMM 的日志说明它等过，重启后的 guest 读到的数据仍然正确。
#
# 每条消息的内容和次序、各种错误回复由单元测试 vhost_user_test 和
# vhost_user_backend_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
VMLINUX="${VMLINUX:-}"
BZIMAGE="${BZIMAGE:-}"
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"
BACKEND="$ROOT/build/vhost-user-blk"
QSD="$(command -v qemu-storage-daemon)"
QEMU="$(command -v qemu-system-x86_64)"

WORK="$(mktemp -d)"
trap 'stop_backend; rm -rf "$WORK"' EXIT
MON="$WORK/mon.sock"
VU="$WORK/vu.sock"
IMG="$WORK/disk.img"
BE_LOG="$WORK/backend.log"
BE_PID=""

# 磁盘用例写读的数据量，4 KiB 一次 direct I/O，每次一个完成中断
BLOCKS=2048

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
    rm -f "$MON"
    CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 120 "$@" 2>&1 </dev/null)"
    CUR_RC=$?
}

# CUR_OUT 里以 $1- 开头的第 $2 行，去掉这个前缀
tag() {
    printf '%s\n' "$CUR_OUT" | tr -d '\r' | sed -n "s/^$1-//p" | sed -n "$2p"
}

msix_sent() {
    printf '%s\n' "$CUR_OUT" | tr -d '\r' |
        sed -n "s/^  [0-9a-f:.]* virtio-blk-pci: MSI-X .*messages sent \([0-9]*\).*/\1/p" | tail -1
}

stat_col() {
    awk -v n="$2" -v c="$3" '$1 == n { print $c; exit }' "$1"
}

# 镜像前 BLOCKS 块的摘要
image_sum() { head -c $((BLOCKS * 4096)) "$IMG" | sha256sum | cut -c1-64; }

# ---- 后端进程 ----

# 起自己的后端，参数是附加的选项。它打开镜像、开始监听之后才打印 listening
start_own() {
    rm -f "$VU"
    "$BACKEND" --socket-path="$VU" --blk-file="$IMG" "$@" 2>"$BE_LOG" &
    BE_PID=$!
    while ! grep -q "listening on" "$BE_LOG"; do
        kill -0 "$BE_PID" 2>/dev/null || { cat "$BE_LOG"; return 1; }
        sleep 0.02
    done
}

# 起 qemu-storage-daemon，$1 是队列数，$2 非空时限制每秒的请求数。--daemonize 在
# 导出就绪之后才返回
start_qsd() {
    local node=f args=(--blockdev "driver=file,node-name=f,filename=$IMG")

    rm -f "$VU" "$WORK/qsd.pid"
    if [ -n "${2:-}" ]; then
        node=t
        args+=(--object "throttle-group,id=tg,x-iops-total=$2"
               --blockdev "driver=throttle,node-name=t,throttle-group=tg,file=f")
    fi
    "$QSD" --daemonize --pidfile "$WORK/qsd.pid" "${args[@]}" --export \
        "type=vhost-user-blk,id=e,node-name=$node,addr.type=unix,addr.path=$VU,writable=on,num-queues=$1" \
        >"$BE_LOG" 2>&1 || { cat "$BE_LOG"; return 1; }
    BE_PID="$(cat "$WORK/qsd.pid")"
}

stop_backend() {
    [ -n "$BE_PID" ] || return 0
    kill "$BE_PID" 2>/dev/null
    wait "$BE_PID" 2>/dev/null
    BE_PID=""
}

# 自己的后端在 front end 断开后自己退出，返回它的退出码。时限兜的是它没有退出
own_rc() {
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

run_case "vhost-user= 和 drive= 不能同时给" \
    "$VMM" --mode linux --drive id=d0,file=x.img --device virtio-blk-pci,vhost-user=/x,drive=d0 \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "virtio-blk-pci: vhost-user= takes the disk from the back-end process, drive= does not apply"
end_case

run_case "vhost-user= 不接受 packed=on" \
    "$VMM" --mode linux --device virtio-blk-mmio,vhost-user=/x,packed=on \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "virtio-blk-mmio: packed= does not apply to a vhost-user= device"
end_case

run_case "--device help 写出 vhost-user=" "$VMM" --device help
expect_re 'virtio-blk-pci .*vhost-user=SOCKET'
expect_re 'virtio-blk-mmio .*vhost-user=SOCKET'
end_case

run_case "guest RAM 不是 memfd 时启动报错并给出改法" \
    "$VMM" --mode linux --mem 64M --device virtio-blk-pci,vhost-user="$WORK/none" \
    --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "virtio-blk-pci: a vhost-user device needs guest RAM in shared memory (--mem-backend memfd)"
end_case

run_case "后端没有启动时报错" \
    "$VMM" --mode linux --mem 64M --mem-backend memfd \
    --device virtio-blk-pci,vhost-user="$WORK/none" --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "virtio-blk-pci: cannot connect to the vhost-user back end $WORK/none: No such file or directory"
expect_not "Linux version"
end_case

start_own --num-queues=2
run_case "num-queues= 超过后端的队列数时报错" \
    "$VMM" --mode linux --mem 64M --mem-backend memfd \
    --device virtio-blk-pci,vhost-user="$VU",num-queues=3 --initrd "$INITRD" "$VMLINUX"
expect_rc 1
expect_has "virtio-blk-pci: 3 queues requested, the vhost-user back end $VU has 2"
check "the back end leaves when the VMM gives up" own_rc
end_case

run_case "后端程序：镜像打不开时不监听" "$BACKEND" --socket-path="$VU" --blk-file="$WORK/none.img"
expect_rc 1
expect_has "No such file or directory"
expect_not "listening"
end_case

run_case "后端程序：缺选项时报错" "$BACKEND" --blk-file="$IMG"
expect_rc 1
expect_has "one of --socket-path, --fd are required"
end_case

run_case "后端程序：--print-capabilities 按协议的约定输出 JSON" \
    bash -c "'$BACKEND' --print-capabilities | python3 -I -c 'import json, sys; print(json.load(sys.stdin))'"
expect_rc 0
expect_has "{'type': 'block', 'features': ['read-only', 'blk-file']}"
end_case
}

# ------------------------------------------------------------------
# guest 里的命令：写随机数据、报摘要、读回比对、数完成中断
WRITE="dd if=/dev/urandom of=/tmp/a bs=4k count=$BLOCKS 2>/dev/null; dd if=/tmp/a of=/dev/vda bs=4k oflag=direct 2>/dev/null; echo SUM-\$(sha256sum < /tmp/a | cut -c1-64)"
READ="echo READ-\$(dd if=/dev/vda bs=4k count=$BLOCKS iflag=direct 2>/dev/null | sha256sum | cut -c1-64)"
IRQS="echo IRQS-\$(awk '/virtio0/ {for (i = 2; i < 6; i++) s += \$i} END {print s}' /proc/interrupts)"
QUEUES="echo NQ-\$(ls -d /sys/block/vda/mq/* | wc -l)-SECTORS-\$(cat /sys/block/vda/size)-SEGS-\$(cat /sys/block/vda/queue/max_segments)"

# 写入、读回、重启后再读回都和镜像一致
expect_data() {
    local sum
    sum="$(image_sum)"
    check "the image has what the guest wrote (guest $(tag SUM 1), image $sum)" \
        test "$(tag SUM 1)" = "$sum"
    check "the guest reads it back (got $(tag READ 1))" test "$(tag READ 1)" = "$sum"
    check "and after a reboot (got $(tag READ 2))" test "$(tag READ 2)" = "$sum"
}

# $1 后端的名字  $2 --device 的值，不含 vhost-user=
data_boot() {
local dev="${2%%,*}" stats="$WORK/stats.txt" msgs irqs kicks

boot_case "$1 + $2：读写、重启后重新交出队列" \
    --cmd "$QUEUES" --cmd "$WRITE" --cmd "$READ" --cmd "$IRQS" \
    --host "$CLIENT $MON 'info pci'" \
    --cmd 'reboot -f' --cmd "$READ" --stop 'poweroff -f' \
    -- "$VMM" --mode linux --smp 4 --mem 512M --mem-backend memfd \
       --device "$dev,vhost-user=$VU${2#"$dev"}" \
       --monitor "$MON" --exit-stats "$stats" --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "$dev: vhost-user back end $VU (pid $BE_PID)"
expect_has "NQ-4-SECTORS-131072"
expect_has "guest requested reset via i8042"
expect_has "guest requested poweroff via ACPI S5"
expect_not "Kernel panic"
expect_not "needs reset"
expect_not "lost the vhost-user back end"
expect_data
irqs="$(tag IRQS 1)"
check "the guest counted $((2 * BLOCKS)) completions (${irqs:-none})" \
    test "${irqs:-0}" -ge $((2 * BLOCKS))
[ "$dev" = virtio-blk-pci ] || return 0

msgs="$(msix_sent)"
kicks="$(stat_col "$stats" virtio-blk-pci.bar0 4)"
printf '   completions %s, VMM-sent MSI-X messages %s, bar0 write exits %s\n' \
    "${irqs:-none}" "${msgs:-none}" "${kicks:-none}"
check "bar0 write exits (${kicks:-none}) below a tenth of the completions" \
    test $(( ${kicks:-1000000} * 10 )) -lt "${irqs:-0}"
case "$2" in
*irqfd=off*) check "every completion was relayed by the VMM (${msgs:-none} messages)" \
                 test "${msgs:-0}" -ge $((2 * BLOCKS)) ;;
*)           check "no MSI-X message went through the VMM (${msgs:-none})" test "${msgs:-x}" = 0 ;;
esac
}

own_tests() {
head1 "自己的后端进程"

local dev
for dev in virtio-blk-pci virtio-blk-pci,irqfd=off virtio-blk-mmio; do
    truncate -s 0 "$IMG"; truncate -s 64M "$IMG"
    start_own --num-queues=4 || { CUR_NAME="start $BACKEND"; CUR_BAD=1; end_case; continue; }
    data_boot vhost-user-blk "$dev"
    # 一个请求的描述符数不能超过 Queue Size，而后端不知道它是多少，只能按最常见的
    # 128 报上限。本 VMM 的环更大，驱动用的就是后端报的值；环是 128 时较新的驱动会
    # 自己截断，报错了也看不出来
    expect_has "SEGS-126"
    check "the back end exits cleanly after the VMM" own_rc
    end_case
done

local before
head -c 1M /dev/urandom > "$IMG"; truncate -s 64M "$IMG"
before="$(image_sum)"
start_own --read-only
boot_case "--read-only：guest 看到只读磁盘，写不进镜像" \
    --cmd 'echo RO-$(cat /sys/block/vda/ro)' \
    --cmd 'dd if=/dev/zero of=/dev/vda bs=4k count=1 oflag=direct 2>/dev/null || echo WRITE-refused' \
    --cmd "$READ" --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --mem-backend memfd \
       --device virtio-blk-pci,vhost-user="$VU" --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "RO-1"
expect_line "WRITE-refused"
check "the guest reads the image" test "$(tag READ 1)" = "$before"
check "the image did not change" test "$(image_sum)" = "$before"
own_rc
end_case
}

# ------------------------------------------------------------------
# 后端被杀：$1 后端的名字。两块盘，另一块由 VMM 自己提供，用来证明别的设备不受影响
kill_boot() {
truncate -s 0 "$WORK/other.img"; truncate -s 1M "$WORK/other.img"
boot_case "$1 被 kill -9：VMM 指名报错，VM 和别的设备继续工作，重启后没有这块盘" \
    --cmd 'dd if=/dev/vda of=/dev/null bs=4k count=1 iflag=direct 2>/dev/null && echo BEFORE-ok' \
    --host "kill -9 $BE_PID; while kill -0 $BE_PID 2>/dev/null; do sleep 0.02; done" \
    --cmd 'dd if=/dev/vda of=/dev/null bs=4k count=1 iflag=direct 2>/dev/null &' \
    --cmd 'dd if=/dev/urandom of=/dev/vdb bs=4k count=8 oflag=direct 2>/dev/null && echo OTHER-ok' \
    --cmd 'reboot -f' \
    --cmd 'echo DISKS-$(ls /sys/block | grep -c "^vd")' \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --smp 2 --mem 256M --mem-backend memfd \
       --device virtio-blk-pci,vhost-user="$VU" \
       --drive id=o,file="$WORK/other.img" --device virtio-blk-pci,drive=o \
       --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_line "BEFORE-ok"
expect_has "virtio-blk-pci: lost the vhost-user back end $VU (pid $BE_PID): it closed the connection"
expect_has "device needs reset: the vhost-user back end is gone"
expect_line "OTHER-ok"
expect_has "FEATURES_OK refused: the vhost-user back end $VU is gone"
expect_has "DISKS-1"
expect_not "Kernel panic"
BE_PID=""
end_case
}

crash_tests() {
head1 "后端进程崩溃"
truncate -s 64M "$IMG"
start_own && kill_boot vhost-user-blk
wait 2>/dev/null
[ -n "$QSD" ] || return
start_qsd 2 && kill_boot qemu-storage-daemon
}

# ------------------------------------------------------------------
qsd_tests() {
head1 "qemu-storage-daemon 作后端"

if [ -z "$QSD" ]; then
    skip_case "qemu-storage-daemon 用例" "install qemu-storage-daemon"
    return
fi

local dev
for dev in virtio-blk-pci virtio-blk-mmio; do
    truncate -s 0 "$IMG"; truncate -s 64M "$IMG"
    start_qsd 4 || { CUR_NAME="start $QSD"; CUR_BAD=1; end_case; continue; }
    data_boot qemu-storage-daemon "$dev"
    stop_backend
    end_case
done

# 每秒 40 个请求：八个 dd 的请求在重启那一刻一定还有没做完的。guest 用掉的读
# 请求很少，限速不影响启动
truncate -s 0 "$IMG"; head -c 1M /dev/urandom > "$IMG"; truncate -s 64M "$IMG"
start_qsd 2 40
boot_case "重启时有在途请求：先等后端做完再停环，之后磁盘照常" \
    --cmd 'for i in 0 1 2 3 4 5 6 7; do dd if=/dev/vda of=/dev/null bs=64k iflag=direct skip=$((i * 100)) 2>/dev/null & done; echo LOAD-on' \
    --cmd 'reboot -f' \
    --cmd 'echo HEAD-$(dd if=/dev/vda bs=1M count=1 iflag=direct 2>/dev/null | sha256sum | cut -c1-64)' \
    --stop 'poweroff -f' \
    -- "$VMM" -vv --mode linux --smp 2 --mem 256M --mem-backend memfd \
       --device virtio-blk-pci,vhost-user="$VU" --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_line "LOAD-on"
expect_re 'ring [01]: the back end finished the last [0-9]+ requests'
expect_not "needs reset"
expect_not "lost the vhost-user back end"
expect_not "Kernel panic"
expect_not "is not a head"
check "the guest reads the image after the reboot (got $(tag HEAD 1))" \
    test "$(tag HEAD 1)" = "$(head -c 1M "$IMG" | sha256sum | cut -c1-64)"
stop_backend
end_case
}

# ------------------------------------------------------------------
qemu_tests() {
head1 "QEMU 使用自己的后端进程"

if [ -z "$QEMU" ] || [ -z "$BZIMAGE" ]; then
    skip_case "QEMU 用例" "install qemu-system-x86_64 and build the guest bzImage (tools/build_guest_kernel.sh)"
    return
fi

truncate -s 0 "$IMG"; truncate -s 64M "$IMG"
start_own --num-queues=2 || { CUR_NAME="start $BACKEND"; CUR_BAD=1; end_case; return; }
boot_case "QEMU 的 vhost-user-blk-pci：固件和内核先后协商、读写、重启" \
    --cmd "$QUEUES" --cmd "$WRITE" --cmd "$READ" \
    --cmd 'reboot -f' --cmd "$READ" --stop 'poweroff -f' \
    -- "$QEMU" -accel kvm -cpu host -smp 2 -m 512 -nographic -nodefaults -serial stdio \
       -object memory-backend-memfd,id=m,size=512M,share=on -machine q35,memory-backend=m \
       -chardev socket,id=c,path="$VU" -device vhost-user-blk-pci,chardev=c,num-queues=2 \
       -kernel "$BZIMAGE" -initrd "$INITRD" -append "console=ttyS0 panic=-1"
expect_rc 0
expect_has "NQ-2-SECTORS-131072"
expect_not "Kernel panic"
expect_data
check "the back end exits cleanly after QEMU" own_rc
check "the back end reported no error: $(grep -m1 ERR "$BE_LOG")" test -z "$(grep ERR "$BE_LOG")"
end_case
}

auto_tests() {
if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}
truncate -s 64M "$IMG"
cmdline_tests
own_tests
qsd_tests
qemu_tests
crash_tests
}

manual_guide() {
guide "后端在 VMM 里和在另一个进程里：谁花 CPU 时间" \
"mkdir -p build/tmp && truncate -s 256M build/tmp/blk.img
run() {
  rm -f build/tmp/cmp.sock
  python3 tests/guest_shell.py --timeout 180 \\
    --cmd 'dd if=/dev/vda of=/dev/null bs=4k count=50000 iflag=direct' \\
    --host 'for t in /proc/\$VMM_PID/task/*; do echo \$(cat \$t/comm) utime+stime \$(cut -d\" \" -f14,15 \$t/stat); done' \\
    --host 'for p in \$(pgrep vhost-user-blk); do echo back end utime+stime \$(cut -d\" \" -f14,15 /proc/\$p/stat); done' \\
    --stop 'poweroff -f' -- build/vmm --mode linux --mem 256M --mem-backend memfd \"\$@\" \\
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux | grep -aE 'copied|utime'
}
run --drive id=d0,file=build/tmp/blk.img --device virtio-blk-pci,drive=d0
rm -f build/tmp/vu.sock
build/vhost-user-blk --socket-path=build/tmp/vu.sock --blk-file=build/tmp/blk.img &
until [ -S build/tmp/vu.sock ]; do sleep 0.1; done
run --device virtio-blk-pci,vhost-user=build/tmp/vu.sock" \
"第一次：VMM 的 io 线程的 utime+stime 随请求数增长。
第二次：io 线程几乎是 0，同样的开销出现在 back end 那一行，因为处理请求的代码搬到了另一个进程。
吞吐相近：两边跑的是同一份 blk.c，kick 和中断都由内核直接送到"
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
