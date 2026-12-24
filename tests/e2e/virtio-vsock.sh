#!/usr/bin/env bash
# tests/e2e/virtio-vsock.sh — 里程碑 virtio-vsock 的验收
#
#   没改过的 Linux AF_VSOCK 和 virtio transport，guest 里用普通的 socket API：
#     guest 和 host 互相发起连接，两个方向同时传随机数据，比对哈希；没有人监听时被拒绝
#     流控：一个连接的 host 一端只发不收，停下的只有它自己，别的连接照样能用，之后一个
#       字节也不少
#     资源：几百个连接、两边的进程被杀掉、达到连接数上限、连着时整机复位，之后设备里没
#       有剩下的连接，VMM 打开的 fd 数和开始时相同，对方都看到连接关闭
#     PCI 与 MMIO，split 与 packed virtqueue
#
# 用法：
#   ./tests/e2e/virtio-vsock.sh       全部
#   ./tests/e2e/virtio-vsock.sh -a    只跑自动用例
#   ./tests/e2e/virtio-vsock.sh -m    只看人工指引
#
# 包头的每个字段、额度的计算和回绕、协议错误、超时由单元测试 virtio_vsock_test 验证；
# 和 unix socket 之间的握手、关闭由 vsock_uds_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"
PEER="python3 $ROOT/tests/vsock_peer.py"
XFER=4194304
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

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

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"
local K=(--initrd "$INITRD" "$VMLINUX") cid

for cid in 2 4294967295; do
    run_case "guest-cid=$cid 是保留的" \
        "$VMM" --mode linux --device virtio-vsock-pci,guest-cid=$cid,uds-path="$WORK/c" "${K[@]}"
    expect_rc 1
    expect_has "property 'guest-cid' must be an integer in 3..4294967294"
    end_case
done

run_case "两个属性都必须写" \
    "$VMM" --mode linux --device virtio-vsock-pci,guest-cid=3 "${K[@]}"
expect_rc 1
expect_has "missing property 'uds-path'"
end_case

run_case "uds-path 后面要放得下 _<端口>" \
    "$VMM" --mode linux --device virtio-vsock-pci,guest-cid=3,uds-path="/tmp/$(printf 'a%.0s' {1..100})" "${K[@]}"
expect_rc 1
expect_has "uds-path must be 1 to 96 bytes"
end_case

echo keep > "$WORK/file"
run_case "uds-path 是普通文件时不覆盖它" \
    "$VMM" --mode linux --device virtio-vsock-pci,guest-cid=3,uds-path="$WORK/file" "${K[@]}"
expect_rc 1
expect_has "exists and is not a socket"
[ "$(cat "$WORK/file" 2>/dev/null)" = keep ] || { echo "   the file was changed"; CUR_BAD=1; }
end_case
}

# ------------------------------------------------------------------
# 等后台的对端在日志 $1 里写出 $2。上限 20 秒只兜底对端卡住
wait_log() { echo "for i in \$(seq 200); do grep -q '$2' $1 && break; sleep 0.1; done; cat $1"; }

# 在后台启动对端（日志在 $1），等它建好监听 socket $2。serve 和 hold-in 用
start_server() {
    local log="$1" sock="$2"
    shift 2
    echo "rm -f $sock; $PEER $* > $log 2>&1 & until [ -S $sock ]; do sleep 0.05; done"
}

# 等设备里没有连接，再报 VMM 打开的 fd 数。关闭一个连接要两边各说一次，进程退出时还没有
# 做完；做完的标志是连接数为 0。上限 10 秒只兜底泄漏
count_fds() {
    echo "for i in \$(seq 100); do $CLIENT $1 'info vsock' > $WORK/info; grep -q 'connections 0,' $WORK/info && break; sleep 0.1; done; cat $WORK/info; echo FDS-$2-\$(ls /proc/\$VMM_PID/fd | wc -l)"
}

# 两个方向各发起一次连接，每次双向同时传。结果在 STEPS 里。监听的一方放在子 shell 里，不
# 成为登录 shell 的后台任务：那样它结束时 shell 会多打一个提示符，后面的步骤就提前了
transfer_steps() {
    local sock="$1" dir="$2"
    STEPS=(
        --cmd "dmesg -n 1; head -c $XFER /dev/urandom > /tmp/up; echo UP-\$(sha256sum < /tmp/up | cut -c1-64)"
        --cmd "( (vsock listen 5001 < /tmp/up > /tmp/down1; touch /tmp/done1) & )"
        --host "$PEER connect $sock 5001 --send $WORK/down --recv $dir/up1"
        --cmd "until [ -e /tmp/done1 ]; do usleep 10000; done; echo DOWN1-\$(sha256sum < /tmp/down1 | cut -c1-64)"
        --host "$(start_server "$dir/serve.log" "${sock}_5000" serve "$sock" 5000 --send "$WORK/down" --recv "$dir/up2")"
        --cmd "vsock connect 2 5000 < /tmp/up > /tmp/down2; echo CONNECT-RC-\$?; echo DOWN2-\$(sha256sum < /tmp/down2 | cut -c1-64)"
        --host "$(wait_log "$dir/serve.log" PEER-RECV)"
    )
}

check_transfer() {
    local dir="$1" want
    want="$(sha_of "$WORK/down")"
    expect_line "DOWN1-$want"
    expect_line "DOWN2-$want"
    expect_line "UP-$(sha_of "$dir/up1")"
    expect_line "UP-$(sha_of "$dir/up2")"
    expect_line "CONNECT-RC-0"
}

# ------------------------------------------------------------------
pci_tests() {
local d="$WORK/pci" s="$WORK/pci/v" m="$WORK/pci/mon" base

head1 "virtio-vsock-pci"
mkdir "$d"
transfer_steps "$s" "$d"
boot "${STEPS[@]}" \
    --cmd "vsock connect 2 9999 < /dev/null; echo NOBODY-RC-\$?; vsock connect 9 5000 < /dev/null; echo OTHER-CID-RC-\$?" \
    --host "$PEER connect $s 9999 --once" \
    --cmd "vsock echo 80 &" \
    --host "$PEER stall $s 80" \
    --host "$(count_fds "$m" base)" \
    --host "$PEER churn $s 80 500" \
    --host "$(start_server "$d/in.log" "${s}_5002" hold-in "$s" 5002 50)" \
    --host "$PEER hold-out $s 80 50 > $d/out.log 2>&1 & $(wait_log "$d/out.log" HOLDING)" \
    --cmd "vsock hold 2 5002 50 > /tmp/h & until grep held /tmp/h; do usleep 10000; done; killall -9 vsock; wait" \
    --host "$(wait_log "$d/in.log" RELEASED); $(wait_log "$d/out.log" RELEASED); $(count_fds "$m" killed)" \
    --host "$(start_server "$d/many.log" "${s}_5003" hold-in "$s" 5003 256)" \
    --cmd "vsock hold 2 5003 300; echo LIMIT-RC-\$?" \
    --host "$(wait_log "$d/many.log" RELEASED); $(count_fds "$m" limit)" \
    --host "$(start_server "$d/in2.log" "${s}_5004" hold-in "$s" 5004 20)" \
    --cmd "vsock echo 80 & vsock hold 2 5004 20 > /tmp/h & until grep held /tmp/h; do usleep 10000; done" \
    --host "$PEER hold-out $s 80 20 > $d/out2.log 2>&1 & $(wait_log "$d/out2.log" HOLDING)" \
    --cmd "reboot -f" \
    --cmd "vsock echo 80 &" \
    --host "sed s/^/IN2-/ $d/in2.log; sed s/^/OUT2-/ $d/out2.log; $(count_fds "$m" rebooted)" \
    --host "$PEER churn $s 80 40 | sed s/^/AGAIN-/" \
    --stop "poweroff -f" \
    -- "$VMM" --mode linux --mem 512M --smp 2 --monitor "$m" \
       --device virtio-vsock-pci,guest-cid=42,uds-path="$s" --initrd "$INITRD" "$VMLINUX"

check_case "guest 和 host 互相发起连接，两个方向同时传 4 MiB"
expect_rc 0
expect_has "virtio-vsock-pci: guest CID 42, host side at $s"
check_transfer "$d"
expect_not "Kernel panic"
end_case

check_case "没有人监听的端口、别的 CID：连接被拒绝"
expect_has "vsock: connect: Connection reset by peer"
expect_line "NOBODY-RC-1"
expect_line "OTHER-CID-RC-1"
expect_line "PEER-REFUSED"
end_case

check_case "流控：一个连接停住时别的连接照样能用，停住的数据一个字节也不少"
expect_re '^PEER-STALL after [0-9]+ KiB'
expect_line "PEER-OTHER works"
expect_line "PEER-DRAINED intact"
end_case

base="$(printf '%s\n' "$CUR_OUT" | sed -n 's/^FDS-base-//p')"
check_case "500 个连接、两边各 50 个连接时 guest 的进程被杀掉：没有剩下连接和 fd"
expect_line "PEER-CHURN 500 connections, 0 bad"
expect_re '^FDS-base-[0-9]+'
expect_line "FDS-killed-$base"
end_case

check_case "连接数上限：第 257 个被拒绝，前面的关闭之后全部收回"
expect_line "held 256"
expect_line "LIMIT-RC-1"
expect_line "FDS-limit-$base"
end_case

check_case "连着时整机复位：对方都看到关闭，没有剩下连接和 fd，新的连接正常"
expect_line "IN2-PEER-RELEASED 20"
expect_line "OUT2-PEER-RELEASED 20"
expect_line "FDS-rebooted-$base"
expect_line "AGAIN-PEER-CHURN 40 connections, 0 bad"
end_case

check_case "VMM 退出时删除 socket 文件"
[ ! -e "$s" ] || { echo "   $s still exists"; CUR_BAD=1; }
end_case
}

mmio_tests() {
local d="$WORK/mmio" s="$WORK/mmio/v"

head1 "virtio-vsock-mmio"
mkdir "$d"
transfer_steps "$s" "$d"
boot "${STEPS[@]}" \
    --cmd "vsock echo 80 &" \
    --host "$PEER stall $s 80" \
    --stop "poweroff -f" \
    -- "$VMM" --mode linux --mem 512M \
       --device virtio-vsock-mmio,guest-cid=43,uds-path="$s",packed=on --initrd "$INITRD" "$VMLINUX"
check_case "MMIO transport 和 packed virtqueue：双向传输和流控"
expect_rc 0
check_transfer "$d"
expect_line "PEER-OTHER works"
expect_line "PEER-DRAINED intact"
expect_not "Kernel panic"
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
head -c "$XFER" /dev/urandom > "$WORK/down"
pci_tests
mmio_tests
}

manual_guide() {
guide "guest 没有网卡时从 host 进去" \
"./build/vmm --mode linux --mem 512M --device virtio-vsock-pci,guest-cid=3,uds-path=/tmp/v.sock --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
    在 guest 里：vsock listen 5000
    在 host 上：socat - UNIX-CONNECT:/tmp/v.sock，然后输入 CONNECT 5000" \
"host 收到 OK <端口号>，之后两边输入的内容出现在对方那里；host 一侧按 Ctrl-D，guest 的命令结束"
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
