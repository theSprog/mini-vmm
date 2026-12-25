# ops.sh — 每个 op_NAME 是一次管理操作，做完之后设备应该回到原来的状态，由 run.sh 读入
#
# 都是系统管理员日常会做的事，设备和驱动都要能承受正在进行的请求。返回非 0 表示操作本身没有
# 做成。op_allows LOAD 说明负载以退出码 LOAD 结束算不算正常。

bus_write() { echo "$1" > "$2"; }

op_none() { sleep 1; }

op_rebind() {
    v=$(vdev)
    bus_write "$v" "/sys/bus/virtio/drivers/$DRIVER/unbind" &&
        bus_write "$v" "/sys/bus/virtio/drivers/$DRIVER/bind"
}

op_transport_rebind() {
    bus_write "$PARENT" "$PARENT_DRIVER/unbind" && bus_write "$PARENT" "$PARENT_DRIVER/bind"
}

op_replug() {
    echo 1 > "$VDEV_DIR/remove"
    echo 1 > /sys/bus/pci/rescan
    [ -e "$VDEV_DIR/$(vdev)/driver" ]
}

op_suspend() {
    echo devices > /sys/power/pm_test && echo mem > /sys/power/state
}

op_hibernate() {
    echo devices > /sys/power/pm_test && echo disk > /sys/power/state
}

# 除 0 号外的 CPU 逐个下线再上线：中断换到别的 CPU 上，块设备的队列要先排空，驱动登记的回调
# 被调用
op_cpus() {
    for c in /sys/devices/system/cpu/cpu[1-9]*; do
        echo 0 > "$c/online" && echo 1 > "$c/online" || return 1
    done
}

bound() { [ -e "$VDEV_DIR/$(vdev)/driver" ]; }

# fail_nth N FILE TEXT：往 FILE 写 TEXT，途中的第 N 次内存分配失败。打印还剩几次没有用上，0 表示
# 失败过了。写 fail-nth 和写 FILE 必须是同一个进程，echo 是 shell 内建
fail_nth() {
    sh -c '{ echo "$1" > /proc/self/fail-nth; echo "$3" > "$2"; } 2>/dev/null
           read -r left < /proc/self/fail-nth; echo "${left:-0}"' sh "$@"
}

# 哪些分配会失败：limit_failures require F 只算调用栈经过函数 F 的，reject F 不算经过它的，
# all 取消限制。F 要真的留在栈上，最后一句是尾调用的函数不会
limit_failures() {
    case "$1" in
    all) set -- require 0 0xffffffffffffffff; limit_failures none ;;
    none) set -- reject 0 0 ;;
    *) set -- "$1" $(sort /proc/kallsyms | awk -v f="$2" '
           found && $1 != at { print "0x" $1; exit }
           $3 == f { at = $1; found = 1; print "0x" $1 }') ;;
    esac
    [ $# = 3 ] || return 1
    for d in failslab fail_page_alloc; do
        echo "$2" > "/sys/kernel/debug/$d/$1-start" &&
            echo "$3" > "/sys/kernel/debug/$d/$1-end" || return 1
    done
}

# 从第 $ONLY_NTH 次开始，没有指定就是第 1 次。平时只打印是第几次，因为一份调用栈有上百行，几百次
# 失败全打印出来，时间都花在串口上；只做一次时内核才打印栈
start_failing() {
    n=1
    verbose=0
    [ -z "$ONLY_NTH" ] || { n=$ONLY_NTH; verbose=2; }
    echo $verbose > /sys/kernel/debug/failslab/verbose
    echo $verbose > /sys/kernel/debug/fail_page_alloc/verbose
}

# next_failure LEFT：LEFT 是 fail_nth 打印的。还有下一次就返回 0
next_failure() {
    [ "$1" = 0 ] && [ -z "$ONLY_NTH" ] || return 1
    n=$((n + 1))
}

# exhausted BYTES FILE TEXT：往 FILE 写 TEXT，途中申请到 BYTES 字节之后，所有的分配都失败。单独
# 一次失败常常被重试掩盖过去，例如申请不到 MSI-X 中断时驱动改用 INTx
exhausted() {
    for d in failslab fail_page_alloc; do
        (cd /sys/kernel/debug/$d && echo "$1" > space && echo -1 > times && echo Y > task-filter &&
            echo 100 > probability) || return 1
    done
    sh -c 'echo 1 > /proc/self/make-it-fail; echo "$2" > "$1"' sh "$2" "$3" 2>/dev/null
    echo 0 > /sys/kernel/debug/failslab/probability
    echo 0 > /sys/kernel/debug/fail_page_alloc/probability
}

# failures FILE TEXT RECOVER F：反复往 FILE 写命令 TEXT 的输出，每次让途中不同的分配失败，之后执行
# RECOVER。F 是真正要看的那个内核函数，用尽内存只在它里面，否则连打开 FILE 都不会成功
failures() {
    start_failing
    while :; do
        progress $n
        echo "virtio-fault: allocation $n" > /dev/kmsg
        left=$(fail_nth $n "$1" "$($2)")
        "$3" || return 1
        next_failure "$left" || break
    done
    echo "# $n allocations tried"
    [ -z "$ONLY_NTH" ] || return 0
    limit_failures require "$4" || return 1
    for bytes in 0 1000 4000 16000 64000; do
        progress "after $bytes"
        echo "virtio-fault: no memory after $bytes bytes" > /dev/kmsg
        exhausted $bytes "$1" "$($2)" && "$3" || return 1
    done
}

# 绑定驱动时申请不到内存。驱动可以绑不上，但要收拾干净，之后能正常绑上。
# 失败之后从传输层重新绑定，因为 Linux 只在登记 virtio 设备时复位它：直接再写一次 bind，
# 驱动会在 FAILED 还置着的设备上初始化，规范允许设备从此不理它。重新验证的办法是把那一步换成
# 对 $DRIVER/bind 的写，看 fail_alloc 会不会卡住
bound_again() {
    bound || op_transport_rebind || return 1
    v=$(vdev)
    bus_write "$v" "/sys/bus/virtio/drivers/$DRIVER/unbind"
}

op_fail_alloc() {
    # 内核不检查 /proc/irq 里的文件有没有建成，删除时会为此告警，和 virtio 无关
    limit_failures all && limit_failures reject register_irq_proc || return 1
    v=$(vdev)
    bus_write "$v" "/sys/bus/virtio/drivers/$DRIVER/unbind" || return 1
    failures "/sys/bus/virtio/drivers/$DRIVER/bind" vdev bound_again device_driver_attach &&
        bus_write "$(vdev)" "/sys/bus/virtio/drivers/$DRIVER/bind"
}

# 被测驱动的 restore 回调。只让它里面的分配失败，别的设备要好好的，运行器自己也用着一个
restore_function() {
    case "$DRIVER" in
    virtio_blk) echo virtblk_restore ;;
    virtio_scsi) echo virtscsi_restore ;;
    virtio_net) echo virtnet_restore ;;
    virtio_console) echo virtcons_restore ;;
    virtio_rng) echo virtrng_restore ;;
    virtio_balloon) echo virtballoon_restore ;;
    virtio_pmem) echo virtio_pmem_restore ;;
    virtio_kv) echo kv_restore ;;
    vmw_vsock_virtio_transport) echo virtio_vsock_restore ;;
    esac
}

# 恢复时申请不到内存。设备恢复不了可以，解绑再绑定之后要能用
op_fail_restore() {
    echo devices > /sys/power/pm_test
    # 设备在写 state 的这个进程里逐个恢复，failslab 才管得到
    echo 0 > /sys/power/pm_async
    limit_failures all && limit_failures reject register_irq_proc &&
        limit_failures require "$(restore_function)" &&
        failures /sys/power/state "echo mem" op_rebind "$(restore_function)" || return 1
    echo 1 > /sys/power/pm_async
}

# 3 表示设备在负载进行中消失了
op_allows() {
    [ "$1" = 0 ] && return
    case " $OPS_KEEPING_LOAD " in
    *" $op "*) return 1 ;;
    esac
    [ "$1" = 3 ]
}
