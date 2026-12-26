#!/usr/bin/env bash
# tests/e2e/vduse.sh — VDUSE 磁盘：build/vduse-blk 在内核的 vDPA 总线上成为 /dev/vdX，或者经 vhost-vdpa 成为另一个 VM 的磁盘；进程被杀之后新进程接管，请求不丢
#
# 用法：./tests/e2e/vduse.sh [-a|-m]
#
# 设备所在的“host”大多数时候是一个 guest：杀掉服务进程、在有请求在途时取下设备会留下醒不过来的
# 内核线程，在真正的 host 上只有重启才能清掉。guest 里用 host 自己的 vdpa 命令，连同它的动态库一
# 起带进去。
#
# 给另一个 VM 用的情形要 /dev/kvm，所以在 host 上做：接到总线上需要 root，由
# tools/setup_privileges.sh 安装的 minivmm-vduse 代劳，没有安装时 SKIP。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
BOOT_TIMEOUT=60

RUNNER="$ROOT/tools/guest_run/guest_run.py"
ATTACH=/usr/local/sbin/minivmm-vduse
W="$ROOT/build/vduse-test"
P="$W/programs"

# start_guest NAME 选项... -- 命令...：结果在 $W/NAME，输出和退出码也留在里面
start_guest() {
    local name="$1"
    shift
    python3 "$RUNNER" --kernel "$KDIR" --programs "$P" --results "$W/$name" --timeout 90 \
        "$@" > "$W/$name.out" 2>&1 </dev/null
    echo "rc=$?" >> "$W/$name.out"
}

# 给 run_case 用。show NAME：那个 guest 的全部输出，退出码照旧。part NAME TAG：它在 begin TAG 和下一
# 个 begin 之间的输出
show() { sed '$d' "$1.out"; exit "$(sed -n 's/^rc=//p' "$1.out")"; }
part() { sed -n "/^begin $2\$/,/^begin /p" "$1/output.log" | grep -v '^begin '; }
export -f show part

write_programs() {
mkdir -p "$P/lib"
cp "$ROOT/build/vduse-blk" "$(command -v vdpa)" "$P/"
ldd "$P/vduse-blk" "$P/vdpa" | grep -o '/[^ ]*' | grep -v ':$' | sort -u |
    xargs -I{} cp -L {} "$P/lib/"

cat > "$P/common.sh" <<'EOF'
LD="$(ls /programs/lib/ld-linux*)"
VDPA="$LD --library-path /programs/lib /programs/vdpa"
begin() { echo "begin $1"; }
random() { dd if=/dev/urandom bs=1k count=$1 2>/dev/null; }
BLK="$LD --library-path /programs/lib /programs/vduse-blk --name=disk0 --blk-file=/tmp/img"
# 起一个服务进程，等到它说在服务。PID 在 S，日志在 LOG
serve() {
    N=$((N + 1)); LOG=/tmp/server.$N
    : > $LOG        # 后台的 shell 打开它之前，下面的 grep 就可能来读
    $BLK "$@" > $LOG 2>&1 &
    S=$!
    until grep -q serving $LOG; do
        kill -0 $S 2>/dev/null || { cat $LOG; return 1; }
        sleep 0.02
    done
}
crash() { kill -9 $S; wait $S 2>/dev/null; }
stop() { kill $S; wait $S; echo "server $?"; }
# 最后一个服务进程的日志里有没有这句话
said() { grep -o "$1" $LOG || cat $LOG; }
# 接到总线上，给 DRIVER
attach() {
    echo 0 > /sys/bus/vdpa/drivers_autoprobe
    $VDPA dev add name disk0 mgmtdev vduse && echo disk0 > /sys/bus/vdpa/drivers/$1/bind
}
state() { cut -d' ' -f3 /proc/$1/stat 2>/dev/null || echo gone; }
written() { awk '{ print $7 }' /sys/block/vda/stat; }
in_flight() { awk '{ print $1 + $2 }' /sys/block/vda/inflight; }
image() { cmp /tmp/img "$1" && echo "the image has it"; }
EOF

cat > "$P/io.sh" <<'EOF'
#!/bin/sh
. ./common.sh
random 16384 > /tmp/img; cp /tmp/img /tmp/copy
begin disk
serve --num-queues=2 && attach virtio_vdpa || exit 99
echo "$(cat /sys/block/vda/size) sectors, $(ls /sys/block/vda/mq | wc -l) queues"
dd if=/dev/vda bs=1M iflag=direct 2>/dev/null | cmp - /tmp/copy && echo "read"
random 1280 > /tmp/new
dd if=/tmp/new of=/tmp/copy bs=64k seek=7 conv=notrunc 2>/dev/null
dd if=/tmp/new of=/dev/vda bs=64k seek=7 oflag=direct 2>/dev/null; image /tmp/copy
begin again
DEV=$(basename $(readlink /sys/block/vda/device))
echo $DEV > /sys/bus/virtio/drivers/virtio_blk/unbind
echo $DEV > /sys/bus/virtio/drivers/virtio_blk/bind
dd if=/dev/vda bs=1M iflag=direct 2>/dev/null | cmp - /tmp/copy && echo "read"
begin second
$BLK --blk-file=/tmp/copy 2>&1 | grep -o "another process serves this device"
begin load
# 四个进程各写自己的 4 MiB，一遍 A 一遍 B，漏掉的写会留下上一遍的内容
for w in 0 1 2 3; do
    random 4096 > /tmp/A$w; random 4096 > /tmp/B$w
    (while :; do
        for x in A B; do
            dd if=/tmp/$x$w of=/dev/vda bs=16k seek=$((w * 256)) oflag=direct 2>/dev/null || echo failed
            [ -e /tmp/enough ] && { cp /tmp/$x$w /tmp/last$w; exit; }
        done
    done) &
    W="$W $!"
done
for i in 1 2 3 4 5; do
    a=$(written); until [ $(written) -gt $((a + 1000)) ]; do :; done
    crash
    until [ $(in_flight) = 4 ]; do :; done
    a=$(written); sleep 0.3
    echo "$(in_flight) in flight, $(($(written) - a)) written"
    serve --num-queues=2; said "taken over"
done
touch /tmp/enough; wait $W
cat /tmp/last0 /tmp/last1 /tmp/last2 /tmp/last3 > /tmp/copy; image /tmp/copy
begin restart
stop; said "waits for a new server"
$BLK 2>&1 | grep -o "different number of queues"
serve --num-queues=2
dd if=/dev/vda bs=1M iflag=direct 2>/dev/null | cmp - /tmp/copy && echo "read"
begin remove
$VDPA dev del disk0; echo $?
stop; said "disk0 removed"
ls /dev/vduse
begin end
EOF
cat > "$P/gone.sh" <<'EOF'
#!/bin/sh
. ./common.sh
random 1024 > /tmp/img
# 没有服务进程时内核等一个回答的时间
timeout_1s() { echo 1 > /sys/class/vduse/disk0/msg_timeout; }
begin waiting
serve && attach virtio_vdpa && timeout_1s || exit 99
crash
dd if=/dev/vda of=/tmp/back bs=64k count=1 iflag=direct 2>/dev/null & R=$!
until [ $(in_flight) = 1 ]; do :; done
$VDPA dev del disk0 & D=$!
sleep 3
echo "after three timeouts: reader $(state $R), removal $(state $D)"
begin rescued
serve; said "taken over"
wait $D; echo "removal $?"; wait $R; echo "reader $?"; cmp -n 65536 /tmp/back /tmp/img && echo "read"
stop; said "disk0 removed"
begin broken
serve && attach virtio_vdpa && timeout_1s || exit 99
crash
basename $(readlink /sys/block/vda/device) > /sys/bus/virtio/drivers/virtio_blk/unbind
echo "unbind $?"
serve > /dev/null; said "remove it from the vDPA bus before starting again"
$VDPA dev del disk0; echo "removal $?"
serve; said "disk0 removed"
attach virtio_vdpa
dd if=/dev/vda bs=64k iflag=direct 2>/dev/null | cmp - /tmp/img && echo "read"
$VDPA dev del disk0; stop
begin end
EOF
chmod +x "$P"/*.sh
}

# ---- host 上的设备 ----

NAME="${VDUSE_NAME:-minivmm-e2e-$$}"
IMG="$W/host.img"
SRV_PID=""
SRV_LOG=""

on_bus() { [ -e "/sys/bus/vdpa/devices/$NAME" ]; }

# 起服务进程，等到它说在服务。host 命令在 VMM 的测试驱动里也要用它，所以 PID 留在文件里
serve_host() {
    SRV_LOG="$W/server.$(date +%s%N)"
    "$ROOT/build/vduse-blk" --name="$NAME" --blk-file="$IMG" --num-queues=2 \
        > "$SRV_LOG" 2>&1 < /dev/null &
    SRV_PID=$!
    disown "$SRV_PID"           # 被杀掉时 shell 不必报告
    echo "$SRV_PID $SRV_LOG" > "$W/server"
    until grep -q serving "$SRV_LOG"; do
        kill -0 "$SRV_PID" 2>/dev/null || { cat "$SRV_LOG"; return 1; }
        sleep 0.02
    done
}
server_alive() { [ -f "$W/server" ] && kill -0 "$(cut -d' ' -f1 "$W/server")" 2>/dev/null; }
stop_host() {
    local pid
    pid="$(cut -d' ' -f1 "$W/server")"
    kill "$pid"
    timeout 30 tail --pid="$pid" -f /dev/null
    cat "$(cut -d' ' -f2 "$W/server")"
}

# 无论测试停在哪一步，都不留下设备。没有服务进程的设备取不下来，所以先补上一个
cleanup_host() {
    if on_bus; then
        server_alive || serve_host
        sudo -n "$ATTACH" detach "$NAME"
    fi
    server_alive && stop_host > /dev/null
    return 0
}

# crash_loop N：把正在服务的进程杀掉再起一个，做 N 次，每次先等到 guest 又写了一些
crash_loop() {
    local i before
    for ((i = 0; i < $1; i++)); do
        before="$(stat -c %y "$IMG")"
        until [ "$(stat -c %y "$IMG")" != "$before" ]; do sleep 0.01; done
        kill -9 "$(cut -d' ' -f1 "$W/server")"
        serve_host || return 1
        grep -o "taken over from the previous server" "$SRV_LOG"
    done
}

# host 自己用这块磁盘：读写都不经过 page cache，和镜像文件比对
host_disk_case() {
local node
run_case "virtio-vdpa: a disk appears on this host" sudo -n "$ATTACH" attach "$NAME" virtio
expect_rc 0
expect_re '^/dev/vd[a-z]+$'
node="$(printf '%s\n' "$CUR_OUT" | grep '^/dev/vd')"
end_case
[ -b "$node" ] || return
run_case "what this host writes to the disk is in the image, and what it reads comes from there" \
    dd if="$W/data" of="$node" bs=256k oflag=direct
expect_rc 0
check "the image differs from the data written" cmp "$W/data" "$IMG"
check "reading the disk gives other data" \
    cmp "$W/data" <(dd if="$node" bs=256k iflag=direct 2>/dev/null)
end_case
run_case "the disk leaves the bus" sudo -n "$ATTACH" detach "$NAME"
expect_rc 0
check "$node is still there" [ ! -e "$node" ]
end_case
}

# 同一个服务进程，这次给另一个 VM。guest 写的时候服务进程被杀五次，之后 guest 重启
vm_case() {
local node sum
local loop='i=0; while [ ! -e /tmp/enough ]; do i=$((i + 1)); dd if=/dev/urandom of=/tmp/a bs=1M count=16 2>/dev/null; dd if=/tmp/a of=/dev/vda bs=16k oflag=direct 2>/dev/null || echo WRITE-"FAILED"; done'
run_case "vhost-vdpa: the same server, now with a node for a VMM" \
    sudo -n "$ATTACH" attach "$NAME" vhost
expect_rc 0
expect_re '^/dev/vhost-vdpa-[0-9]+$'
node="$(printf '%s\n' "$CUR_OUT" | grep '^/dev/vhost')"
end_case
[ -c "$node" ] || return
boot_case "a guest writes while the server is killed five times, and reads after a reboot" \
    --cmd "echo FIRST-\$(dd if=/dev/vda bs=64k iflag=direct 2>/dev/null | sha256sum | cut -c1-64)" \
    --cmd "($loop) & echo started" \
    --host "VDUSE_NAME=$NAME bash '$0' --crash-loop 5" \
    --cmd "touch /tmp/enough; wait; echo SUM-\$(sha256sum < /tmp/a | cut -c1-64)" \
    --cmd "reboot -f" \
    --cmd "echo AGAIN-\$(dd if=/dev/vda bs=64k iflag=direct 2>/dev/null | sha256sum | cut -c1-64)" \
    --stop "poweroff -f" \
    -- "$VMM" --mode linux --mem 256M --mem-backend memfd --device virtio-blk-pci,vdpa="$node" \
       --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_not "WRITE-FAILED"
expect_not "Kernel panic"
expect_has "[host] rc=0"
sum="$(sha256sum < "$IMG" | cut -c1-64)"
expect_line "FIRST-$(sha256sum < "$W/data" | cut -c1-64)"
expect_line "SUM-$sum"
expect_line "AGAIN-$sum"
expect_same "servers that took over" \
    "$(printf '%s\n' "$CUR_OUT" | grep -c '^taken over from the previous server')" 5
end_case
}

host_tests() {
if [ ! -x "$ATTACH" ] || [ ! -w /dev/vduse/control ]; then
    skip_case "a VDUSE disk for this host and for a VM" \
        "needs the vduse module and 'sudo tools/setup_privileges.sh'"
    return
fi
trap cleanup_host EXIT
head -c 16M /dev/urandom > "$W/data"
truncate -s 16M "$IMG"
head1 "a disk for this host and for a VM"
serve_host || return
host_disk_case
vm_case
run_case "nobody uses the device: the server removes it when it is told to stop" \
    bash -c 'sudo -n "$1" detach "$2" && VDUSE_NAME="$2" bash "$3" --stop-host' - \
    "$ATTACH" "$NAME" "$0"
expect_rc 0
expect_has "$NAME removed"
check "/dev/vduse/$NAME is still there" [ ! -e "/dev/vduse/$NAME" ]
end_case
}

# transcript 标题 GUEST TAG：那一段输出和标准输入逐行相同
transcript() {
    local title="$1" want
    want="$(cat)"
    run_case "$title" bash -c 'part "$1" "$2"' - "$W/$2" "$3"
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

guest_cases() {
head1 "the kernel of a guest uses the disk"
transcript "a disk with the size and the queues of the server, reads and writes reach the image" \
    io disk <<'EOF'
32768 sectors, 2 queues
read
the image has it
EOF
transcript "the driver lets go of the device and comes back" io again <<'EOF'
read
EOF
transcript "a second server for the same device is refused" io second <<'EOF'
another process serves this device
EOF
transcript "the server is killed five times under load, the next one does what was in flight" \
    io load <<'EOF'
4 in flight, 0 written
taken over
4 in flight, 0 written
taken over
4 in flight, 0 written
taken over
4 in flight, 0 written
taken over
4 in flight, 0 written
taken over
the image has it
EOF
transcript "a server that is told to stop leaves a disk that is in use to the next one" \
    io restart <<'EOF'
server 0
waits for a new server
different number of queues
read
EOF
transcript "without users the device goes when its server goes" io remove <<'EOF'
0
server 0
disk0 removed
control
EOF
finished io
head1 "nobody serves the disk"
transcript "requests wait without a time limit, and so does the removal of the disk" \
    gone waiting <<'EOF'
after three timeouts: reader D, removal D
EOF
transcript "a new server ends both waits" gone rescued <<'EOF'
taken over
removal 0
reader 0
read
server 0
disk0 removed
EOF
transcript "a message nobody answers breaks the device, a new server replaces it off the bus" \
    gone broken <<'EOF'
unbind 0
remove it from the vDPA bus before starting again
removal 0
disk0 removed
read
server 0
EOF
finished gone
}

auto_tests() {
local guests=() g
rm -rf -- "$W"
mkdir -p "$P"
if [ -n "${BZIMAGE:-}" ] && command -v vdpa > /dev/null; then
    export KDIR
    KDIR="$(cd "$(dirname "$BZIMAGE")/../../.." && pwd)"
    write_programs
    for g in io gone; do
        start_guest "$g" -- "./$g.sh" &
        guests+=($!)
    done
fi
head1 "command line"
run_case "a queue count that is not a number" \
    "$ROOT/build/vduse-blk" --name=x --blk-file=/dev/null --num-queues=2x
expect_rc 1
expect_has "--num-queues: '2x' is not a number in 1.."
end_case
run_case "the name of the control device is refused" \
    "$ROOT/build/vduse-blk" --name=control --blk-file=/dev/null
expect_rc 1
expect_has "must not be 'control'"
end_case
if [ ${#guests[@]} = 0 ]; then
    skip_case "a VDUSE disk inside a guest" \
        "needs the vdpa command (iproute2) and a guest kernel (tools/build_guest_kernel.sh)"
else
    wait "${guests[@]}"
    guest_cases
fi
# 一个有毛病的服务进程不该接到这台机器自己的内核上
if [ "$N_FAIL" = 0 ]; then
    host_tests
else
    skip_case "a VDUSE disk for this host and for a VM" "the cases before have failed"
fi
}

manual_guide() {
guide "put a file system on a disk that is a process" \
    "$ROOT/build/vduse-blk --name=minivmm-demo --blk-file=disk.img &
sudo minivmm-vduse attach minivmm-demo virtio      # prints /dev/vdX
mkfs.ext4 -E nodiscard /dev/vdX
sudo minivmm-vduse detach minivmm-demo
kill %1; file disk.img" \
    "disk.img contains an ext4 file system"
}

case "${1:-}" in
--crash-loop) crash_loop "$2"; exit ;;
--stop-host) stop_host; exit ;;
esac
suite_main "$@"
