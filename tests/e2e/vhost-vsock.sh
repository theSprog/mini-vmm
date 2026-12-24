#!/usr/bin/env bash
# tests/e2e/vhost-vsock.sh — 里程碑 vhost-vsock 的验收
#
#   同一组步骤分别用 vhost=off（本进程处理，host 一侧是 unix socket）和 vhost=on（host 内核
#   处理，host 一侧是 AF_VSOCK socket）跑：guest 里的命令一个字都不改，看到的设备相同，数
#   据完整；vhost=on 时 VMM 的 I/O 线程不为传输醒来，也不自己发中断
#   vhost=on 特有的：SOCK_SEQPACKET 保留记录边界；同一个 CID 只能有一台 guest；几百个连
#   接、进程被杀、连着时整机复位之后对方都看到连接关闭，新的连接正常
#   PCI 与 MMIO，以及关掉 irqfd 和 ioeventfd
#
# 用法：
#   ./tests/e2e/vhost-vsock.sh       全部
#   ./tests/e2e/vhost-vsock.sh -a    只跑自动用例
#   ./tests/e2e/vhost-vsock.sh -m    只看人工指引
#
# 交给内核的参数、复位时换实例的次序、环坏掉之后的处理由单元测试 vhost_vsock_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"
PEER="python3 $ROOT/tests/vsock_peer.py"
XFER=4194304
BULK_MIB=64
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# CID 和 AF_VSOCK 的端口号整台 host 共用，按进程号取，同时跑的几份才不会撞上
CID=$((1000000 + $$))
PORT=$((1000000 + $$ * 10))

BOOT_OUT=""
BOOT_RC=0

boot() {
    BOOT_OUT="$(python3 "$GUEST_SHELL" --timeout 150 "$@" 2>&1)"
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

fail_case() {
    printf '   %sFAIL%s %s\n' "$C_RED" "$C_RST" "$1"
    CUR_BAD=1
}

# 等后台的对端在日志 $1 里写出 $2。上限 20 秒只兜底对端卡住
wait_log() { echo "for i in \$(seq 200); do grep -q '$2' $1 && break; sleep 0.1; done; cat $1"; }

# 在后台启动对端（日志在 $1），等它开始监听。serve 和 hold-in 用
start_server() {
    local log="$1"
    shift
    echo "$PEER $* > $log 2>&1 & $(wait_log "$log" PEER-LISTENING)"
}

# VMM 的 I/O 线程（名字是 io）主动睡下的次数，也就是被唤醒的次数
IO_WAKEUPS='$(awk "/^voluntary/{print \$2}" $(dirname $(grep -lx io /proc/$VMM_PID/task/*/comm))/status)'

# 两种实现跑同一组步骤，$2 是 host 一侧的地址，$3 是设备参数。结果在 BOOT_OUT 里
run_guest() {
    local d="$WORK/$1" addr="$2" dev="$3"

    shift 3
    mkdir "$d"
    boot --cmd "dmesg -n 1; cat /sys/bus/virtio/devices/virtio0/device /sys/bus/virtio/devices/virtio0/features | sed s/^/DEV-/" \
        --cmd "head -c $XFER /dev/urandom > /tmp/up; echo UP-\$(sha256sum < /tmp/up | cut -c1-64)" \
        --cmd "( (vsock listen 5001 < /tmp/up > /tmp/down1; touch /tmp/done1) & )" \
        --host "$PEER connect $addr 5001 --send $WORK/down --recv $d/up1" \
        --cmd "until [ -e /tmp/done1 ]; do usleep 10000; done; echo DOWN1-\$(sha256sum < /tmp/down1 | cut -c1-64)" \
        --host "$(start_server "$d/serve.log" serve "$addr" "$PORT" --send "$WORK/down" --recv "$d/up2")" \
        --cmd "vsock connect 2 $PORT < /tmp/up > /tmp/down2; echo CONNECT-RC-\$?; echo DOWN2-\$(sha256sum < /tmp/down2 | cut -c1-64)" \
        --host "$(wait_log "$d/serve.log" PEER-RECV)" \
        --cmd "vsock connect 2 $((PORT + 9)) < /dev/null; echo NOBODY-RC-\$?" \
        "$@" \
        --stop "poweroff -f" \
        -- "$VMM" --mode linux --mem 512M --smp 2 --monitor "$d/mon" \
           --device "$dev,guest-cid=$CID" --initrd "$INITRD" "$VMLINUX"
}

check_transfer() {
    local d="$WORK/$1" want
    want="$(sha_of "$WORK/down")"
    expect_line "DOWN1-$want"
    expect_line "DOWN2-$want"
    expect_line "UP-$(sha_of "$d/up1")"
    expect_line "UP-$(sha_of "$d/up2")"
    expect_line "CONNECT-RC-0"
}

# 从 host 往 guest 传 $BULK_MIB MiB，前后各记一次 I/O 线程的唤醒次数。结果留在 STEPS 里
bulk_steps() {
    STEPS=(
        --cmd "( (vsock listen 5010 < /dev/null | wc -c > /tmp/bulk; touch /tmp/done2) & )"
        --host "echo IO-BEFORE-$IO_WAKEUPS; $PEER connect $1 5010 --send $WORK/bulk; echo IO-AFTER-$IO_WAKEUPS"
        --cmd "until [ -e /tmp/done2 ]; do usleep 10000; done; echo BULK-\$(cat /tmp/bulk)"
        --host "$CLIENT $WORK/$2/mon 'info vsock' 'info pci'"
    )
}

value() { printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n "s/^$1-//p" | tail -n1; }
io_delta() { echo $(($(value IO-AFTER) - $(value IO-BEFORE))); }

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"
local K=(--initrd "$INITRD" "$VMLINUX")

run_case "vhost=on 时没有 uds-path" \
    "$VMM" --mode linux --device virtio-vsock-pci,guest-cid=3,vhost=on,uds-path="$WORK/c" "${K[@]}"
expect_rc 1
expect_has "uds-path= does not apply with vhost=on"
end_case

run_case "vhost=on 不能和 packed=on 一起用" \
    "$VMM" --mode linux --device virtio-vsock-pci,guest-cid=3,vhost=on,packed=on "${K[@]}"
expect_rc 1
expect_has "vhost-vsock only implements split virtqueues"
end_case
}

# ------------------------------------------------------------------
compare_tests() {
local off_dev off_io on_dev on_io

head1 "同一组步骤，vhost=off 与 vhost=on"
bulk_steps "$WORK/v" off
run_guest off "$WORK/v" "virtio-vsock-pci,uds-path=$WORK/v" "${STEPS[@]}"
off_dev="$(value DEV)"
off_io="$(io_delta)"
check_case "vhost=off：双向传输完整"
expect_rc 0
check_transfer off
expect_line "NOBODY-RC-1"
expect_line "BULK-$((BULK_MIB << 20))"
end_case

bulk_steps "cid:$CID" on
run_guest on "cid:$CID" virtio-vsock-pci,vhost=on "${STEPS[@]}"
on_dev="$(value DEV)"
on_io="$(io_delta)"
check_case "vhost=on：同样的 guest 命令，host 一侧换成 AF_VSOCK socket，双向传输完整，没人监听时被拒绝"
expect_rc 0
expect_has "guest CID $CID, packets handled by vhost-vsock"
check_transfer on
expect_has "vsock: connect: Connection reset by peer"
expect_line "NOBODY-RC-1"
expect_line "BULK-$((BULK_MIB << 20))"
expect_has "virtio-vsock-pci: guest-cid $CID, handled by vhost-vsock"
expect_not "Kernel panic"
end_case

# feature 按位排成一行，第 1 位（从 0 数）是 SEQPACKET，只有内核实现了它
check_case "guest 协商到的 feature 只差 SEQPACKET 一位"
[ -n "$off_dev" ] && [ "${off_dev:0:1}0${off_dev:2}" = "${on_dev:0:1}0${on_dev:2}" ] ||
    fail_case "vhost=off $off_dev, vhost=on $on_dev"
[ "${off_dev:1:1}${on_dev:1:1}" = 01 ] || fail_case "SEQPACKET: vhost=off $off_dev, vhost=on $on_dev"
end_case

# 用户态实现每批包、每次补 buffer 都要醒，这里只要求十倍
check_case "传 $BULK_MIB MiB 期间 I/O 线程醒来 $on_io 次（vhost=off 时 $off_io 次），中断全部由 KVM 直接注入"
[ $((on_io * 10)) -lt "$off_io" ] || fail_case "want $on_io * 10 < $off_io"
expect_re "virtio-vsock-pci: MSI-X .*messages sent 0"
end_case
}

# ------------------------------------------------------------------
vhost_tests() {
local d="$WORK/more" a="cid:$CID" fds="echo FDS-\$(ls /proc/\$VMM_PID/fd | wc -l)"

head1 "vhost=on：连接的数量和生命周期"
run_guest more "$a" virtio-vsock-pci,vhost=on \
    --cmd "vsock echo 80 & vsock echo-records 81 &" \
    --host "$PEER stall $a 80" \
    --host "$PEER records $a 81 300" \
    --host "$fds; $PEER churn $a 80 500" \
    --host "$VMM --mode linux --device virtio-vsock-pci,guest-cid=$CID,vhost=on --initrd $INITRD $VMLINUX 2>&1 < /dev/null | sed s/^/SECOND-/" \
    --host "$(start_server "$d/in.log" hold-in "$a" $((PORT + 1)) 50)" \
    --host "$PEER hold-out $a 80 50 > $d/out.log 2>&1 & $(wait_log "$d/out.log" HOLDING)" \
    --cmd "vsock hold 2 $((PORT + 1)) 50 > /tmp/h & until grep held /tmp/h; do usleep 10000; done; killall -9 vsock; wait" \
    --host "$(wait_log "$d/in.log" RELEASED); $(wait_log "$d/out.log" RELEASED)" \
    --host "$(start_server "$d/in2.log" hold-in "$a" $((PORT + 2)) 20)" \
    --cmd "vsock echo 80 & vsock hold 2 $((PORT + 2)) 20 > /tmp/h & until grep held /tmp/h; do usleep 10000; done" \
    --host "$PEER hold-out $a 80 20 > $d/out2.log 2>&1 & $(wait_log "$d/out2.log" HOLDING)" \
    --cmd "reboot -f" \
    --cmd "vsock echo 80 &" \
    --host "sed s/^/IN2-/ $d/in2.log; sed s/^/OUT2-/ $d/out2.log; $fds" \
    --host "$PEER churn $a 80 40 | sed s/^/AGAIN-/"

check_case "流控：一个连接停住时别的连接照样能用，停住的数据一个字节也不少"
expect_re '^PEER-STALL after [0-9]+ KiB'
expect_line "PEER-OTHER works"
expect_line "PEER-DRAINED intact"
end_case

check_case "SOCK_SEQPACKET：300 条长度不同的记录，边界和内容都不变"
expect_line "PEER-RECORDS 300, 0 bad"
end_case

check_case "同一个 CID 的第二台 guest 启动报错"
expect_has "guest CID $CID is already in use on this host"
end_case

check_case "500 个连接；两边各 50 个连接时 guest 的进程被杀掉，host 都看到关闭"
expect_line "PEER-CHURN 500 connections, 0 bad"
expect_line "held 50"
expect_line "PEER-RELEASED 50"
[ "$(printf '%s\n' "$CUR_OUT" | tr -d '\r' | grep -cx 'PEER-RELEASED 50')" = 2 ] ||
    fail_case "want both peers released"
end_case

check_case "连着时整机复位：host 都看到关闭，VMM 的 fd 没有变多，新的连接正常"
expect_rc 0
expect_line "IN2-PEER-RELEASED 20"
expect_line "OUT2-PEER-RELEASED 20"
expect_line "AGAIN-PEER-CHURN 40 connections, 0 bad"
[ "$(printf '%s\n' "$CUR_OUT" | tr -d '\r' | grep '^FDS-[0-9]' | sort -u | wc -l)" = 1 ] ||
    fail_case "the number of open files changed"
expect_not "needs reset"
end_case
}

# ------------------------------------------------------------------
variant_tests() {
head1 "别的 transport 和通知路径"
run_guest mmio "cid:$CID" virtio-vsock-mmio,vhost=on
check_case "MMIO transport：双向传输完整"
expect_rc 0
check_transfer mmio
end_case

run_guest slow "cid:$CID" virtio-vsock-pci,vhost=on,irqfd=off,ioeventfd=off
check_case "irqfd=off,ioeventfd=off：通知和中断经过 VMM 中转，双向传输完整"
expect_rc 0
check_transfer slow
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
cmdline_tests
if ! { : <>/dev/vhost-vsock; } 2>/dev/null; then
    skip_case "vhost-vsock 用例" "cannot open /dev/vhost-vsock: load the vhost_vsock module and give this user read-write access"
    return
fi
head -c "$XFER" /dev/urandom > "$WORK/down"
head -c "${BULK_MIB}M" /dev/zero > "$WORK/bulk"
compare_tests
vhost_tests
variant_tests
}

manual_guide() {
guide "host 的程序直接连 guest" \
"./build/vmm --mode linux --mem 512M --device virtio-vsock-pci,guest-cid=42,vhost=on --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
    在 guest 里：vsock listen 5000
    在 host 上：socat - VSOCK-CONNECT:42:5000" \
"两边输入的内容出现在对方那里；guest 里执行 reboot -f 时 socat 报连接被重置"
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
