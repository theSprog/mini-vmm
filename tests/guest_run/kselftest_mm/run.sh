#!/bin/sh
# 在 guest 里跑，当前目录是编好的 kselftest。输出 KTAP，每个程序一个用例。
#
# mremap_dontunmap 在后台一轮接一轮地跑，让两个同步点上的事件发生时有进程正在搬移映射
# 并核对内容；其余用例在两个点之间跑。需要比 guest 内存还大的映射的子用例在基线里就
# 失败，对比时不算。

n=0
failed=0

report() {   # report NAME STATUS
    n=$((n + 1))
    case $2 in
    0) echo "ok $n $1" ;;
    4) echo "ok $n $1 # SKIP" ;;
    *) echo "not ok $n $1 # exit $2"; failed=1 ;;
    esac
}

run() {   # run NAME CMD...
    name=$1
    shift
    "$@" > /tmp/out 2>&1
    status=$?
    sed 's/^/# /' /tmp/out
    report "$name" "$status"
}

# 跑到看见 /tmp/stop 为止，至少一轮；任何一轮失败就停下并返回它的状态
stress() {
    while :; do
        ./mremap_dontunmap > /tmp/stress.log 2>&1 || return
        [ ! -e /tmp/stop ] || return 0
    done
}

echo "TAP version 13"
stress &
stress_pid=$!

grun-sync shrink || exit
run mremap_test ./mremap_test
run madv_populate ./madv_populate
grun-sync grow || exit

: > /tmp/stop
wait "$stress_pid"
status=$?
[ "$status" -eq 0 ] || sed 's/^/# /' /tmp/stress.log
report mremap_dontunmap "$status"
echo "1..$n"
exit "$failed"
