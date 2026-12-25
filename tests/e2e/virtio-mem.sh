#!/usr/bin/env bash
# tests/e2e/virtio-mem.sh — 里程碑 virtio-mem 的验收
#
#   没改过的 Linux virtio_mem 驱动和内存热插拔：
#     monitor 提高目标后，guest 的 MemTotal 恰好变大那么多，用得满；降低目标后变回去，host
#     上这段内存一个字节都不占，guest 一直留着的文件被迁走、内容不变
#     guest 腾不出内存时只拔出一部分，正在用的内存不受影响，腾出来之后再要求就全部拔出
#     各种后端都能访问插上的内存：VMM 自己、vhost-user（另一个进程）、vhost（内核，按内存
#     表翻译）、vDPA 设备（按 IOTLB 翻译）；拔出再插回来之后仍然能
#     匿名内存与 memfd，PCI 与 MMIO，两个设备，整机复位
#
# 用法：
#   ./tests/e2e/virtio-mem.sh       全部
#   ./tests/e2e/virtio-mem.sh -a    只跑自动用例
#   ./tests/e2e/virtio-mem.sh -m    只看人工指引
#
# 请求的格式和每一种拒绝由单元测试 virtio_mem_test 验证，块的状态、监听者的次序和还页由
# mem_plug_test 验证，内存表和 IOTLB 的内容由各个后端自己的单元测试验证。
#
# guest 的内核参数 memhp_default_state 决定驱动加进来的内存怎样用。online_movable 只放能迁
# 移的页，保证拔得出来；online_kernel 让内核自己的数据也用它，socket 的 buffer、块设备的请求
# 才会落在插上的内存里。256 MiB 的 guest 没有 4 GiB 以上的内存，插上的内存全在那里，内核又
# 优先从高处分配，所以两种用法下新的分配都先用插上的内存。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
WORK="$(mktemp -d)"
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"
PEER="python3 $ROOT/tests/vsock_peer.py"
BLK_BACKEND="$ROOT/build/vhost-user-blk"
BLK_PID=""
trap '[ -n "$BLK_PID" ] && kill "$BLK_PID" 2>/dev/null; rm -rf "$WORK"' EXIT

# CID 整台 host 共用，按进程号取
CID=$((2000000 + $$))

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

# 输出里标记 $1 后面的内容，没有时是空
val() { printf '%s' "$BOOT_OUT" | tr -d '\r' | sed -n "s/^$1-\([0-9a-f][0-9a-f]*\)\$/\1/p" | tail -n 1; }

# expect_num 说明 数 比较 数：test 的整数比较，数是空的也算失败
expect_num() {
    if ! [ "${2:-x}" "$3" "${4:-x}" ] 2>/dev/null; then
        printf '   %sFAIL%s %s: %s %s %s does not hold\n' "$C_RED" "$C_RST" "$1" "${2:-none}" "$3" "${4:-none}"
        CUR_BAD=1
    fi
}

# 两个标记的差。缺一个时什么都不输出，交给 expect_num 报告
diff_of() {
    local a b
    a="$(val "$1")"; b="$(val "$2")"
    [ -n "$a" ] && [ -n "$b" ] && echo $((a - b))
}

# ---- host 一侧的步骤，都在 guest_shell.py 的 --host 里执行 ----

# VMM 此刻占用的物理内存，MiB
RSS='rss() { awk "/^VmRSS/{print int(\$2 / 1024)}" /proc/$VMM_PID/status; }; '
report_rss() { echo "$RSS echo $1-\$(rss)"; }

# 长度是 $2 MiB 的那个 guest 内存文件此刻占多少 KiB。匿名内存时什么都不输出
report_file() {
    echo "for f in /proc/\$VMM_PID/fd/*; do case \$(readlink \$f) in /memfd:guest-ram*) [ \$(stat -L -c %s \$f) = $(($2 << 20)) ] && echo $1-\$((\$(stat -L -c %b \$f) / 2));; esac; done; true"
}

# 等 monitor $1 的设备 $2 插上的恰好是 $3 MiB，打印最后的状态。上限兜的是驱动做不到
wait_plugged() {
    echo "for i in \$(seq 200); do $CLIENT $1 'info virtio-mem' > $WORK/info; grep -q \"$2: .*plugged $3 MiB\" $WORK/info && break; sleep 0.1; done; cat $WORK/info"
}
set_size() { echo "$CLIENT $1 'virtio-mem $2 $3' && $(wait_plugged "$1" "$2" "$3")"; }

# ---- guest 一侧 ----
TOTAL='t() { awk "/^MemTotal/{print int(\$2 / 1024)}" /proc/meminfo; }; '
# 等到整个 guest 恰好有 $1 个内存块在线，每块 128 MiB。驱动先向设备申请、再把内存交给内核
# 上线，所以设备说插好了的时候 MemTotal 可能还差最后一块。上限兜的是上线失败
ONLINE='u() { for i in $(seq 200); do [ $(grep -lx online /sys/devices/system/memory/memory*/state | wc -l) = $1 ] && break; usleep 100000; done; }'
OOMS='o() { awk "/^oom_kill /{print \$2}" /proc/vmstat; }; '
SHA='s() { sha256sum < $1 | cut -c1-64; }; '

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

local CASE_TIMEOUT=30 SOCK_CID=$((CID + 1))
run_case "缺属性、大小不对、排在 vhost 设备后面：启动时报错" bash -c '
    run() { "$@" --initrd "$INITRD" "$VMLINUX"; echo "RC-$?"; }
    export INITRD=$2 VMLINUX=$3; b="--mode linux --mem 64M --device virtio-mem"
    run "$1" $b-pci,size=128M
    run "$1" $b-pci,id=m
    run "$1" $b-mmio,id=m,size=128M,block-size=3M
    run "$1" $b-pci,id=m,size=128M,requested-size=256M
    run "$1" $b-pci,id=m,size=128M,blocksize=2M
    [ -w /dev/vhost-vsock ] || { echo "after another device: skipped"; exit; }
    run "$1" --mode linux --mem 64M --device virtio-vsock-pci,vhost=on,guest-cid=$4 \
        --device virtio-mem-pci,id=m,size=128M' _ "$VMM" "$INITRD" "$VMLINUX" "$SOCK_CID"
expect_has "missing property 'id'"
expect_has "missing property 'size'"
expect_has "block-size must be a power of two and at least 2 MiB"
expect_has "requested-size is larger than size"
expect_has "unknown property 'blocksize'"
expect_re 'devices that add memory must come before it|after another device: skipped'
expect_line "RC-1"
expect_not "RC-0"
expect_not "Linux version"
end_case
}

# ------------------------------------------------------------------
# 256 MiB 的 guest，最多再插 512 MiB。文件系统 /m 能用到九成内存，keep 一直留着，fill 用来
# 把插上的内存写满
size_tests() {
local type="$1" back="$2" name="$3" m="$WORK/mon-$2" keep blocks=2; shift 3
case "$*" in *id=n,*) blocks=3 ;; esac      # 开机时的 256 MiB，加上设备 n 的 128 MiB

head1 "改变大小：$name"
boot --host "$(wait_plugged "$m" m 128)" \
     --cmd "dmesg -n 1; $TOTAL $SHA $ONLINE" \
     --cmd "u $((blocks + 1)); echo TOTAL0-\$(t)" \
     --host "$(set_size "$m" m 512)" \
     --cmd "u $((blocks + 4)); echo TOTAL1-\$(t)" \
     --cmd 'mkdir /m; mount -t tmpfs -o size=600m none /m; head -c 41943040 /dev/urandom > /m/keep; echo KEEP-$(s /m/keep); dd if=/dev/zero of=/m/fill bs=1M count=440 2>/dev/null; echo FILL-$?' \
     --host "$(report_rss RSSFULL); $(report_file FILEFULL 512)" \
     --cmd 'rm /m/fill' \
     --host "$(set_size "$m" m 0)" \
     --host "$(report_rss RSSSMALL); $(report_file FILESMALL 512)" \
     --cmd 'echo TOTAL2-$(t); echo KEEP1-$(s /m/keep); grep -c "System RAM (virtio_mem)" /proc/iomem | sed s/^/RANGES-/' \
     --host "$(set_size "$m" m 256)" \
     --cmd "u $((blocks + 2)); echo TOTAL3-\$(t)" \
     --cmd 'echo KEEP2-$(s /m/keep)' \
     --cmd 'reboot -f' \
     --host "$(wait_plugged "$m" m 256)" \
     --cmd "dmesg -n 1; $TOTAL $ONLINE" \
     --cmd "u $((blocks + 2)); echo TOTAL4-\$(t)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 256M --mem-backend "$back" --monitor "$m" \
        --device "$type,id=m,size=512M,requested-size=128M" "$@" \
        --append memhp_default_state=online_movable --initrd "$INITRD" "$VMLINUX"
keep="$(val KEEP)"

check_case "128 → 512 MiB：guest 多出 384 MiB，写得满"
expect_rc 0
expect_re 'm: requested 512 MiB, plugged 512 MiB, of 512 MiB in blocks of 2 MiB'
expect_num "memory the guest got" "$(diff_of TOTAL1 TOTAL0)" -eq 384
expect_line "FILL-0"
expect_num "RSS with the memory in use" "$(val RSSFULL)" -gt 480
end_case

check_case "512 → 0 MiB：guest 少了 512 MiB，host 收回内存，留着的文件内容不变"
expect_re 'm: requested 0 MiB, plugged 0 MiB'
expect_num "memory the guest gave up" "$(diff_of TOTAL1 TOTAL2)" -eq 512
expect_num "RSS went down by" "$(diff_of RSSFULL RSSSMALL)" -gt 300
if [ "$back" = memfd ]; then
    expect_num "file of the region before, KiB" "$(val FILEFULL)" -gt 307200
    expect_num "file of the region after, KiB" "$(val FILESMALL)" -eq 0
    expect_re 'n: requested 128 MiB, plugged 128 MiB'
else
    expect_line "RANGES-0"
fi
expect_line "KEEP1-${keep:-none}"
end_case

check_case "0 → 256 MiB：拔出过的块可以再插；整机复位后新的驱动从头插上"
expect_num "plugged again" "$(diff_of TOTAL3 TOTAL2)" -eq 256
expect_line "KEEP2-${keep:-none}"
expect_num "the same after the reset" "$(val TOTAL4)" -eq "$(val TOTAL3)"
expect_not "needs reset"
expect_not "Kernel panic"
end_case
}

# ------------------------------------------------------------------
# guest 用着 350 MiB，只靠自己的 256 MiB 放不下，所以插上的 512 MiB 不可能全部拔出
busy_tests() {
local m="$WORK/mon-busy" file

head1 "guest 腾不出内存"
boot --host "$(wait_plugged "$m" m 512)" \
     --cmd "dmesg -n 1; $SHA $OOMS mkdir /m; mount -t tmpfs -o size=600m none /m; head -c 367001600 /dev/urandom > /m/f; echo FILE-\$(s /m/f)" \
     --host "$CLIENT $m 'virtio-mem m 0'; for i in \$(seq 200); do $CLIENT $m 'info virtio-mem' > $WORK/info; grep -q 'plugged 512 MiB' $WORK/info || break; sleep 0.1; done" \
     --cmd 'echo FILE1-$(s /m/f); echo OOM-$(o)' \
     --host "$CLIENT $m 'info virtio-mem' | sed -n 's/.*plugged \([0-9]*\) MiB.*/LEFT-\1/p'" \
     --cmd 'rm /m/f' \
     --host "$(set_size "$m" m 0)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 256M --monitor "$m" \
        --device virtio-mem-pci,id=m,size=512M,requested-size=512M \
        --append memhp_default_state=online_movable --initrd "$INITRD" "$VMLINUX"
file="$(val FILE)"

check_case "目标是 0：能拔的拔掉，用着的留下，文件不受影响，没有进程被杀"
expect_rc 0
expect_num "some of it is gone" "$(val LEFT)" -lt 512
expect_num "but not what is in use" "$(val LEFT)" -ge 100
expect_line "FILE1-${file:-none}"
expect_line "OOM-0"
end_case

check_case "删掉文件再要求一次：全部拔出"
expect_re 'm: requested 0 MiB, plugged 0 MiB'
end_case
}

# ------------------------------------------------------------------
# vDPA 磁盘的 /dev 节点；没有、没绑到 vhost_vdpa 或当前用户打不开时为空
vdpa_blk_node() {
    local d node
    for d in /sys/bus/vdpa/devices/vdpa-blk0/vhost-vdpa-*; do
        [ -e "$d" ] || continue
        node="/dev/${d##*/}"
        [ -r "$node" ] && [ -w "$node" ] && echo "$node"
    done
}

# 三轮：插上之后，拔出之后，再插上之后。每一轮对每块盘写 32 MiB 新的随机数据再读回来，都是
# direct I/O；vsock 两个方向各传 16 MiB
backend_round() {   # $1 轮次，$2 盘的个数
    local r="$1" i
    ROUND=()
    for i in $(seq "$2"); do
        ROUND+=(--cmd "d=\$(eval echo \\\$DISK$i); dd if=/dev/urandom of=/m/a bs=1M count=32 2>/dev/null; dd if=/m/a of=\$d bs=1M oflag=direct 2>/dev/null; dd if=\$d of=/m/b bs=1M count=32 iflag=direct 2>/dev/null; cmp /m/a /m/b && echo DISK$i-$r-SAME; rm /m/a /m/b")
    done
    [ -n "$VSOCK" ] || return
    ROUND+=(--cmd "head -c 16777216 /dev/urandom > /m/up; echo UP$r-\$(s /m/up); ( (vsock listen 500$r < /m/up > /m/down; touch /tmp/done$r) & )"
            --host "$PEER connect cid:$CID 500$r --send $WORK/down --recv $WORK/up$r"
            --cmd "until [ -e /tmp/done$r ]; do usleep 10000; done; echo DOWN$r-\$(s /m/down); rm /m/up /m/down")
}

backend_tests() {
local m="$WORK/mon-be" i r n=2 steps=() devs=() node vu="$WORK/vu.sock"

head1 "后端访问插上的内存"
truncate -s 64M "$WORK/a.img" "$WORK/b.img"
head -c 16777216 /dev/urandom > "$WORK/down"
"$BLK_BACKEND" --socket-path="$vu" --blk-file="$WORK/b.img" 2> "$WORK/vu.log" &
BLK_PID=$!
# 上限兜的是它起不来
for i in $(seq 100); do [ -S "$vu" ] && break; sleep 0.05; done

node="$(vdpa_blk_node)"
if [ -n "$node" ]; then
    n=3
    devs+=(--device "virtio-blk-pci,vdpa=$node")
fi
VSOCK=""
if [ -r /dev/vhost-vsock ] && [ -w /dev/vhost-vsock ]; then
    VSOCK=1
    devs+=(--device "virtio-vsock-pci,vhost=on,guest-cid=$CID")
fi
for r in 1 2 3; do
    backend_round "$r" "$n"
    steps+=("${ROUND[@]}")
    [ "$r" = 1 ] && steps+=(--host "$CLIENT $m 'virtio-mem m 0'; for i in \$(seq 100); do $CLIENT $m 'info virtio-mem' > $WORK/info; [ \$(sed -n 's/.*plugged \([0-9]*\) MiB.*/\1/p' $WORK/info) -lt 384 ] && break; sleep 0.1; done; sed -n 's/.*plugged \([0-9]*\) MiB.*/LEFT-\1/p' $WORK/info")
    [ "$r" = 2 ] && steps+=(--host "$(set_size "$m" m 512)")
done
boot --host "$(wait_plugged "$m" m 512)" \
     --cmd "dmesg -n 1; $SHA mkdir /m; mount -t tmpfs -o size=100m none /m; DISK1=/dev/vda; DISK2=/dev/vdb; DISK3=/dev/vdc" \
     "${steps[@]}" \
     --cmd 'dmesg | grep -ciE "i/o error|virtio.*(error|broken)" | sed s/^/ERRORS-/' \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 256M --mem-backend memfd --monitor "$m" \
        --drive id=d,file="$WORK/a.img" --device virtio-mem-pci,id=m,size=512M,requested-size=512M \
        --device virtio-blk-pci,drive=d --device virtio-blk-pci,vhost-user="$vu" "${devs[@]}" \
        --append memhp_default_state=online_kernel --initrd "$INITRD" "$VMLINUX"

for i in "1 virtio-blk，VMM 自己访问" "2 vhost-user-blk，另一个进程访问" "3 vDPA 磁盘，设备访问"; do
    if [ "${i%% *}" -gt "$n" ]; then
        skip_case "${i#* }" "run 'sudo tools/setup_vdpa.sh' (devices vanish on reboot)"
        continue
    fi
    check_case "${i#* }：插上、拔出、再插上之后，写进去的都读得回来"
    expect_rc 0
    for r in 1 2 3; do expect_line "DISK${i%% *}-$r-SAME"; done
    expect_num "memory left after the unplug" "$(val LEFT)" -lt 384
    expect_line "ERRORS-0"
    end_case
done

if [ -z "$VSOCK" ]; then
    skip_case "vhost-vsock，内核访问" "needs read-write access to /dev/vhost-vsock"
    return
fi
check_case "vhost-vsock，内核访问：每一次两个方向的数据都完整"
expect_rc 0
for r in 1 2 3; do
    expect_line "DOWN$r-$(sha256sum < "$WORK/down" | cut -d' ' -f1)"
    expect_line "UP$r-$(sha256sum < "$WORK/up$r" | cut -d' ' -f1)"
done
expect_not "needs reset"
end_case
}

guest_ready() {
    if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
        skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
        return 1
    fi
    initrd_ready "$INITRD" || {
        skip_case "initramfs" "tools/build_initramfs.sh failed"
        return 1
    }
}

auto_tests() {
guest_ready || return
cmdline_tests
size_tests virtio-mem-pci anon "PCI，匿名内存"
size_tests virtio-mem-mmio memfd "MMIO，memfd，旁边还有一个设备" \
    --device virtio-mem-pci,id=n,size=128M,requested-size=128M
busy_tests
backend_tests
}

manual_guide() {
guide "看着 guest 的内存变多变少" \
"./build/vmm --mode linux --mem 1G --monitor /tmp/mon --device virtio-mem-pci,id=m,size=4G --append memhp_default_state=online_movable --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
    guest 里：while sleep 1; do free -m | sed -n 2p; done
    另一个终端：python3 tests/monitor_client.py /tmp/mon 'virtio-mem m 2048' 'info virtio-mem'
    然后：python3 tests/monitor_client.py /tmp/mon 'virtio-mem m 0'" \
"total 先多 2048，再回到原来的值"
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
