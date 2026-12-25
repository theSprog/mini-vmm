#!/usr/bin/env bash
# tests/e2e/virtio-balloon.sh — 里程碑 virtio-balloon 的验收
#
#   没改过的 Linux virtio_balloon 驱动和内存管理：
#     monitor 降低目标后，guest 的 MemTotal 变小，host 上 VMM 进程的 RSS 下降；目标恢复后
#     guest 能重新用满内存，一直留着的文件内容不变
#     info balloon 里的数字是 guest 现报的
#     空闲页上报打开时，guest 释放内存之后 RSS 自己下降；关着的时候不下降，作对照
#     guest 内存耗尽时，允许与不允许驱动自己放气的差别
#     匿名内存与 memfd，PCI 与 MMIO，整机复位，没有驱动
#
# 用法：
#   ./tests/e2e/virtio-balloon.sh       全部
#   ./tests/e2e/virtio-balloon.sh -a    只跑自动用例
#   ./tests/e2e/virtio-balloon.sh -m    只看人工指引
#
# 请求的格式、畸形的请求、统计的超时由单元测试 virtio_balloon_test 验证，还页本身由
# mem_test 验证。
#
# 为什么用 RSS 判断：页还给 host 这件事只有 host 自己的账目能证明，设备说它还了不算。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"

BOOT_OUT=""
BOOT_RC=0

boot() {
    BOOT_OUT="$(python3 "$GUEST_SHELL" --timeout 90 "$@" 2>&1)"
    BOOT_RC=$?
}

check_case() {
    CUR_NAME="$1"
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    CUR_OUT="$BOOT_OUT"
    CUR_RC=$BOOT_RC
}

# 输出里标记 $1 后面的数字，没有时是空
val() { printf '%s' "$BOOT_OUT" | tr -d '\r' | sed -n "s/^$1-\([0-9][0-9]*\)\$/\1/p" | tail -n 1; }

# expect_num 说明 数 比较 数：test 的整数比较，数是空的也算失败
expect_num() {
    if ! [ "${2:-x}" "$3" "${4:-x}" ] 2>/dev/null; then
        printf '   %sFAIL%s %s: %s %s %s does not hold\n' "$C_RED" "$C_RST" "$1" "${2:-none}" "$3" "${4:-none}"
        CUR_BAD=1
    fi
}

# 两个标记的差，除以 $3。缺一个时什么都不输出，交给 expect_num 报告
diff_of() {
    local a b
    a="$(val "$1")"; b="$(val "$2")"
    [ -n "$a" ] && [ -n "$b" ] && echo $(((a - b) / ${3:-1}))
}

# ---- host 一侧的步骤，都在 guest_shell.py 的 --host 里执行 ----

# VMM 此刻占用的物理内存，MiB
RSS='rss() { awk "/^VmRSS/{print int(\$2 / 1024)}" /proc/$VMM_PID/status; }; '
report_rss() { echo "$RSS echo $1-\$(rss)"; }

# 等 RSS 降到 $2 MiB 以下再报告。没有降到时照样报告，由断言判断；上限兜的是它不会发生
wait_rss() {
    echo "$RSS for i in \$(seq 150); do [ \$(rss) -lt $2 ] && break; sleep 0.1; done; echo $1-\$(rss)"
}

# 把目标设成 $2 MiB，等驱动做到。驱动 4 KiB 一页地要，内存紧张时会停下再试
set_size() {
    echo "$CLIENT $1 \"balloon $2\"; for i in \$(seq 200); do $CLIENT $1 'info balloon' > $WORK/info; grep -q \"actual $2 MiB\" $WORK/info && break; sleep 0.1; done; cat $WORK/info"
}

# ---- guest 一侧 ----
TOTAL='t() { awk "/^MemTotal/{print int(\$2 / 1024)}" /proc/meminfo; }; '
fill() { echo "dd if=/dev/zero of=/tmp/fill bs=1M count=$1 2>/dev/null; echo FILL-\$?; rm /tmp/fill"; }

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

local CASE_TIMEOUT=30
if ! guest_ready; then return; fi
run_case "第二个气球、hugetlb 后端、拼错的属性：启动时报错" bash -c '
    run() { "$@" --initrd "$INITRD" "$VMLINUX"; echo "RC-$?"; }
    export INITRD=$2 VMLINUX=$3; b=virtio-balloon
    run "$1" --mode linux --mem 64M --device $b-pci --device $b-mmio
    run "$1" --mode linux --mem 64M --device $b-pci,free-page-reports=on
    run "$1" --mode linux --mem 64M --device $b-pci,deflate-on-oom=maybe' _ "$VMM" "$INITRD" "$VMLINUX"
expect_has "the VM already has a balloon"
expect_has "free-page-reports"
expect_has "deflate-on-oom"
expect_line "RC-1"
expect_not "RC-0"
expect_not "Linux version"
end_case
}

# ------------------------------------------------------------------
# 512 MiB 的 guest，先写 180 MiB 的文件再删掉：host 不知道它们已经空闲。/tmp 最多用内存的
# 一半
size_tests() {
local type="$1" back="$2" name="$3" m="$WORK/mon-$2" full small again total0 total2
local img="$WORK/disk.img" blocks='b() { for f in /proc/$VMM_PID/fd/*; do case $(readlink $f) in /memfd:guest-ram*) echo $(($(stat -L -c %b $f) / 2048));; esac; done; }; '

head1 "目标大小：$name"
[ -f "$img" ] || head -c 32M /dev/urandom > "$img"
boot --cmd "dmesg -n 1; $TOTAL head -c 20971520 /dev/urandom > /tmp/keep; echo KEEP-\$(sha256sum < /tmp/keep | cut -c1-64); $(fill 180); echo TOTAL0-\$(t)" \
     --host "$(report_rss RSSFULL); $blocks echo FILEFULL-\$(b)" \
     --host "$(set_size "$m" 128); $(report_rss RSSSMALL); $blocks echo FILESMALL-\$(b)" \
     --cmd "$TOTAL echo TOTAL1-\$(t); echo KEEP1-\$(sha256sum < /tmp/keep | cut -c1-64)" \
     --host "$(set_size "$m" 512)" \
     --cmd "$TOTAL echo TOTAL2-\$(t); $(fill 180); echo KEEP2-\$(sha256sum < /tmp/keep | cut -c1-64)" \
     --host "$(report_rss RSSAGAIN)" \
     --cmd "( (for i in 1 2 3 4 5 6 7 8; do dd if=/dev/vda bs=1M iflag=direct 2>/dev/null | sha256sum | cut -c1-64; done > /tmp/io; touch /tmp/iodone) & )" \
     --host "for s in 160 400 160 400 200; do $(set_size "$m" '$s') > /dev/null; done; cat $WORK/info" \
     --cmd "until [ -e /tmp/iodone ]; do usleep 10000; done; echo IO-\$(sort /tmp/io | uniq -c | tr -s ' ' -); echo KEEP3-\$(sha256sum < /tmp/keep | cut -c1-64)" \
     --cmd "reboot -f" \
     --cmd "dmesg -n 1; $TOTAL for i in \$(seq 200); do [ \$(t) -lt 220 ] && break; usleep 100000; done; echo TOTAL3-\$(t)" \
     --host "$(set_size "$m" 200)" \
     --stop "poweroff -f" \
     -- "$VMM" --mode linux --smp 2 --mem 512M --mem-backend "$back" --monitor "$m" \
        --drive id=d,file="$img",readonly=on --device virtio-blk-pci,drive=d \
        --device "$type" --initrd "$INITRD" "$VMLINUX"
full="$(val RSSFULL)"; small="$(val RSSSMALL)"; again="$(val RSSAGAIN)"
total0="$(val TOTAL0)"; total2="$(val TOTAL2)"

check_case "balloon 128：guest 的内存少了 384 MiB，host 的 RSS 降到目标附近"
expect_rc 0
expect_re "$type: target 128 MiB, actual 128 MiB, of 512 MiB"
expect_num "memory the guest gave up" "$(diff_of TOTAL0 TOTAL1)" -eq 384
expect_num "RSS before" "$full" -gt 240
expect_num "RSS after" "$small" -lt 170
if [ "$back" = memfd ]; then
    expect_num "guest RAM file before" "$(val FILEFULL)" -gt 240
    expect_num "guest RAM file after" "$(val FILESMALL)" -le 128
fi
end_case

check_case "balloon 512：guest 重新用满内存，一直留着的数据没有变"
expect_re "$type: target 512 MiB, actual 512 MiB, of 512 MiB"
expect_num "guest total" "$total2" -eq "$total0"
expect_line "FILL-0"
expect_num "RSS grows again" "$again" -gt 240
for i in 1 2 3; do expect_line "KEEP$i-$(printf '%s' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^KEEP-//p')"; done
end_case

check_case "一边读磁盘一边反复充气放气，读到的内容一直正确"
expect_line "IO--8-$(sha256sum < "$img" | cut -d' ' -f1)"
expect_re "$type: target 200 MiB, actual 200 MiB, of 512 MiB"
# 目标太低时 guest 会杀掉读磁盘的进程，读到的内容就没有意义了
expect_re 'oom-kills +0'
expect_not "needs reset"
expect_not "Kernel panic"
end_case

check_case "整机复位后目标还在，新的驱动重新充气"
expect_num "guest total after the reset" "$(val TOTAL3)" -eq "$((${total0:-0} - 312))"
end_case
}

# ------------------------------------------------------------------
# guest 自己的 /proc/meminfo 是对照。两次查询之间 guest 拿走 100 MiB，第二次的数字必须
# 反映它：只报上次缓存的统计就会露馅，那时两次的差是 0。差不会正好是 100：MemFree 不算各
# CPU 缓存着的空闲页，它们随时可能回到伙伴系统
stats_tests() {
head1 "统计"
local m="$WORK/mon-stats" mark='s() { sed -n "s/^ *$2  *\([0-9]*\)\$/$1-\1/p" '"$WORK/info"'; }; '
boot --cmd 'dmesg -n 1; awk "/^MemTotal/{print \"GUESTTOTAL-\" \$2 * 1024}" /proc/meminfo' \
     --host "$CLIENT $m 'info balloon' > $WORK/info; cat $WORK/info; $mark s TOTAL total-memory; s FREEA free-memory" \
     --cmd 'dd if=/dev/zero of=/tmp/x bs=1M count=100 2>/dev/null; echo GUESTFREE-$(awk "/^MemFree/{print \$2 * 1024}" /proc/meminfo)' \
     --host "$CLIENT $m 'info balloon' > $WORK/info; $mark s FREEB free-memory; s CACHES disk-caches" \
     --host "$CLIENT $m @repeat:200:'info balloon'" \
     --cmd 'd=$(basename $(ls -d /sys/bus/virtio/drivers/virtio_balloon/virtio*)); echo $d > /sys/bus/virtio/drivers/virtio_balloon/unbind; echo UNBIND-$?' \
     --host "$CLIENT $m 'info balloon' 'balloon 300' 'balloon 0' 'balloon 513' 'balloon'" \
     --cmd 'echo $d > /sys/bus/virtio/drivers/virtio_balloon/bind; echo BIND-$?' \
     --host "$(set_size "$m" 300)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M --monitor "$m" --device virtio-balloon-pci \
        --initrd "$INITRD" "$VMLINUX"

check_case "info balloon 的数字和 guest 自己看到的一致，每次都是现报的"
expect_rc 0
expect_num "total memory" "$(val TOTAL)" -eq "$(val GUESTTOTAL)"
expect_num "100 MiB less is free" "$(diff_of FREEA FREEB 1048576)" -ge 50
expect_num "free memory is close to /proc/meminfo" "$(diff_of FREEB GUESTFREE 1048576)" -le 8
expect_num "and not far below it" "$(diff_of GUESTFREE FREEB 1048576)" -le 8
expect_num "the file counts as cache" "$(val CACHES)" -ge 104857600
expect_has "(x200): 200 OK, 0 ERR"
end_case

check_case "没有驱动时立刻回答；这时设的目标等驱动来了再生效，越界的参数被拒绝"
expect_line "UNBIND-0"
expect_has "no statistics: no driver is using the device"
expect_has "ERR balloon: '0' is not a number of MiB from 1 to 512"
expect_has "ERR balloon: '513' is not a number of MiB from 1 to 512"
expect_line "BIND-0"
expect_re 'target 300 MiB, actual 300 MiB, of 512 MiB'
end_case
}

# ------------------------------------------------------------------
# 上报由 guest 的分配器在空闲后等一会才发起，等多久是它的模块参数，这里调短。
# init_on_free=1 的 guest 要先协商 PAGE_POISON 才肯上报
report_boot() {     # $1 设备和属性，$2 内存后端，$3 额外的内核参数，$4 等 RSS 的步骤
    boot --cmd "dmesg -n 1; head -c 20971520 /dev/urandom > /tmp/keep; echo KEEP-\$(sha256sum < /tmp/keep | cut -c1-64); dd if=/dev/zero of=/tmp/fill bs=1M count=180 2>/dev/null; echo FULL-\$?" \
         --host "$(report_rss RSSFULL)" \
         --cmd 'rm /tmp/fill; echo FREE-$(awk "/^MemFree/{print int(\$2 / 1024)}" /proc/meminfo)' \
         --host "$4" \
         --host "$CLIENT $WORK/mon-r 'info balloon'" \
         --cmd "echo KEEP1-\$(sha256sum < /tmp/keep | cut -c1-64); $(fill 180); echo KEEP2-\$(sha256sum < /tmp/keep | cut -c1-64)" \
         --stop 'poweroff -f' \
         -- "$VMM" --mode linux --smp 2 --mem 512M --mem-backend "$2" --monitor "$WORK/mon-r" \
            --device "$1" --append "page_reporting.page_reporting_delay_ms=100 $3" \
            --initrd "$INITRD" "$VMLINUX"
}

check_report() {
    expect_rc 0
    expect_num "RSS with the file" "$(val RSSFULL)" -gt 240
    expect_line "FULL-0"
    expect_num "the guest has it back" "$(val FREE)" -gt 240
    expect_num "RSS after the file is gone" "$(val RSSFREED)" -lt 160
    expect_re 'actual 512 MiB, of 512 MiB'
    expect_re ' 0 MiB from the balloon, [1-9][0-9][0-9] MiB of reported free pages'
    expect_line "FILL-0"
    for i in 1 2; do expect_line "KEEP$i-$(printf '%s' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^KEEP-//p')"; done
    expect_not "needs reset"
}

reporting_tests() {
head1 "空闲页上报"
report_boot virtio-balloon-pci,free-page-reporting=on anon "" "$(wait_rss RSSFREED 160)"
check_case "guest 删掉 180 MiB 的文件，没有人下命令，host 的 RSS 自己降下来"
check_report
end_case

report_boot virtio-balloon-mmio,free-page-reporting=on memfd init_on_free=1 "$(wait_rss RSSFREED 160)"
check_case "MMIO、memfd、释放时清零内存的 guest：同样降下来"
check_report
end_case

# 上面两次启动里不到一秒就降完了，这里等 3 秒
report_boot virtio-balloon-pci anon "" "sleep 3; $(report_rss RSSFREED)"
check_case "对照：不开上报时，guest 的内存空闲了，host 的 RSS 不变"
expect_rc 0
expect_num "the guest has it back" "$(val FREE)" -gt 240
expect_num "RSS stays" "$(val RSSFREED)" -gt 240
expect_re ' 0 MiB from the balloon, 0 MiB of reported free pages'
end_case
}

# ------------------------------------------------------------------
# 留给 guest 120 MiB，然后一个进程要 200 MiB。tail 把没有换行的输入全部放在自己的堆里。
# overcommit_memory=1 让内核答应这次申请，到真的用时才发现内存不够
oom_boot() {
    boot --cmd "dmesg -n 1; echo 1 > /proc/sys/vm/overcommit_memory" \
         --host "$(set_size "$WORK/mon-oom" 160)" \
         --cmd 'head -c 209715200 /dev/zero | tail -c 209715200 | wc -c > /tmp/n; echo GOT-$(cat /tmp/n); echo KILLS-$(awk "/^oom_kill /{print \$2}" /proc/vmstat)' \
         --host "$CLIENT $WORK/mon-oom 'info balloon'" \
         --stop 'poweroff -f' \
         -- "$VMM" --mode linux --smp 2 --mem 512M --monitor "$WORK/mon-oom" --device "$1" \
            --initrd "$INITRD" "$VMLINUX"
}

oom_tests() {
head1 "guest 内存耗尽"
oom_boot virtio-balloon-pci
check_case "默认：气球不让步，要内存的进程被 guest 杀掉"
expect_rc 0
expect_line "GOT-0"
expect_num "processes killed" "$(val KILLS)" -ge 1
expect_re 'target 160 MiB, actual 160 MiB'
end_case

oom_boot virtio-balloon-pci,deflate-on-oom=on
check_case "deflate-on-oom=on：驱动自己拿回页，进程活了下来，目标不再满足"
expect_rc 0
expect_line "GOT-209715200"
expect_line "KILLS-0"
expect_re 'target 160 MiB, actual [23][0-9][0-9] MiB'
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
cmdline_tests
guest_ready || return
size_tests virtio-balloon-pci anon "PCI，匿名内存"
size_tests virtio-balloon-mmio memfd "MMIO，memfd"
stats_tests
reporting_tests
oom_tests
}

manual_guide() {
guide "看着 guest 的内存在 host 上出现和消失" \
"./build/vmm --mode linux --mem 2G --monitor /tmp/mon --device virtio-balloon-pci,free-page-reporting=on --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
    另一个终端：watch -n 0.5 'grep VmRSS /proc/\$(pgrep -nx vmm)/status'
    guest 里：dd if=/dev/zero of=/tmp/x bs=1M count=1000; rm /tmp/x" \
"写文件时 RSS 涨 1000 MiB，删掉之后几秒内降回去"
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
