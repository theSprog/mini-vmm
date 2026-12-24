#!/bin/sh
# tests/guest_fs_bench.sh — 在 guest 里对当前目录做一组文件操作，报告每种要多少次请求
# 和多长时间。放进共享目录里执行，用来对比不同的文件共享设备：
#
#   cp tests/guest_fs_bench.sh SHARE/ && 在 guest 里 cd /mnt && sh guest_fs_bench.sh
#
# 请求数取自 /proc/interrupts：操作一个接一个进行，每个请求完成时有一次中断。只需要
# BusyBox。

N=500

irqs() {
    awk '/virtio[0-9]*-req/ {for (i = 2; $i ~ /^[0-9]+$/; i++) s += $i} END {print s + 0}' /proc/interrupts
}

# 微秒。BusyBox 的 date 没有纳秒，精度是 10 毫秒，除以操作的个数
now() {
    awk "{printf \"%d\", \$1 * 1000000}" /proc/uptime
}

# 名字、操作的个数、命令
run() {
    a=$(irqs); t=$(now)
    eval "$3"
    t=$(($(now) - t)); a=$(($(irqs) - a))
    echo "BENCH $1: $(awk "BEGIN {printf \"%.1f\", $a / $2}") requests, $((t / $2)) us each"
}

run create $N 'for i in $(seq $N); do echo x > bench.$i; done'
run stat $N 'ls -l bench.* > /dev/null'
run stat-again $N 'ls -l bench.* > /dev/null'
run read $N 'for i in $(seq $N); do read -r x < bench.$i; done'
run read-again $N 'for i in $(seq $N); do read -r x < bench.$i; done'
run remove $N 'rm bench.*'
run write-1M 64 'dd if=/dev/zero of=bench bs=1M count=64 conv=fsync 2>/dev/null'
run overwrite-1M 64 'dd if=/dev/zero of=bench bs=1M count=64 conv=notrunc,fsync 2>/dev/null'
echo 3 > /proc/sys/vm/drop_caches
run read-1M 64 'dd if=bench of=/dev/null bs=1M 2>/dev/null'
run read-1M-again 64 'dd if=bench of=/dev/null bs=1M 2>/dev/null'
rm bench
