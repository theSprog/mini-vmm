#!/usr/bin/env bash
# tests/e2e/mem-backend.sh — 里程碑 mem-backend 的验收
#
#   guest RAM 可以由匿名内存、memfd 或 hugetlb memfd 承载；memfd 的 fd 能交给
#   别的进程共享同一份 guest RAM；hugetlb 后端占用的大页数等于 guest RAM 的
#   页数，大页不够时启动报错；prealloc 启动时分配全部 RAM；lock 锁住全部 RAM
#
# 用法：
#   VMLINUX=/path/to/vmlinux ./tests/e2e/mem-backend.sh       全部
#   VMLINUX=/path/to/vmlinux ./tests/e2e/mem-backend.sh -a    只跑自动用例
#   ./tests/e2e/mem-backend.sh -m                             只看人工指引
#
# 没设 VMLINUX 时只跑裸 payload 的用例。hugetlb 的 Linux 用例需要大页池里
# 有足够的空闲页，不够时 SKIP 并给出预留命令；池子在 host 重启后清空。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

SERIAL64="$ROOT/build/serial64.bin"
INITRD="$ROOT/build/initramfs.cpio.gz"
VMLINUX="${VMLINUX:-}"
MEM_PEER="$ROOT/tests/mem_peer.py"
# Linux guest 的 RAM：内核加 initramfs 启动到 shell 只碰其中一部分，
# 不预分配时 RSS 明显低于它，这是 prealloc 用例的对照
LINUX_MEM_MIB=256

meminfo() { awk -v k="$1:" '$1 == k { print $2 }' /proc/meminfo; }

# guest 写一个页对齐的标记：新建的 tmpfs 文件独占一页，页里只有标记和 0。
# 标记由算术展开生成，回显的命令行里没有它，host 只会找到文件那一页
MARK_CMD='printf "MB%dZ" $((6*7*1000003)) > /tmp/mark'
MARK=MB42000126Z
# host 改写标记开头，guest 读回 PEER000126Z；命令行里只有 PEER，判据串只能
# 来自 guest 读到的文件内容
PEER_CMD="python3 -I $MEM_PEER \$VMM_PID $MARK PEER"
READ_CMD='cat /tmp/mark; echo'

# VMM 进程常驻的 shmem 是否覆盖了整个 guest RAM。输出 SHMEM-full 或 SHMEM-partial，
# 命令行里只有 SHMEM-$(...)，判据串只能来自执行结果
SHMEM_CMD="echo SHMEM-\$( [ \$(awk '/^RssShmem:/ { print \$2 }' /proc/\$VMM_PID/status) -ge $((LINUX_MEM_MIB * 1024)) ] && echo full || echo partial)"

# ------------------------------------------------------------------
payload_tests() {

head1 "lock：RLIMIT_MEMLOCK 正好够和差一页（裸 payload）"

# 判据不看 VMM 自己报的状态：软限制正好等于 RAM 时能启动、少一页就失败，
# 说明锁住的恰好是整块 RAM。软限制只能在硬限制以内调
local hard
hard="$(prlimit --pid $$ --memlock --raw --noheadings -o HARD)"
if [ "$hard" != "unlimited" ] && [ "$hard" -lt $((32 << 20)) ]; then
    skip_case "lock" "RLIMIT_MEMLOCK hard limit is below 32 MiB"
else
    local b
    for b in anon memfd; do
        run_case "$b,lock=on：软限制等于 32MiB RAM 时启动" \
            prlimit --memlock=$((32 << 20)): -- \
            "$VMM" --mode long64 --mem 32M --mem-backend $b,lock=on "$SERIAL64"
        expect_rc 0
        expect_has "guest RAM: 32 MiB, $b, locked"
        expect_has "guest wrote port 0x10: 0x53"
        end_case
    done

    run_case "anon,lock=on：软限制差一页时启动失败，报出限制值" \
        prlimit --memlock=$(((32 << 20) - 4096)): -- \
        "$VMM" --mode long64 --mem 32M --mem-backend anon,lock=on "$SERIAL64"
    expect_rc 1
    expect_has "mlock guest RAM (32 MiB): Cannot allocate memory"
    expect_has "RLIMIT_MEMLOCK soft limit: 32764 KiB"
    expect_not "guest wrote port"
    end_case
fi

head1 "hugetlb：大小不对齐、大页不够时启动报错（裸 payload）"

if [ -z "$(meminfo HugePages_Total)" ]; then
    skip_case "hugetlb" "host kernel has no hugetlbfs (CONFIG_HUGETLBFS)"
    return
fi
local hpk avail
hpk="$(meminfo Hugepagesize)"

run_case "--mem 不是大页的整数倍" \
    "$VMM" --mode long64 --mem $((hpk + 4))K --mem-backend memfd,hugetlb=on "$SERIAL64"
expect_rc 1
expect_has "--mem must be a multiple of the huge page size ($hpk KiB)"
end_case

# 比池里可用的多要一页：必须在启动时报错，而不是 guest 碰到缺的那一页时
# VMM 被 SIGBUS 杀掉（退出码 135）
avail=$(( $(meminfo HugePages_Free) - $(meminfo HugePages_Rsvd) ))
run_case "要的大页比池里可用的多一页（可用 $avail 页）" \
    "$VMM" --mode long64 --mem $(((avail + 1) * hpk))K --mem-backend memfd,hugetlb=on "$SERIAL64"
expect_rc 1
expect_has "not enough free huge pages"
expect_not "guest wrote port"
end_case
}

# guest_shell 跑一次 Linux guest，结果放进 CUR_*。$1 是用例名，$2 是
# --mem-backend 的值，其余是 guest_shell 的步骤参数
linux_case() {
    local name="$1" backend="$2"
    shift 2
    CUR_NAME="$name"
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 120 "$@" --stop 'poweroff -f' \
        -- "$VMM" --mode linux --mem ${LINUX_MEM_MIB}M --mem-backend "$backend" \
        --initrd "$INITRD" "$VMLINUX" 2>&1)"
    CUR_RC=$?
    expect_rc 0
    expect_has "guest requested poweroff via ACPI S5"
    expect_not "Kernel panic"
}

linux_tests() {

head1 "memfd：host 进程共享 guest RAM，prealloc 前后的驻留量"

linux_case "memfd：host 进程经 /proc/PID/fd 映射 guest RAM 改写 guest 的文件" memfd \
    --cmd "$MARK_CMD" --host "$PEER_CMD" --cmd "$READ_CMD" --host "$SHMEM_CMD"
expect_has "guest RAM: $LINUX_MEM_MIB MiB, memfd"
expect_has "MEMPEER ok"
expect_has "PEER000126Z"
# 对照：不预分配时 guest 只碰到一部分 RAM
expect_has "SHMEM-partial"
end_case

linux_case "memfd,prealloc=on：启动时整个 guest RAM 已驻留" memfd,prealloc=on \
    --host "$SHMEM_CMD"
expect_has "guest RAM: $LINUX_MEM_MIB MiB, memfd, prealloc"
expect_has "SHMEM-full"
end_case

head1 "hugetlb：占用的大页数等于 guest RAM，fd 同样可以共享"

local hpk need avail
hpk="$(meminfo Hugepagesize)"
if [ -z "$hpk" ]; then
    skip_case "hugetlb guest" "host kernel has no hugetlbfs (CONFIG_HUGETLBFS)"
    return
fi
need=$((LINUX_MEM_MIB * 1024 / hpk))
avail=$(( $(meminfo HugePages_Free) - $(meminfo HugePages_Rsvd) ))
if [ "$avail" -lt "$need" ]; then
    skip_case "hugetlb guest" "needs $need free huge pages, $avail available: sudo sysctl vm.nr_hugepages=$(( $(meminfo HugePages_Total) + need - avail ))"
    return
fi

# 占用 = 已分配出去的 + 已预留还没分配的 = Total - Free + Rsvd
# （Documentation/admin-guide/mm/hugetlbpage.rst）。不预分配时 guest 没碰过的
# 页处于预留状态，两部分合起来必须正好是 guest RAM 的页数
export HP_USED0=$(( $(meminfo HugePages_Total) - $(meminfo HugePages_Free) + $(meminfo HugePages_Rsvd) ))
HP_CMD="echo HUGE-USED-\$(( \$(awk '/^HugePages_Total:/ { t = \$2 } /^HugePages_Free:/ { f = \$2 } /^HugePages_Rsvd:/ { r = \$2 } END { print t - f + r }' /proc/meminfo) - HP_USED0 ))"
linux_case "memfd,hugetlb=on：占用 $need 个大页，host 进程同样能改写 guest 的文件" \
    memfd,hugetlb=on \
    --cmd "$MARK_CMD" --host "$PEER_CMD" --cmd "$READ_CMD" --host "$HP_CMD"
expect_has "guest RAM: $LINUX_MEM_MIB MiB, memfd, hugetlb"
expect_has "HUGE-USED-$need"
expect_has "MEMPEER ok"
expect_has "PEER000126Z"
end_case
}

auto_tests() {
    payload_tests

    if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
        skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
        return
    fi
    initrd_ready "$INITRD" || {
        skip_case "initramfs" "tools/build_initramfs.sh failed"
        return
    }
    linux_tests
}

manual_guide() {
guide "用 hugetlb 后端启动，在 host 上看大页的去向" \
"grep -E 'HugePages_(Total|Free|Rsvd)' /proc/meminfo
./build/vmm --mode linux --mem 256M --mem-backend memfd,hugetlb=on \\
    --initrd build/initramfs.cpio.gz \$VMLINUX
# 另一个终端
grep -E 'HugePages_(Total|Free|Rsvd)' /proc/meminfo" \
"启动后 Free 减少的页数加上 Rsvd 增加的页数等于 128（256MiB / 2MiB）。
guest 里分配并写满一块内存后 Rsvd 下降、Free 同步下降，总和不变：
预留在 mmap 时一次做完，之后只是把预留的页兑现"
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

main "${1:-all}"
