#!/usr/bin/env bash
# tests/e2e/guest-runner.sh — 在指定的内核上跑一个测试：内核报告、崩溃、卡死、失败各有退出码，在同步点上改 guest 的内存，和不加事件的基线对比
#
# 用法：./tests/e2e/guest-runner.sh [-a|-m]
#
# 每一种判定都让 guest 里真的发生那件事：sysrq 触发 panic、现场编译的模块打内核
# 报告、死循环、非零退出。调试内核的用例要一棵叠加了 tools/debug-kernel.config 的
# 内核，构建很慢，本 suite 不构建：GUEST_RUN_DEBUG_KERNEL 指向它的构建目录，
# 默认仓库下的 guest-kernel-debug/，没有就 SKIP。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

RUNNER="$ROOT/tools/guest_run/guest_run.py"
W="$ROOT/build/guest-runner-test"
DEBUG_KERNEL="${GUEST_RUN_DEBUG_KERNEL:-$ROOT/guest-kernel-debug}"

auto_tests() {
if [ -z "${BZIMAGE:-}" ]; then
    skip_case "guest-runner" "no guest kernel, build one with tools/build_guest_kernel.sh"
    return
fi
KDIR="$(cd "$(dirname "$BZIMAGE")/../../.." && pwd)"

rm -rf -- "$W"
mkdir -p "$W/programs"
P="$W/programs"

# program NAME：从 stdin 写一个测试脚本到程序目录
program() {
    { echo '#!/bin/sh'; cat; } > "$P/$1"
    chmod +x "$P/$1"
}

# $W/guest NAME [选项...] -- 命令...：在本项目钉住的内核上跑，结果在 $W/NAME。
# 是脚本而不是函数：run_case 经 timeout 起命令，执行不了 shell 函数
{
    echo '#!/usr/bin/env bash'
    printf 'RUNNER=%q KDIR=%q P=%q W=%q\n' "$RUNNER" "$KDIR" "$P" "$W"
    cat <<'EOF'
name="$1"
shift
exec python3 "$RUNNER" --kernel "$KDIR" --programs "$P" --results "$W/$name" --timeout 300 "$@"
EOF
} > "$W/guest"
chmod +x "$W/guest"

run_guest() {   # run_guest 用例名 NAME [选项...] -- 命令...
    local title="$1"
    shift
    run_case "$title" "$W/guest" "$@"
}

# build_bugmod KERNEL_BUILD_DIR：把故意打内核报告的模块编给这棵内核，放进程序目录
build_bugmod() {
    local kdir="$1" mod="$W/bugmod-build"
    rm -rf -- "$mod"
    mkdir -p "$mod"
    cp "$ROOT/tests/guest_run/bugmod.c" "$ROOT/tests/guest_run/Kbuild" "$mod/"
    # 直接在源码树上给 O= 和 M=：构建目录里生成的 Makefile 记着它建立时的路径
    make -C "$(readlink -f "$kdir/source")" O="$(readlink -f "$kdir")" M="$mod" modules \
        > "$mod/build.log" 2>&1 && cp "$mod/bugmod.ko" "$P/bugmod.ko"
}

program clean.sh <<'EOF'
[ -e /marker ] || echo clean-$((1+1))
: > /marker
echo from-guest-$((6*7)) > "$RESULTS/from-guest"
echo x > /programs/new 2>/dev/null || echo create-refused-$((1+1))
echo x >> /programs/clean.sh 2>/dev/null || echo append-refused-$((1+1))
mount -o remount,rw /programs 2>/dev/null
echo x > /programs/new 2>/dev/null || echo remount-refused-$((1+1))
exit 7
EOF
program crash.sh <<'EOF'
# 记号写进内核日志：写 stdout 的内容要经 guest 里的 agent 转给 host，紧接着内核崩掉
# 时来不来得及转出去没有保证
echo before-crash-$((1+1)) > /dev/kmsg
echo c > /proc/sysrq-trigger
EOF
program hang.sh <<'EOF'
echo looping-$((1+1))
while :; do :; done
EOF
program report.sh <<'EOF'
insmod ./bugmod.ko mode="$1" || exit 9
echo loaded-$((1+1))
EOF
program events.sh <<'EOF'
mt() { sed -n 's/^MemTotal: *\([0-9]*\) kB/\1/p' /proc/meminfo; }
start=$(mt)
echo step-1
grun-sync shrink || exit
echo step-2 shrunk-by $((start - $(mt)))
grun-sync grow || exit
echo step-3 short-by $((start - $(mt)))
EOF
program compare.sh <<'EOF'
mt() { sed -n 's/^MemTotal: *\([0-9]*\) kB/\1/p' /proc/meminfo; }
echo "TAP version 13"
echo "ok 1 always-passes"
echo "not ok 2 always-fails"
before=$(mt)
grun-sync shrink || exit
if [ "$(mt)" -eq "$before" ]; then
    echo "ok 3 expects-unchanged-memory"
else
    echo "not ok 3 expects-unchanged-memory"
fi
echo "1..3"
EOF
cat > "$W/memory.events" <<'EOF'
# 先拔热插的内存，再用气球收走一部分启动内存；反过来还回去
shrink virtio-mem mem0 0
shrink balloon 384
grow balloon 768
grow virtio-mem mem0 256
EOF
echo "shrink balloon 384" > "$W/compare.events"
MEMORY_DEVICES=(--mem 768M --device virtio-balloon-pci
                --device "virtio-mem-pci,id=mem0,size=256M,requested-size=256M")

head1 "one command: clean guest, read-only and writable shares, exit status"

cp "$P/clean.sh" "$W/clean.sh.orig"
run_guest "exit status, read-only programs, writable results" clean -- ./clean.sh
expect_rc 7
for line in clean-2 create-refused-2 append-refused-2 remount-refused-2; do
    expect_line "$line"
done
expect_has "verdict=fail exit=7"
end_case

run_case "host side of the two shares" sh -c '
    cat "$1/clean/shared/from-guest"
    test ! -e "$1/programs/new" && cmp "$1/programs/clean.sh" "$1/clean.sh.orig" && echo untouched' \
    sh "$W"
expect_line from-guest-42
expect_line untouched
end_case

ROOTFS="${ARCH_IMAGE:-$ROOT/arch-image}/disk.img"
if [ -f "$ROOTFS" ]; then
    before="$(stat -L -c '%y %s %b' "$ROOTFS")"
    for round in first second; do
        run_guest "disk image as root, $round run starts from the same disk" "rootfs-$round" \
            --rootfs "$ROOTFS" --mem 1G -- sh -c \
            '[ -e /var/marker ] || echo clean-$((1+1)); : > /var/marker; . /etc/os-release; echo id=$ID'
        expect_rc 0
        expect_line clean-2
        expect_line id=arch
        end_case
    done
    run_case "image unchanged and its copy removed" sh -c \
        'test "$(stat -L -c "%y %s %b" "$1")" = "$2" && test ! -e "$3/rootfs.img" && echo kept' \
        sh "$ROOTFS" "$before" "$W/rootfs-first"
    expect_line kept
    end_case
else
    skip_case "disk image as root" "no $ROOTFS, see tools/build_arch_image.sh"
fi

head1 "kernel report, crash, hang, test failure"

run_guest "guest panic is a crash" crash -- ./crash.sh
expect_rc 121
expect_has "verdict=crash exit=121"
expect_has "sysrq triggered crash"
end_case

run_case "saved kernel log and reproduce script rerun the crash" sh -c '
    grep -c before-crash-2 "$1/crash/console.log" &&
    grep -c "sysrq triggered crash" "$1/crash/console.log" && sed -n 2,3p "$1/crash/repro.sh" &&
    exec "$1/crash/repro.sh"' sh "$W"
expect_rc 121
expect_has "# kernel release: "
expect_has "verdict=crash exit=121"
end_case

run_guest "endless loop is a hang" hang --timeout 60 -- ./hang.sh
expect_rc 122
expect_line looping-2
expect_has "verdict=hang exit=122"
end_case

run_case "registers of the hung guest are saved" grep -c "vCPU 0 state" "$W/hang/registers.txt"
expect_rc 0
end_case

run_guest "test failure keeps its exit status" failure -- sh -c 'exit 3'
expect_rc 3
expect_has "verdict=fail exit=3"
end_case

if build_bugmod "$KDIR"; then
    run_guest "kernel warning fails a command that succeeds" warn -- ./report.sh warn
    expect_rc 120
    expect_line loaded-2
    expect_has "verdict=report exit=120"
    expect_has "kernel report: WARNING:"
    end_case
else
    skip_case "kernel warning" "cannot build a module for $KDIR, see $W/bugmod-build/build.log"
fi

head1 "kernels other than the pinned one, debug options"

mkdir -p "$W/lacking/arch/x86/boot"
ln -s "$BZIMAGE" "$W/lacking/arch/x86/boot/bzImage"
grep -v '^CONFIG_VIRTIO_VSOCKETS=' "$KDIR/.config" > "$W/lacking/.config"
run_case "a kernel without a needed option is refused before boot" \
    python3 "$RUNNER" --kernel "$W/lacking" --results "$W/lacking-results" -- true
expect_rc 125
expect_has "CONFIG_VIRTIO_VSOCKETS"
end_case

if [ ! -f "$DEBUG_KERNEL/arch/x86/boot/bzImage" ]; then
    skip_case "debug kernel: KASAN and lockdep reports" "no kernel in $DEBUG_KERNEL; build one with: \
tools/build_guest_kernel.sh --src <linux tree> --any-version --fragment tools/debug-kernel.config \
--out $DEBUG_KERNEL, or set GUEST_RUN_DEBUG_KERNEL"
elif ! build_bugmod "$DEBUG_KERNEL"; then
    skip_case "debug kernel: KASAN and lockdep reports" \
        "cannot build a module for $DEBUG_KERNEL, see $W/bugmod-build/build.log"
else
    run_case "debug options are built in" sh -c \
        'grep -xE "CONFIG_(KASAN|DMA_API_DEBUG|DEBUG_SG|PROVE_LOCKING)=y" "$1/.config" | wc -l' \
        sh "$DEBUG_KERNEL"
    expect_line 4
    end_case

    DEBUG=(--kernel "$DEBUG_KERNEL" --mem 1G)
    run_guest "debug kernel: a clean run has no reports" debug-clean "${DEBUG[@]}" -- ./report.sh none
    expect_rc 0
    expect_line loaded-2
    end_case

    run_guest "debug kernel: KASAN report fails the run" kasan "${DEBUG[@]}" -- ./report.sh kasan
    expect_rc 120
    expect_line loaded-2
    expect_has "kernel report: BUG: KASAN:"
    end_case

    run_guest "debug kernel: lockdep report fails the run" lockdep "${DEBUG[@]}" -- \
        ./report.sh lockdep
    expect_rc 120
    expect_line loaded-2
    expect_has "possible circular locking dependency"
    end_case
fi

head1 "sync points: the test waits while the host changes the machine"

for round in first second; do
    run_guest "memory removed and returned at sync points, $round run" "events-$round" \
        "${MEMORY_DEVICES[@]}" --events "$W/memory.events" -- ./events.sh
    expect_rc 0
    # 384 MiB 的气球加 256 MiB 的 virtio-mem，以 kB 计
    expect_line "step-2 shrunk-by 655360"
    expect_line "step-3 short-by 0"
    end_case
done

run_case "both runs saw the events at the same place" \
    cmp "$W/events-first/output.log" "$W/events-second/output.log"
expect_rc 0
end_case

run_guest "without --events every sync point lets the test through" no-events \
    "${MEMORY_DEVICES[@]}" -- ./events.sh
expect_rc 0
expect_line "step-2 shrunk-by 0"
end_case

echo "neverland balloon 384" > "$W/never.events"
run_guest "a point that is never reached is a runner error" never \
    --device virtio-balloon-pci --events "$W/never.events" -- true
expect_rc 125
expect_has "verdict=runner-error"
expect_has "never reached these sync points: neverland"
end_case

echo "shrink virtio-mem missing-mem 0" > "$W/nosuch.events"
run_guest "a step that fails is a runner error" nosuch \
    "${MEMORY_DEVICES[@]}" --events "$W/nosuch.events" -- ./events.sh
expect_rc 125
expect_has "no virtio-mem device 'missing-mem'"
expect_not "step-2"
end_case

head1 "baseline comparison: report only what the events break"

run_guest "only the failure caused by the events is reported" compare \
    "${MEMORY_DEVICES[@]}" --events "$W/compare.events" --compare -- ./compare.sh
expect_rc 1
expect_has "new failure: expects-unchanged-memory"
expect_not "new failure: always-fails"
end_case

KSRC="$(readlink -f "$KDIR/source")"
if [ -f "$KSRC/tools/testing/selftests/mm/mremap_test.c" ]; then
    run_case "build the mm kselftest subset" \
        "$ROOT/tests/guest_run/kselftest_mm/build.sh" "$KSRC" "$W/kselftest"
    expect_rc 0
    end_case

    run_case "mm kselftests add no failures when memory is removed and returned" \
        python3 "$RUNNER" --kernel "$KDIR" --programs "$W/kselftest" --results "$W/kselftest-run" \
        --timeout 180 "${MEMORY_DEVICES[@]}" --events "$W/memory.events" --compare -- ./run.sh
    expect_rc 0
    expect_line "ok 2 madv_populate"
    expect_line "ok 3 mremap_dontunmap"
    expect_has "guest-run: sync point 'shrink'"
    expect_has "guest-run: sync point 'grow'"
    expect_has "no additional failures with events"
    end_case
else
    skip_case "mm kselftests with memory events" "no kernel source at $KSRC"
fi
}

manual_guide() {
guide "look at a results directory" "ls $W/crash && cat $W/crash/result.json" \
    "console.log, output.log, result.json, repro.sh, kernel.config and more"
}

suite_main "$@"
