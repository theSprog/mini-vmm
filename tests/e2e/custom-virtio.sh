#!/usr/bin/env bash
# tests/e2e/custom-virtio.sh — 自己定义的 virtio 设备和它的 Linux 驱动：feature 协商、每种请求、等待和取消、与 host 共用一张表、解绑和模块重载之后状态正确
#
# 用法：./tests/e2e/custom-virtio.sh [-a|-m]
#
# 驱动在 host 上对着本项目钉住的内核现场编译，经共享目录交给 guest。判据是 kv_abi.h 规定的
# 回答，逐行比较；许多线程同时使用时由 kvcheck 自己核对，见它的文件头。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

RUNNER="$ROOT/tools/guest_run/guest_run.py"
W="$ROOT/build/custom-virtio-test"
P="$W/programs"

# program NAME：从 stdin 写一个 guest 里的脚本
program() {
    { printf '#!/bin/sh\n. ./common.sh\n'; cat; } > "$P/$1"
    chmod +x "$P/$1"
}

# start_guest NAME 选项... -- 命令...：结果在 $W/NAME，输出和退出码也留在里面
start_guest() {
    local name="$1"
    shift
    python3 "$RUNNER" --kernel "$KDIR" --programs "$P" --results "$W/$name" --timeout 60 "$@" \
        > "$W/$name.out" 2>&1 </dev/null
    echo "rc=$?" >> "$W/$name.out"
}

# 给 run_case 用。show NAME：那个 guest 的全部输出，退出码照旧。part NAME TAG：它在 begin TAG 和下一
# 个 begin 之间的输出
show() { sed '$d' "$1.out"; exit "$(sed -n 's/^rc=//p' "$1.out")"; }
part() { sed -n "/^begin $2\$/,/^begin /p" "$1/output.log" | grep -v '^begin '; }
export -f show part

write_programs() {
cat > "$P/common.sh" <<'EOF'
insmod ./virtio_kv.ko || exit 99
begin() { echo "begin $1"; }

# kv 参数...：运行 kvctl，把它的退出码接在输出后面
kv() {
    out=$(./kvctl "$@" 2>&1)
    echo "$out [$?]"
}

# asleep WHERE N：等到 N 个 kvctl 睡在驱动的那个地方。线程睡下没有信号，只能看它的栈，内核打印时
# 跳过调度器自己的函数，所以睡在 completion 上的线程，栈顶就是驱动
asleep() {
    until [ "$(for p in $(pidof kvctl); do head -n 1 /proc/$p/stack 2>/dev/null; done |
               grep -c "$1")" = "$2" ]; do sleep 0.05; done
}
IN_WAIT='\[virtio_kv\]'
FOR_ROOM=wait_woken
EOF

# 两个设备：kv0 是默认的，kv1 两个 feature 都关掉，上限很小
program requests.sh <<'EOF'
begin info
kv info
kv -d /dev/kv1 info
begin basic
kv get color
kv set color red
kv set color green
kv get color
kv set empty ''
kv get empty
kv del color
kv get color
kv del color
kv set color blue
begin compare
kv -i 4 set color grey
kv -i 0 set color grey
kv -i 5 set color white
kv -i 5 del color
kv -i 0 set size 9
kv -i 7 del size
begin list
for k in b a ab z; do ./kvctl set $k 1 > /dev/null; done
kv list
begin large
head -c 4096 /dev/urandom > /run/v
./kvctl set big - < /run/v
./kvctl -r get big | cmp - /run/v && echo same
cat /run/v /run/v | kv set big -
begin limited
kv -d /dev/kv1 set k v
kv -d /dev/kv1 -i 1 set k w
kv -d /dev/kv1 wait k 1
head -c 100 /dev/zero | tr '\0' x | kv -d /dev/kv1 set l -
kv -d /dev/kv1 set m "$(head -c 60 /dev/zero | tr '\0' x)"
kv -d /dev/kv1 set k wwww
kv -d /dev/kv1 list
begin capacity
grun-sync grow
until dmesg | grep -q 'capacity changed'; do sleep 0.05; done
dmesg | grep -o 'capacity changed.*'
kv -d /dev/kv1 info
kv -d /dev/kv1 set m v
begin host
grun-sync host
kv get from-host
kv get color
begin end
EOF

program waits.sh <<'EOF'
begin wake
./kvctl wait door > /run/w & p=$!
asleep $IN_WAIT 1
grun-sync open
wait $p; echo "$(cat /run/w) [$?]"
begin missed
kv wait door 0
begin deleted
./kvctl wait door 1 2> /run/w & p=$!
asleep $IN_WAIT 1
kv set window open
kv del door
wait $p; r=$?; echo "$(cat /run/w) [$r]"
begin signal
./kvctl wait door 2> /run/w & p=$!
asleep $IN_WAIT 1
kill -USR1 $p
wait $p; r=$?; echo "$(cat /run/w) [$r]"
grun-sync signalled

# waits 队列有 64 项，多出来的线程睡在驱动里等空位
many() {
    pids=
    for i in $(seq 70); do ./kvctl wait bell "$1" > /run/w.$i 2>&1 & pids="$pids $!"; done
    asleep $IN_WAIT 64
    asleep $FOR_ROOM 6
}
finish() {
    for p in $pids; do wait $p; echo "exit $?"; done > /run/codes
    sort /run/codes | uniq -c | sed 's/^ *//'
    cat /run/w.* | sort | uniq -c | sed 's/^ *//'
}
begin full
many 0
grun-sync full
kv get window
./kvctl set bell ding
finish
begin full-signal
many 3
kill -USR1 $pids
finish
grun-sync drained
begin full-unbind
many 3
basename /sys/bus/virtio/drivers/virtio_kv/virtio* > /run/id
cat /run/id > /sys/bus/virtio/drivers/virtio_kv/unbind
finish
grun-sync unbound
begin rebind
cat /run/id > /sys/bus/virtio/drivers/virtio_kv/bind
kv get bell
kv set bell dong
kv wait bell 3
begin end
EOF

program reload.sh <<'EOF'
begin open
exec 3< /dev/kv0
rmmod virtio_kv 2>&1 | grep -o 'Resource temporarily unavailable'
v=$(basename /sys/bus/virtio/drivers/virtio_kv/virtio*)
echo $v > /sys/bus/virtio/drivers/virtio_kv/unbind
ls /dev/kv0 2>&1
rmmod virtio_kv 2>&1 | grep -o 'Resource temporarily unavailable'
exec 3<&-
rmmod virtio_kv; echo "[$?]"
cat /sys/bus/virtio/devices/$v/status
begin cycles
for i in $(seq 30); do
    insmod ./virtio_kv.ko && ./kvctl set round $i > /dev/null || echo "round $i failed"
    rmmod virtio_kv
done
insmod ./virtio_kv.ko
kv get round
begin gone
grep -c "$v-requests" /proc/interrupts
rmmod virtio_kv
grep -c "$v-requests" /proc/interrupts
ls /dev/kv* /sys/class/misc/kv* 2>/dev/null | wc -l
grun-sync gone
begin end
EOF

# 每一轮 kvcheck 有几 MiB 的请求经过驱动，漏掉的内存会一直涨上去；第一轮让各种缓存先长到位
program check.sh <<'EOF'
unreclaimable() { sed -n 's/^SUnreclaim: *\([0-9]*\) kB/\1/p' /proc/meminfo; }
./kvcheck verify || exit
before=$(unreclaimable)
for i in 1 2 3 4; do ./kvcheck verify || exit; done
grown=$(($(unreclaimable) - before))
echo "slab grew by $grown kB"
[ $grown -lt 2048 ] && echo "nothing leaks"
timeout -s TERM 3 ./kvcheck load
EOF
}

auto_tests() {
if [ -z "${BZIMAGE:-}" ]; then
    skip_case "custom-virtio" "no guest kernel, build one with tools/build_guest_kernel.sh"
    return
fi
KDIR="$(cd "$(dirname "$BZIMAGE")/../../.." && pwd)"
rm -rf -- "$W"
mkdir -p "$P"

run_case "the driver compiles for the guest kernel without warnings" \
    sh -c '"$1/tools/guest/kv/build.sh" "$2" "$3" && ! grep -i "warning:" "$3/build.log"' \
    sh "$ROOT" "$KDIR" "$P"
expect_rc 0
end_case
[ -f "$P/virtio_kv.ko" ] || return
write_programs

cat > "$W/requests.events" <<'EOF'
grow kv b capacity 33554432
host kv a set from-host hello
host kv a del color
host kv a list
EOF
cat > "$W/waits.events" <<'EOF'
open info kv
open kv a set door open
signalled info kv
full info kv
drained info kv
unbound info kv
EOF
echo "gone info kv" > "$W/reload.events"

start_guest requests --events "$W/requests.events" --device virtio-kv-pci,id=a \
    --device virtio-kv-pci,id=b,wait=off,cas=off,max-value=100,capacity=130 -- ./requests.sh &
start_guest waits --events "$W/waits.events" --device virtio-kv-pci,id=a -- ./waits.sh &
start_guest reload --events "$W/reload.events" --device virtio-kv-pci,id=a -- ./reload.sh &
wait
start_guest check-pci --smp 4 --device virtio-kv-pci,id=a -- ./check.sh &
start_guest check-mmio --smp 4 --device virtio-kv-mmio,id=a -- ./check.sh &
start_guest check-packed --smp 4 --device virtio-kv-pci,id=a,packed=on -- ./check.sh &
wait

# transcript 标题 GUEST TAG：那一段输出和标准输入逐行相同，同步点自己的提示行除外
transcript() {
    local title="$1" want
    want="$(cat)"
    run_case "$title" bash -c 'part "$1" "$2" | grep -v "^guest-run: "' - "$W/$2" "$3"
    check "$(diff <(echo "$want") <(printf '%s\n' "$CUR_OUT"))" [ "$CUR_OUT" = "$want" ]
    end_case
}

# finished GUEST：命令成功，内核没有报告。放在这个 guest 的最后，前面的用例先指出坏在哪一步
finished() {
    run_case "$1: the guest finished and its kernel printed no report" bash -c 'show "$1"' - "$W/$1"
    expect_rc 0
    expect_has "verdict=pass"
    end_case
}

head1 "one request at a time"
transcript "limits and features are what the command line asked for" requests info <<'EOF'
max-key=256 max-value=4096 capacity=1048576 wait=on cas=on [0]
max-key=256 max-value=100 capacity=130 wait=off cas=off [0]
EOF
transcript "SET, GET, DEL; the version goes on over a deleted key" requests basic <<'EOF'
kvctl: NOENT [1]
version=1 [0]
version=2 [0]
version=2 value=green [0]
version=3 [0]
version=3 value= [0]
 [0]
kvctl: NOENT [1]
kvctl: NOENT [1]
version=4 [0]
EOF
transcript "IF_VERSION only acts on the version it names" requests compare <<'EOF'
version=5 [0]
kvctl: MISMATCH version=5 [1]
version=6 [0]
kvctl: MISMATCH version=6 [1]
version=7 [0]
 [0]
EOF
transcript "NEXT walks the keys in byte order" requests list <<'EOF'
a version=9
ab version=10
b version=8
color version=6
empty version=3
z version=11 [0]
EOF
transcript "the largest value arrives intact, a larger one is refused" requests large <<'EOF'
version=12
same
kvctl: no answer: Message too long [3]
EOF
transcript "without the features the driver refuses; a full table keeps what it has" \
    requests limited <<'EOF'
version=1 [0]
kvctl: no answer: Operation not supported [3]
kvctl: no answer: Operation not supported [3]
kvctl: NOSPC [1]
kvctl: NOSPC [1]
version=2 [0]
k version=2 [0]
EOF
transcript "the driver learns of a new capacity" requests capacity <<'EOF'
capacity changed to 33554432 bytes
max-key=256 max-value=100 capacity=33554432 wait=off cas=off [0]
version=3 [0]
EOF
transcript "the guest sees what the host changed" requests host <<'EOF'
version=13 value=hello [0]
kvctl: NOENT [1]
EOF
run_case "the host sees what the guest changed" cat "$W/requests/monitor.log"
expect_has "ab version=10 value=1"
expect_has "from-host version=13 value=hello"
expect_not "color version"
end_case
finished requests

head1 "waiting"
transcript "a change by the host wakes the guest" waits wake <<'EOF'
version=1 value=open [0]
EOF
transcript "a change made before the wait is not missed" waits missed <<'EOF'
version=1 value=open [0]
EOF
transcript "deleting the key ends the wait, writing another key does not" waits deleted <<'EOF'
version=2 [0]
 [0]
kvctl: NOENT [1]
EOF
transcript "a signal ends the wait" waits signal <<'EOF'
kvctl: no answer: Interrupted system call [3]
EOF
transcript "more waits than the queue holds: other requests go through, one change ends all" \
    waits full <<'EOF'
version=2 value=open [0]
version=3
70 exit 0
70 version=3 value=ding
EOF
transcript "signals end the waits in the queue and those still waiting for room" \
    waits full-signal <<'EOF'
70 exit 3
70 kvctl: no answer: Interrupted system call
EOF
transcript "unbinding the driver ends both kinds" waits full-unbind <<'EOF'
70 exit 3
70 kvctl: no answer: No such device
EOF
transcript "the table outlives the driver" waits rebind <<'EOF'
version=3 value=ding [0]
version=4 [0]
version=4 value=dong [0]
EOF
run_case "the host saw the waits come and go" \
    sh -c 'sed -n "s/.* waits //p" "$1" | xargs' sh "$W/waits/monitor.log"
expect_line "1 0 64 0 0"
end_case
finished waits

head1 "the driver goes away and comes back"
transcript "an open file keeps the module, not the device" reload open <<'EOF'
Resource temporarily unavailable
ls: /dev/kv0: No such file or directory
Resource temporarily unavailable
[0]
0x00000001
EOF
transcript "30 times loaded, used and unloaded" reload cycles <<'EOF'
version=30 value=30 [0]
EOF
transcript "unloading gives back the interrupts and the device node" reload gone <<'EOF'
1
0
0
EOF
finished reload

head1 "many threads at once"
local name
for name in check-pci check-mmio check-packed; do
    run_case "$name: every answer is right, no memory leaks" bash -c 'show "$1"' - "$W/$name"
    expect_rc 0
    expect_line "nothing leaks"
    expect_re ' [1-9][0-9]* waits interrupted'
    end_case
done
}

manual_guide() {
guide "the driver under legal but rare device timing, on a kernel with KASAN and lockdep" \
    "tools/virtio_fault/virtio_fault.py kv" "0 failed; needs guest-kernel-debug/, see --help"
}

suite_main "$@"
