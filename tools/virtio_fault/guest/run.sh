#!/bin/sh
# run.sh KIND PLAN TRANSPORT [N] — 在 guest 里逐格执行 PLAN：注入开着时做一次管理操作，然后检查设备还能用
#
# PLAN 每行是“编号 操作”。注入的设置由 host 在同步点“编号”上打开，在“编号.off”上关掉。每格的
# 结果写进内核日志，因为只有串口不受挂起和 vsock 重置的影响。一格卡住时内核已经不可信，打出
# 各任务的栈之后立刻重启，由 host 从下一格重新启动。给出 N 时，fail_* 操作只让第 N 次分配失败。
#
# KIND.sh 提供这类设备的三个函数：
#   load_start   在后台开始使用设备，马上返回。数据第一次走完设备时负载创建 /run/load.ready，
#                操作从那以后才开始，否则一次很快的操作会在设备还闲着时就做完
#   load_stop    停下来。返回 0 一切正常，3 设备中途没了，其他值是数据错误
#   check        注入关掉之后，设备能不能正常使用，之前的数据还在不在
# 还可以改变下面这几个的默认值：
DUT_SLOT=last                                   # 被测的是总线上第一个还是最后一个 virtio 设备
OPS_KEEPING_LOAD="none suspend hibernate cpus"       # 做这些操作时负载不应该受影响
before_op() { :; }                              # 注入开着、操作之前要做的事
before_shutdown() { :; }                        # 所有的格都做完、正常关机之前要做的事

HANG_SECONDS=30
LOADS="blkcheck echocheck memcheck kvcheck"     # 负载程序的名字，收到 SIGTERM 就结束

# virtio 9p 驱动不支持挂起，恢复之后共享目录再也没有响应。所以先整个搬进内存，再放开它们
if [ ! -d /run/virtio-fault ]; then
    cp -r "$(dirname "$0")" /run/virtio-fault || exit 1
    cd /run/virtio-fault || exit 1
    exec ./run.sh "$@"
fi
umount /programs /results || exit 1

here=/run/virtio-fault
kind="$1"
plan="$2"
TRANSPORT="$3"                                  # pci | mmio
ONLY_NTH="$4"
export PATH="$here:$PATH"

mount -t debugfs none /sys/kernel/debug 2>/dev/null
echo 15 > /proc/sys/kernel/hung_task_timeout_secs 2>/dev/null
# 测试电源管理的几个阶段时内核默认在每个阶段停 5 秒
echo 0 > /sys/module/suspend/parameters/pm_test_delay 2>/dev/null
# 默认只让不能等待的分配失败，驱动 probe 里的分配几乎都能等待
echo N > /sys/kernel/debug/failslab/ignore-gfp-wait 2>/dev/null
echo N > /sys/kernel/debug/fail_page_alloc/ignore-gfp-wait 2>/dev/null
echo N > /sys/kernel/debug/fail_page_alloc/ignore-gfp-highmem 2>/dev/null

. "$here/$kind.sh"
. "$here/ops.sh"

case "$TRANSPORT" in
pci) PARENT_DRIVER=/sys/bus/pci/drivers/virtio-pci ;;
mmio) PARENT_DRIVER=/sys/bus/platform/drivers/virtio-mmio ;;
esac
# 传输层的设备，virtio 设备是它的子目录
for VDEV_DIR in $(ls -d "$PARENT_DRIVER"/*/virtio* | xargs -n 1 dirname); do
    [ "$DUT_SLOT" = first ] && break
done
PARENT=$(basename "$VDEV_DIR")
VDEV_DIR=$(readlink -f "$VDEV_DIR")
vdev() { basename "$VDEV_DIR"/virtio*; }
DRIVER=$(basename "$(readlink "$VDEV_DIR/$(vdev)/driver")")

for v in /sys/bus/virtio/drivers/9pnet_virtio/virtio*; do
    [ -e "$VDEV_DIR/$(basename "$v")" ] || [ ! -e "$v" ] ||
        basename "$v" > /sys/bus/virtio/drivers/9pnet_virtio/unbind
done

# until_ok CMD...：设备节点在驱动绑定之后才异步出现，内存在 host 下令之后才陆续变化，都没有
# 能等的信号，只能反复看。时限兜住永远不来的情况
until_ok() {
    n=0
    while ! "$@"; do
        [ $n -ge 200 ] && return 1
        n=$((n + 1))
        sleep 0.1
    done
}

start_load() {
    rm -f /run/load.status /run/load.ready
    { "$@"; echo $? > /run/load.status; } &
}

# 提前结束的负载由 load_stop 报告
load_running() {
    while [ ! -e /run/load.ready ] && [ ! -s /run/load.status ]; do sleep 0.02; done
}

wait_load() {
    while [ ! -s /run/load.status ]; do sleep 0.05; done
    return "$(cat /run/load.status)"
}

stop_load() {
    killall -q -TERM $LOADS
    wait_load
}

# 要重复许多遍的操作每一遍调用一次 progress，卡住与否就只看这一遍
progress() { echo "$*" > /run/progress; }

# 等后台的 $1 结束。超过 HANG_SECONDS 没有进展时返回 1
wait_for() {
    n=0
    seen=$(cat /run/progress)
    while [ -d "/proc/$1" ] && [ "$(cut -d' ' -f3 "/proc/$1/stat" 2>/dev/null)" != Z ]; do
        now=$(cat /run/progress)
        [ "$now" = "$seen" ] || n=0
        seen="$now"
        [ "$n" -ge $((HANG_SECONDS * 10)) ] && return 1
        n=$((n + 1))
        sleep 0.1
    done
    return 0
}

log() {
    echo "virtio-fault: $*" > /dev/kmsg
    echo "$*"
}

# 立刻重启，VMM 收到就退出。正常关机要拿设备的锁，这时它多半被卡住或者崩溃的任务占着
stop_guest() {
    sleep 1                                     # 让串口和 vsock 把前面的输出送完，没有能等的信号
    echo b > /proc/sysrq-trigger
    sleep 100
}

hang() {
    log "not ok $id $op: $1 did not finish in $HANG_SECONDS s"
    echo w > /proc/sysrq-trigger
    # 能被信号打断的等待不算 blocked，负载的线程单独打印
    for t in $(pidof $LOADS | xargs -n 1 -I{} sh -c 'ls -d /proc/{}/task/*'); do
        { echo "$t $(cat "$t/comm") $(cut -d' ' -f3 "$t/stat")"; cat "$t/stack"; }
    done > /dev/kmsg
    stop_guest
}

# guarded WHAT CMD...：在后台执行，卡住时整个结束。返回 CMD 的退出码
guarded() {
    what="$1"
    shift
    progress start
    "$@" &
    wait_for $! || hang "$what"
    wait $!
}

cell() {
    log "cell $id $op"
    if ! load_start; then
        log "not ok $id $op: the load does not start"
        failed=1
        return
    fi
    guarded "starting the load" load_running
    grun-sync "$id"
    before_op
    guarded "$op" "op_$op"
    rc=$?
    guarded "stopping the load" load_stop
    load=$?
    # 注入停止之后设备要能重新使用
    grun-sync "$id.off"
    if [ $rc != 0 ]; then
        log "not ok $id $op: the operation failed with $rc"
    elif ! op_allows "$load"; then
        log "not ok $id $op: the load ended with $load"
    elif ! guarded "using the device again" check; then
        log "not ok $id $op: the device does not work afterwards"
    else
        log "ok $id $op"
        return
    fi
    failed=1
}

# 编译时开了 gcov 的内核：把各个目标文件的执行次数经标准输出交给 host。内核给的是伪文件，长度
# 都是 0，先复制成普通文件
report_coverage() {
    [ -d /sys/kernel/debug/gcov ] || return
    (cd /sys/kernel/debug/gcov && find . -name '*.gcda') | while read -r f; do
        mkdir -p "/run/gcov/$(dirname "$f")"
        cat "/sys/kernel/debug/gcov/$f" > "/run/gcov/$f"
    done
    echo "gcov begin"
    tar -C /run/gcov -cz . | base64
    echo "gcov end"
}

# 内核出过 oops（taint 的 D 位）或者踩过内存（B 位，KASAN 报告时也置上）之后，下一格的结果可能
# 只是余波。到此为止，剩下的格由 host 换一个 guest 接着做
kernel_damaged() { [ $(($(cat /proc/sys/kernel/tainted) & (1 << 7 | 1 << 5))) != 0 ]; }

failed=0
while read -r id op; do
    cell
    kernel_damaged && break
done < "$plan"
report_coverage
! kernel_damaged || stop_guest
before_shutdown
exit $failed
