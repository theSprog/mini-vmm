#!/usr/bin/env bash
# tests/e2e/iothread-mq.sh — 里程碑 iothread-mq 的验收
#
#   --iothread 多创建的线程处理设备分给它们的队列：
#     host 按线程统计写入的字节数，guest 从哪个队列写，字节就出现在哪个线程上
#     几个 CPU 同时写两块盘，host 核对镜像；整机复位时请求还在进行，复位后照常可用
#     写盘的同时插拔内存
#     只有一个组的设备（共享目录、SCSI、持久内存）整个搬到另一个线程上，几个设备同时忙时复位
#     网卡的每对收发队列在分给它的线程上读写 TAP；下载不断时反复改变队列对数
#
# 用法：
#   ./tests/e2e/iothread-mq.sh       全部
#   ./tests/e2e/iothread-mq.sh -a    只跑自动用例
#   ./tests/e2e/iothread-mq.sh -m    只看人工指引
#
# 网卡用例不需要 root：用 `unshare -rn` 把脚本自己再执行一次，在新的 user + net
# namespace 里建多队列 TAP（10.0.2.1）、起对端 tests/net_peer.py。
#
# 暂停、复位、出错和正在处理的队列之间的次序由单元测试 virtio_threads_test 在
# ThreadSanitizer 下验证，锁的层级由 lock_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

BOOT_OUT=""
BOOT_RC=0

boot() {
    BOOT_OUT="$(python3 "$GUEST_SHELL" --timeout 120 "$@" 2>&1)"
    BOOT_RC=$?
}

check_case() {
    CUR_NAME="$1"
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    CUR_OUT="$BOOT_OUT"
    CUR_RC=$BOOT_RC
}

auto_tests() {
option_tests

if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}
placement_tests virtio-blk-pci 0000:00:01.0
placement_tests virtio-blk-mmio
parallel_tests
reset_tests
plug_tests
device_tests
net_tests
}

# 参数检查发生在读内核和 initramfs 之前，拿任意可读文件顶替就够了
refused() {
    local name="$1" msg="$2"
    shift 2
    run_case "$name" "$VMM" --mode linux "$@" --initrd "$ROOT/Makefile" "$ROOT/Makefile"
    expect_rc 1
    expect_has "$msg"
    expect_not "KVM API"
    end_case
}

option_tests() {
head1 "命令行约束"

local disk="--drive id=d0,file=x.img" dev="virtio-blk-pci,drive=d0"
refused "--iothread 只有 id 一个属性" "unknown property 'name' (valid: id)" --iothread name=a
refused "--iothread 的 id 重复" "duplicate id 'a'" --iothread id=a --iothread id=a
refused "iothreads= 引用不存在的线程" "no --iothread with id 'b'" \
    --iothread id=a $disk --device "$dev,iothreads=a:b"
refused "iothreads= 里有空的一项" "no --iothread with id ''" \
    --iothread id=a $disk --device "$dev,iothreads=a:"
refused "同一个线程列了两次" "iothread 'a' is listed twice" \
    --iothread id=a $disk --device "$dev,iothreads=a:a"
refused "只在主循环上工作的设备不认识 iothreads=" "unknown property 'iothreads'" \
    --iothread id=a --device virtio-rng-pci,iothreads=a
refused "队列由别的进程处理时不能指定线程" "iothreads= does not apply" \
    --iothread id=a --device virtio-blk-pci,vhost-user=/nonexistent,iothreads=a
refused "共享目录由 virtiofsd 提供时不能指定线程" "iothreads= does not apply" \
    --iothread id=a --device virtio-fs-pci,tag=t,vhost-user=/nonexistent,iothreads=a
refused "队列由 vDPA 设备处理时不能指定线程" "iothreads= does not apply" \
    --iothread id=a --device virtio-blk-pci,vdpa=/nonexistent,iothreads=a
run_case "--iothread 只用于 --mode linux" "$VMM" --mode long64 --iothread id=a "$ROOT/Makefile"
expect_rc 1
expect_has "--iothread requires --mode linux"
end_case
}

# 各线程到此刻为止读过、写过的字节数，每个线程两行："RCHAR-标签 线程名 字节数"
io_of_threads() {
    echo "for t in /proc/\$VMM_PID/task/*; do n=\$(cat \$t/comm); sed -n \"s/^rchar: /RCHAR-$1 \$n /p; s/^wchar: /WCHAR-$1 \$n /p\" \$t/io; done"
}

# 线程 $3 在标签 $2 和下一个标签之间读（RCHAR）或写（WCHAR）了多少字节
moved_bytes() {
    local a b
    a="$(printf '%s\n' "$BOOT_OUT" | sed -n "s/^$1-$2 $3 //p")"
    b="$(printf '%s\n' "$BOOT_OUT" | sed -n "s/^$1-$(($2 + 1)) $3 //p")"
    echo $((${b:-0} - ${a:-0}))
}

# 同上，按 MiB 计，eventfd 的几个字节舍去
moved_mib() {
    echo $(($(moved_bytes "$@") >> 20))
}

# 哪个 CPU 用哪个队列由 guest 内核决定，从 mq/N/cpu_list 取。在那个 CPU 上写 4 MiB，
# 只有队列 N 所在的线程应该写镜像
placement_tests() {
local dev="$1" n io0 io1 args=()
head1 "队列分给线程（$dev）"

truncate -s 64M "$WORK/p.img"
args=(--host "$(io_of_threads 0)")
for n in 0 1 2 3; do
    args+=(--cmd "taskset \$((1 << \$(cat /sys/block/vda/mq/$n/cpu_list))) dd if=/dev/zero of=/dev/vda bs=1M seek=$((n * 4)) count=4 oflag=direct 2>/dev/null; echo W$n-\$?")
    args+=(--host "$(io_of_threads $((n + 1)))")
done
boot --cmd 'dmesg -n 1' "${args[@]}" --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 4 --mem 512M --iothread id=io0 --iothread id=io1 \
        --drive id=p0,file="$WORK/p.img" --device "$dev,drive=p0,iothreads=io0:io1" \
        --initrd "$INITRD" "$VMLINUX"

for n in 0 1 2 3; do
    io0=0 io1=4
    [ $((n % 2)) = 0 ] && io0=4 io1=0
    check_case "队列 $n：写入的 4 MiB 全部出自线程 io-io$((n % 2))，主循环没有写"
    expect_rc 0
    expect_line "W$n-0"
    [ "$(moved_mib WCHAR $n io-io0)/$(moved_mib WCHAR $n io-io1)/$(moved_mib WCHAR $n io)" = "$io0/$io1/0" ] ||
        { CUR_BAD=1; echo "   FAIL MiB written by io-io0/io-io1/io: $(moved_mib WCHAR $n io-io0)/$(moved_mib WCHAR $n io-io1)/$(moved_mib WCHAR $n io)"; }
    end_case
done
}

# 4 个 CPU 各写两块盘上自己的一段，两块盘共用两个线程。每段的内容都不同，写错位置、
# 丢掉或者互相覆盖都和 guest 自己算的摘要对不上
parallel_tests() {
head1 "多个 CPU 同时读写"

local c d want
truncate -s 64M "$WORK/a.img" "$WORK/b.img"
boot --cmd 'dmesg -n 1' \
     --cmd 'for c in 0 1 2 3; do dd if=/dev/urandom of=/tmp/s$c bs=1M count=8 2>/dev/null; done' \
     --cmd 'job() { taskset $((1 << $1)) dd if=/tmp/s$1 of=/dev/$2 bs=16k seek=$(($1 * 512)) oflag=direct 2>/dev/null && taskset $((1 << $1)) dd if=/dev/$2 bs=64k skip=$(($1 * 128)) count=128 iflag=direct 2>/dev/null | cmp - /tmp/s$1 && echo SAME; }' \
     --cmd '(for c in 0 1 2 3; do for d in vda vdb; do job $c $d & done; done; wait) > /tmp/out; echo READBACK-$(grep -c SAME /tmp/out)' \
     --cmd 'sync; for c in 0 1 2 3; do echo SHA$c-$(sha256sum < /tmp/s$c | cut -c1-64); done' \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 4 --mem 512M --iothread id=io0 --iothread id=io1 \
        --drive id=a,file="$WORK/a.img" --device virtio-blk-pci,drive=a,iothreads=io0:io1 \
        --drive id=b,file="$WORK/b.img" --device virtio-blk-pci,drive=b,iothreads=io1:io0,packed=on \
        --initrd "$INITRD" "$VMLINUX"
check_case "8 个写入者读回自己写的内容，两块盘的镜像都和 guest 的数据一致"
expect_rc 0
expect_line "READBACK-8"
expect_not "needs reset"
for c in 0 1 2 3; do
    for d in a b; do
        want="$(dd if="$WORK/$d.img" bs=1M skip=$((c * 8)) count=8 2>/dev/null | sha256sum | cut -c1-64)"
        expect_line "SHA$c-$want"
    done
done
end_case
}

# reboot -f 不等正在进行的写：内核复位设备时，两个线程都在处理队列。之后的几次启动要能
# 重新探测并读写
reset_tests() {
head1 "请求进行中复位整机"

local n args=()
truncate -s 64M "$WORK/r.img"
for n in 1 2 3; do
    args+=(--cmd 'dmesg -n 1; for c in 0 1 2 3; do ( while :; do taskset $((1 << c)) dd if=/dev/zero of=/dev/vda bs=64k seek=$((c * 128)) count=128 oflag=direct; done >/dev/null 2>&1 & ); done')
    args+=(--cmd 'i=0; while [ $i -lt 100 ] && [ $(awk "{print \$5}" /sys/block/vda/stat) -lt 200 ]; do i=$((i + 1)); sleep 0.1; done; echo BUSY-$([ $i -lt 100 ] && echo yes)')
    args+=(--cmd 'reboot -f')
done
boot "${args[@]}" \
     --cmd 'dmesg -n 1; echo data-after-reset > /tmp/m; dd if=/tmp/m of=/dev/vda bs=512 seek=100000 conv=sync oflag=direct 2>/dev/null' \
     --cmd 'echo GOT-$(dd if=/dev/vda bs=512 skip=100000 count=1 iflag=direct 2>/dev/null | head -c 16)' \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 4 --mem 512M --iothread id=io0 --iothread id=io1 \
        --drive id=r0,file="$WORK/r.img" --device virtio-blk-pci,drive=r0,iothreads=io0:io1 \
        --initrd "$INITRD" "$VMLINUX"
check_case "4 个 CPU 写盘时 reboot -f 三次，之后磁盘照常读写"
expect_rc 0
[ "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep -cx 'BUSY-yes')" = 3 ] ||
    { CUR_BAD=1; echo "   FAIL the disk was not busy before every reset"; }
expect_line "GOT-data-after-reset"
expect_not "needs reset"
expect_not "Kernel panic"
end_case
}

# 写盘的 buffer 用 online_movable 的内存，插拔时内核要把正在用的页迁走，VMM 在别的线程上
# 归还这些内存
plug_tests() {
head1 "请求进行中插拔内存"

local n want mon="$WORK/mon" steps=()
local client="python3 $ROOT/tests/monitor_client.py --timeout 10"
truncate -s 64M "$WORK/m.img"
# 拔出时只等到开始归还：正在做 I/O 的页迁不走，驱动会隔一段越来越长的时间再试，全部拔完要
# 多久取决于运气
for n in 256 0 256 0 256 0; do
    want='plugged 256 MiB'
    [ $n = 0 ] && want='plugged \([0-9]\|[0-9][0-9]\|1[0-9][0-9]\|2[0-4][0-9]\|25[0-5]\) MiB'
    steps+=(--host "$client $mon 'virtio-mem m $n' && for i in \$(seq 300); do $client $mon 'info virtio-mem' | grep -q '$want' && echo SIZE-$n && break; sleep 0.1; done")
done
boot --cmd 'dmesg -n 1; head -c 33554432 /dev/urandom > /tmp/s; job() { while [ ! -e /tmp/stop ]; do taskset $((1 << $1)) dd if=/tmp/s of=/dev/vda bs=64k skip=$(($1 * 256)) seek=$(($1 * 256)) count=256 oflag=direct 2>/dev/null || echo BAD; done > /tmp/bad$1; touch /tmp/done$1; }; ( job 0 & ); ( job 1 & )' \
     "${steps[@]}" \
     --cmd 'touch /tmp/stop; while [ ! -e /tmp/done0 ] || [ ! -e /tmp/done1 ]; do sleep 0.1; done; echo ERRORS-$(cat /tmp/bad0 /tmp/bad1 | wc -l); echo SHA-$(sha256sum < /tmp/s | cut -c1-64)' \
     --stop 'sync; poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 256M --monitor "$mon" --iothread id=io0 --iothread id=io1 \
        --device virtio-mem-pci,id=m,size=256M \
        --drive id=m0,file="$WORK/m.img" --device virtio-blk-pci,drive=m0,iothreads=io0:io1 \
        --append "memhp_default_state=online_movable" --initrd "$INITRD" "$VMLINUX"
check_case "两个 CPU 不停写盘，内存插上、拔出各三次，写请求没有出错，镜像内容正确"
expect_rc 0
[ "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep -cE '^SIZE-(0|256)$')" = 6 ] ||
    { CUR_BAD=1; echo "   FAIL the size did not follow every request"; }
expect_line "ERRORS-0"
expect_line "SHA-$(head -c 33554432 "$WORK/m.img" | sha256sum | cut -c1-64)"
expect_not "needs reset"
end_case
}

# 队列共用状态的设备只有一个组，各交给一个线程
OTHER_DEVICES=()
other_devices() {
    mkdir -p "$WORK/fs" "$WORK/9p"
    truncate -s 64M "$WORK/s.img"
    truncate -s 128M "$WORK/n.img"
    OTHER_DEVICES=(
        --iothread id=io0 --iothread id=io1 --iothread id=io2 --iothread id=io3
        --device virtio-fs-pci,tag=f,shared-dir="$WORK/fs",iothreads=io0
        --device virtio-9p-pci,tag=p,shared-dir="$WORK/9p",iothreads=io1
        --drive id=s0,file="$WORK/s.img" --drive id=n0,file="$WORK/n.img"
        --device virtio-scsi-pci,id=hba,iothreads=io2 --device scsi-hd,drive=s0,bus=hba.0
        --device virtio-pmem-pci,drive=n0,iothreads=io3)
}

device_tests() {
head1 "整个设备交给一个线程"

local mounts='dmesg -n 1; mkdir -p /f /p; mount -t virtiofs f /f && mount -t 9p -o trans=virtio,version=9p2000.L p /p && echo MOUNTED'
local n args=() what=(共享目录（virtio-fs） 共享目录（virtio-9p） "SCSI 磁盘") others t
other_devices
boot --cmd "$mounts" --cmd 'dd if=/dev/urandom of=/tmp/s bs=1M count=4 2>/dev/null; echo SHA-$(sha256sum < /tmp/s | cut -c1-64)' \
     --host "$(io_of_threads 0)" \
     --cmd 'dd if=/tmp/s of=/f/a bs=64k conv=fsync 2>/dev/null; echo W0-$?' --host "$(io_of_threads 1)" \
     --cmd 'dd if=/tmp/s of=/p/a bs=64k conv=fsync 2>/dev/null; echo W1-$?' --host "$(io_of_threads 2)" \
     --cmd 'dd if=/tmp/s of=/dev/sda bs=64k oflag=direct 2>/dev/null; echo W2-$?' --host "$(io_of_threads 3)" \
     --cmd 'dd if=/tmp/s of=/dev/pmem0 bs=64k conv=fsync 2>/dev/null; echo W3-$?' --host "$(io_of_threads 4)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M "${OTHER_DEVICES[@]}" --initrd "$INITRD" "$VMLINUX"
for n in 0 1 2; do
    check_case "${what[$n]}：写入的 4 MiB 全部出自线程 io-io$n"
    expect_rc 0
    expect_line "W$n-0"
    others=0
    for t in io io-io0 io-io1 io-io2 io-io3; do
        [ $t = io-io$n ] || others=$((others + $(moved_mib WCHAR $n $t)))
    done
    [ "$(moved_mib WCHAR $n io-io$n)/$others" = 4/0 ] ||
        { CUR_BAD=1; echo "   FAIL MiB written by io-io$n: $(moved_mib WCHAR $n io-io$n), by the others: $others"; }
    end_case
done
check_case "持久内存：flush 请求由线程 io-io3 处理，四个设备写下的内容都正确"
expect_rc 0
expect_line "W3-0"
# 数据不经过 VMM，线程读到的只有 kick 的 eventfd
[ "$(moved_bytes RCHAR 3 io-io3)" -gt 0 ] && [ "$(moved_bytes RCHAR 2 io-io3)" = 0 ] ||
    { CUR_BAD=1; echo "   FAIL io-io3 did not wake up for the flush and only for it"; }
for n in fs/a 9p/a s.img n.img; do
    expect_line "SHA-$(head -c 4194304 "$WORK/$n" | sha256sum | cut -c1-64)"
done
end_case

for n in 1 2; do
    args+=(--cmd "$mounts" --cmd 'w() { while :; do dd if=/dev/zero of=$1 bs=64k count=64 $2; done >/dev/null 2>&1; }; ( w /f/b conv=notrunc & ); ( w /p/b conv=notrunc & ); ( w /dev/sda oflag=direct & ); ( w /dev/pmem0 conv=fsync & )')
    args+=(--cmd 'i=0; while [ $i -lt 100 ] && ! { [ -s /f/b ] && [ -s /p/b ] && [ $(awk "{print \$5}" /sys/block/sda/stat) -ge 100 ]; }; do i=$((i + 1)); sleep 0.1; done; echo BUSY-$([ $i -lt 100 ] && echo yes)')
    args+=(--cmd 'reboot -f')
done
boot "${args[@]}" --cmd "$mounts" \
     --cmd 'for f in /f/c /p/c /dev/sda /dev/pmem0; do echo again > $f; done; sync; echo 3 > /proc/sys/vm/drop_caches; for f in /f/c /p/c /dev/sda /dev/pmem0; do echo GOT-$(head -c 5 $f); done' \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 4 --mem 512M "${OTHER_DEVICES[@]}" --initrd "$INITRD" "$VMLINUX"
check_case "四个设备都忙时 reboot -f 两次，之后都照常读写"
expect_rc 0
[ "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep -cx 'BUSY-yes')" = 2 ] ||
    { CUR_BAD=1; echo "   FAIL the devices were not busy before every reset"; }
[ "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep -cx 'GOT-again')" = 4 ] ||
    { CUR_BAD=1; echo "   FAIL not every device works after the resets"; }
expect_not "needs reset"
expect_not "Kernel panic"
end_case
}

# ------------------------------------------------------------------
# 在新的 user + net namespace 里执行
in_netns() {
    local ready k steps=() get='wget -q -O - http://10.0.2.1:8080/blob | sha256sum | cut -c1-64'

    ip link set lo up && ip tuntap add dev tap0 mode tap multi_queue && ip link set tap0 up &&
    ip addr add 10.0.2.1/24 dev tap0 || { echo "NETNS-SETUP-FAILED"; return 1; }
    coproc PEER { exec python3 -u "$ROOT/tests/net_peer.py" --addr 10.0.2.1 --blob-mib 16 --timeout 200; }
    read -r -t 60 -u "${PEER[0]}" ready || { echo "PEER-NOT-READY"; return 1; }
    echo "HOST $ready"

    steps=(--host "$(io_of_threads 0)")
    for k in 0 1 2 3; do
        steps+=(--cmd "echo DOWN-\$(taskset -c $k $get)" --host "$(io_of_threads $((k + 1)))")
    done
    python3 "$GUEST_SHELL" --timeout 120 \
        --cmd "dmesg -n 1; ip link set eth0 up; ip addr add 10.0.2.15/24 dev eth0; for i in \$(seq 100); do [ \"\$(cat /sys/class/net/eth0/carrier 2>/dev/null)\" = 1 ] && break; sleep 0.1; done" \
        "${steps[@]}" \
        --cmd "dl() { while [ ! -e /tmp/stop ]; do taskset -c \$1 $get; done > /tmp/sum\$1; touch /tmp/done\$1; }; for c in 0 1 2 3; do ( dl \$c & ); done" \
        --cmd 'ok=0; for i in $(seq 8); do for n in 1 3 2 4; do ethchan eth0 $n > /dev/null && ok=$((ok + 1)); sleep 0.1; done; done; echo CHANGED-$ok' \
        --cmd 'touch /tmp/stop; for c in 0 1 2 3; do while [ ! -e /tmp/done$c ]; do sleep 0.1; done; done; cat /tmp/sum? | sort | uniq -c | sed "s/^ */SUMS /"' \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --smp 4 --mem 512M --iothread id=io0 --iothread id=io1 \
        --netdev tap,id=n0,ifname=tap0,queues=4 --device virtio-net-pci,netdev=n0,iothreads=io0:io1 \
        --initrd "$INITRD" "$VMLINUX"
    echo "GUEST-RC-$?"
    kill "$PEER_PID" 2>/dev/null
}

net_tests() {
head1 "网卡的收发队列分给线程"

local k io0 io1 blob
if ! unshare -rn true 2>/dev/null; then
    skip_case "网卡用例" "unprivileged user namespaces are disabled"
    return
fi
BOOT_OUT="$(unshare -rn bash "$0" --in-netns 2>&1 </dev/null)"
BOOT_RC=$?
blob="$(printf '%s\n' "$BOOT_OUT" | grep -o 'blob_sha256=[0-9a-f]*' | cut -d= -f2)"

# 绑在 CPU k 上的下载用第 k 对队列：驱动按 CPU 选发送队列，TAP 把回包送回同号的队列。确认可能
# 在别的 CPU 上发出，之后的一小段回包就换了队列，所以只要求绝大部分
for k in 0 1 2 3; do
    check_case "绑在 CPU $k 的下载：16 MiB 里的绝大部分由线程 io-io$((k % 2)) 从 TAP 读出"
    io0="$(moved_mib RCHAR $k io-io0)" io1="$(moved_mib RCHAR $k io-io1)"
    [ $((k % 2)) = 0 ] || { local t="$io0"; io0="$io1"; io1="$t"; }
    [ "$io0" -ge 12 ] && [ "$io1" -lt 4 ] && [ "$(moved_mib RCHAR $k io)" -lt 4 ] ||
        { CUR_BAD=1; echo "   FAIL MiB read by the pair's thread $io0, the other $io1, the main loop $(moved_mib RCHAR $k io)"; }
    [ "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep -cx "DOWN-${blob:-none}")" = 4 ] ||
        { CUR_BAD=1; echo "   FAIL not all downloads have the right content"; }
    end_case
done

check_case "4 个下载不断时改变队列对数 32 次，每次下载的内容都正确"
expect_line "GUEST-RC-0"
expect_line "CHANGED-32"
expect_re "^SUMS [0-9]+ ${blob:-none}"
[ "$(printf '%s\n' "$BOOT_OUT" | grep -c '^SUMS ')" = 1 ] ||
    { CUR_BAD=1; echo "   FAIL downloads differ"; }
expect_not "needs reset"
end_case
}

manual_guide() {
guide "磁盘：四个队列放在主循环、一个和两个 I/O 线程上（Arch guest，fio）" \
"python3 tests/blk_fio.py --devices virtio-blk-pci --rw randread --depths 32 --jobs 4 --bs 128 \\
    --iothreads 2 --dev-props '' --dev-props iothreads=io0 --dev-props iothreads=io0:io1" \
"每组一行：吞吐、每次 I/O 的 exit、整个 VMM 和 I/O 线程各用了多少 CPU"
guide "网卡：四对队列放在主循环、一个和两个 I/O 线程上，以及 vhost-net（Arch guest，iperf3 -P 4）" \
"python3 tests/net_iperf.py --devices virtio-net-pci --smp 4 --parallel 4 --netdev-props queues=4 \\
    --iothreads 2 --dev-props '' --dev-props iothreads=io0 --dev-props iothreads=io0:io1
python3 tests/net_iperf.py --devices virtio-net-pci --smp 4 --parallel 4 --netdev-props queues=4,vhost=on" \
"每组一行：两个方向的吞吐、整个 VMM 和 I/O 线程（vhost 时是它的内核线程）各用了多少 CPU"
}

main() {
    local mode="${1:-all}"

    if [ "$mode" = "--in-netns" ]; then
        in_netns
        return
    fi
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
