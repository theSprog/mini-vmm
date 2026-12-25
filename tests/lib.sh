# tests/lib.sh — 验收脚本公共函数
#
# 由各个 suite source，不直接执行。
#
# 约定：
#   - 一个 suite 一个脚本，自成一体，可单独跑；最后一行是 suite_main "$@"
#     （不启动 guest 的是 offline_main）
#   - 能自动断言的放进 auto_tests，断言不了的（需要 root、需要看波形、需要人眼判断
#     串口输出）用 guide 写进 manual_guide，只打印命令和期望现象
#   - 退出码：0 = 全过，1 = 有 FAIL

set -u

TESTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$TESTS_DIR")"
VMM_BIN="$ROOT/build/vmm"
VMM="$VMM_BIN"
# IRQCHIP=split（或 on）：所有 Linux 模式的启动都带上 --kernel-irqchip $IRQCHIP，
# 用来在 split irqchip 上回归整套 e2e，见 tests/vmm_irqchip.sh
if [ -n "${IRQCHIP:-}" ]; then
    case "$IRQCHIP" in
    on|split) export IRQCHIP; VMM="$TESTS_DIR/vmm_irqchip.sh" ;;
    *) printf 'IRQCHIP must be on or split: %s\n' "$IRQCHIP" >&2; exit 2 ;;
    esac
fi
# 启动 VMM 并在 guest shell 里按提示符逐条执行命令，用法见脚本头注释
GUEST_SHELL="$ROOT/tests/guest_shell.py"
# 大多数用例的 guest 用它启动，由 guest_ready 按需重新打包
INITRD="$ROOT/build/initramfs.cpio.gz"

# guest 内核：没设 VMLINUX / BZIMAGE 时用 tools/build_guest_kernel.sh 默认构建
# 目录里的产物；文件不存在时保持为空，需要 guest 内核的用例照常 SKIP
GUEST_KERNEL_DIR="$ROOT/guest-kernel"
if [ -z "${VMLINUX:-}" ] && [ -f "$GUEST_KERNEL_DIR/vmlinux" ]; then
    VMLINUX="$GUEST_KERNEL_DIR/vmlinux"
fi
if [ -z "${BZIMAGE:-}" ] && [ -f "$GUEST_KERNEL_DIR/arch/x86/boot/bzImage" ]; then
    BZIMAGE="$GUEST_KERNEL_DIR/arch/x86/boot/bzImage"
fi

# TEST_COLOR=1：输出经管道转给一个终端，见 tests/run.py
if [ -t 1 ] || [ "${TEST_COLOR:-0}" = 1 ]; then
    C_RED=$'\e[31m'; C_GRN=$'\e[32m'; C_YEL=$'\e[33m'
    C_CYA=$'\e[36m'; C_BLD=$'\e[1m';  C_RST=$'\e[0m'
else
    C_RED=''; C_GRN=''; C_YEL=''; C_CYA=''; C_BLD=''; C_RST=''
fi

N_PASS=0
N_FAIL=0
N_SKIP=0
FAILED_CASES=""

# 失败用例的完整输出另存一份：终端上的输出常被调用方过滤或截断，现场丢了
# 就只能重跑碰运气，偶发失败尤其如此。目录按 suite 分，只保留最近一次运行：
# 本次第一个失败时清空，整个 suite 通过时在 summary 里删除，所以目录里有
# 文件就说明最近一次运行有失败。不在 source 时清空，因为有的 suite 会在
# namespace 里把自己再执行一次，那次 source 会删掉同一次运行刚写下的现场
FAIL_DIR="$ROOT/build/test-failures/$(basename "$0" .sh)"
FAIL_SEQ=0

# 当前 case 的上下文
CUR_NAME=""
CUR_OUT=""
CUR_RC=0
CUR_BAD=0

log()  { printf '%s\n' "$*"; }
head1(){ printf '\n%s=== %s ===%s\n' "$C_BLD" "$*" "$C_RST"; }

# 环境前置检查
need_kvm() {
    if [ ! -c /dev/kvm ]; then
        log "${C_RED}/dev/kvm 不存在${C_RST}：kvm_amd 模块没加载？"
        exit 1
    fi
    if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
        log "${C_RED}/dev/kvm 不可读写${C_RST}：当前用户在 kvm 组里吗？(id -nG)"
        exit 1
    fi
}

# 执行一条会写 build/ 的命令。几个 suite 同时跑时，第二个要等第一个写完，否则两边各写一半
build_lock() {
    ( flock 9; "$@" 9>&- ) 9> "$ROOT/build/.on-demand.lock"
}

# vDPA 设备 $1 的 /dev 节点；没有、没绑到 vhost_vdpa 或当前用户打不开时为空
vdpa_node() {
    local d node
    for d in /sys/bus/vdpa/devices/"$1"/vhost-vdpa-*; do
        [ -e "$d" ] || continue
        node="/dev/${d##*/}"
        [ -r "$node" ] && [ -w "$node" ] && echo "$node"
    done
}

# with_vdpa 设备 函数 [参数...]：以设备的 /dev 节点（没有时是空串）为第一个参数执行函数。
# 节点同一时刻只能打开一次，第二个 VMM 得到 EBUSY，而 suite 是同时跑的，所以先拿这个设备的
# 锁。锁按机器一把，别的 worktree 里的测试用的是同一个设备
with_vdpa() {
    local dev="$1" func="$2" fd rc; shift 2
    exec {fd}> "${TMPDIR:-/tmp}/mini-vmm-$UID.$dev.lock"
    flock "$fd"
    "$func" "$(vdpa_node "$dev")" "$@"
    rc=$?
    # 函数留下的后台进程也继承了这个描述符，只关闭它放不掉锁
    flock -u "$fd"
    exec {fd}>&-
    return $rc
}

need_build() {
    if [ ! -x "$VMM_BIN" ]; then
        log "${C_YEL}build/vmm 不存在，先编译${C_RST}"
        mkdir -p "$ROOT/build"
        build_lock make -C "$ROOT" || exit 1
    fi
}

# ---- case 框架 ----
#
# 用法：
#   run_case "名字" <命令...>
#   expect_rc 0
#   expect_has "某段文本"
#   expect_not "不该出现的文本"
#   expect_re '^  IO +3 +3$'
#   expect_any "候选 1" "候选 2"
#   end_case

# run_case 的命令最多跑多久（秒）。suite 可以改小，只跑立刻结束的命令时不必等这么久
CASE_TIMEOUT=400

# 开始名为 $1 的用例
begin_case() {
    CUR_NAME="$1"
    CUR_BAD=0
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
}

run_case() {
    local t0=$SECONDS
    begin_case "$1"; shift
    printf '   $ %s\n' "$*"
    # stderr 合并进来一起断言：VMM 的日志走 stderr，
    # 调试端口的输出走 stdout，两边都要检查
    # stdin 接 /dev/null：被测程序不该碰终端。Linux 模式下 VMM 会把
    # 终端切 raw 模式并读输入，而 timeout 会把它放进后台进程组，
    # 碰终端就会被 SIGTTOU/SIGTTIN 停住，整个测试挂死。
    # 时限兜的是命令不结束：预期启动失败的命令行如果被接受，guest 会一直运行
    CUR_OUT="$(timeout -k 5 "$CASE_TIMEOUT" "$@" 2>&1 </dev/null)"
    CUR_RC=$?
    # 不能只看退出码 124：命令自己也可能是一个 timeout
    if [ $((SECONDS - t0)) -ge "$CASE_TIMEOUT" ]; then
        printf '   %sFAIL%s still running after %s s\n' "$C_RED" "$C_RST" "$CASE_TIMEOUT"
        CUR_BAD=1
    fi
}

# ---- 启动 guest ----
#
# boot 启动一次，输出留在 BOOT_OUT，随后的几个用例各用 check_case 开始，每个只看自己
# 关心的那几行。一次启动只供一个用例断言时用 boot_case。
# 参数是 guest_shell.py 的步骤加上 -- 和 VMM 命令行。

# 一次启动从 VMM 起来到退出最多多少秒，兜的是 guest 卡住。步骤多的 suite 自己改大
BOOT_TIMEOUT=90
BOOT_OUT=""
BOOT_RC=0

boot() {
    BOOT_OUT="$(python3 "$GUEST_SHELL" --timeout "$BOOT_TIMEOUT" "$@" 2>&1 </dev/null)"
    BOOT_RC=$?
}

check_case() {
    begin_case "$1"
    CUR_OUT="$BOOT_OUT"
    CUR_RC=$BOOT_RC
}

boot_case() {
    begin_case "$1"; shift
    CUR_OUT="$(python3 "$GUEST_SHELL" --timeout "$BOOT_TIMEOUT" "$@" 2>&1 </dev/null)"
    CUR_RC=$?
}

# ---- 断言 ----

# 条件 $2... 不成立时记 FAIL，$1 是说明。expect_* 表达不了的判据用
check() {
    local what="$1"; shift
    if ! "$@"; then
        printf '   %sFAIL%s %s\n' "$C_RED" "$C_RST" "$what"
        CUR_BAD=1
    fi
}

# 同 check，但条件是 test 的参数。取不到的数是空串，test 报的语法错也算不成立
expect_test() {
    local why="$1"; shift
    if ! [ "$@" ] 2>/dev/null; then
        printf '   %sFAIL%s %s\n' "$C_RED" "$C_RST" "$why"
        CUR_BAD=1
    fi
}

# $2 和 $3 非空且相等，$1 是说明
expect_same() {
    if [ -z "$2" ] || [ "$2" != "$3" ]; then
        printf '   %sFAIL%s %s: "%s" != "%s"\n' "$C_RED" "$C_RST" "$1" "$2" "$3"
        CUR_BAD=1
    fi
}

sha_of() { sha256sum < "$1" | cut -d' ' -f1; }

# exit-stats 报告文件 $1 里第一列等于 $2 的行的第 $3 列，没有这一行时输出空串
stat_col() {
    awk -v n="$2" -v c="$3" '$1 == n { print $c; exit }' "$1"
}

expect_rc() {
    if [ "$CUR_RC" -ne "$1" ]; then
        printf '   %sFAIL%s 退出码 %d，期望 %d\n' "$C_RED" "$C_RST" "$CUR_RC" "$1"
        CUR_BAD=1
    fi
}

expect_has() {
    if ! printf '%s' "$CUR_OUT" | grep -qF -- "$1"; then
        printf '   %sFAIL%s 输出里没找到: %s\n' "$C_RED" "$C_RST" "$1"
        CUR_BAD=1
    fi
}

# 有一行正好是 $1。用例自己用 echo 打的标记用它：串口会回显命令，而命令里就写着
# 这个标记，expect_has 在命令失败、标记没打出来时也能在回显里找到它
expect_line() {
    if ! printf '%s\n' "$CUR_OUT" | tr -d '\r' | grep -xF -- "$1" > /dev/null; then
        printf '   %sFAIL%s 没有一行是: %s\n' "$C_RED" "$C_RST" "$1"
        CUR_BAD=1
    fi
}

expect_not() {
    if printf '%s' "$CUR_OUT" | grep -qF -- "$1"; then
        printf '   %sFAIL%s 输出里不该出现: %s\n' "$C_RED" "$C_RST" "$1"
        CUR_BAD=1
    fi
}

# 输出里有一行匹配扩展正则。对齐成表格的输出（列宽随数字变化）用它，
# 免得把空格个数写死在断言里。
expect_re() {
    if ! printf '%s' "$CUR_OUT" | grep -qE -- "$1"; then
        printf '   %sFAIL%s 没有一行匹配: %s\n' "$C_RED" "$C_RST" "$1"
        CUR_BAD=1
    fi
}

# 候选里出现任意一个即可：同一件事有多条合法的日志路径时用。
#   expect_any "候选 1" "候选 2" ...
expect_any() {
    local s
    for s in "$@"; do
        if printf '%s' "$CUR_OUT" | grep -qF -- "$s"; then
            return 0
        fi
    done
    printf '   %sFAIL%s none of these found:' "$C_RED" "$C_RST"
    printf ' "%s"' "$@"
    printf '\n'
    CUR_BAD=1
}

# 准备好 e2e 用的 initramfs：不存在，或者比打包脚本、tools/guest/*.c 里任何
# 一个旧时，调 tools/build_initramfs.sh 重新生成。guest 工具改了之后旧包里还是
# 旧程序，只看“文件存在”会让用例跑在过期的产物上。按 mtime 判断：mutate.py
# 复制源码树和 initramfs 时都保留 mtime，副本里的判断结果和原树一致。
# 打包失败（例如缺静态 busybox）返回非 0，由调用方 SKIP。
initrd_ready() {
    build_lock pack_initrd "$1"
}

pack_initrd() {
    local out="$1"
    if [ -f "$out" ] && [ -z "$(find "$ROOT/tools/build_initramfs.sh" "$ROOT"/tools/guest/*.c -newer "$out" 2>/dev/null)" ]; then
        return 0
    fi
    "$ROOT/tools/build_initramfs.sh" "$out" >/dev/null
}

# 跑 guest 用例的前提：guest 内核和 initramfs。缺一个就记一次 SKIP（名字是 $1）并返回非 0
guest_ready() {
    if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
        skip_case "${1:-guest 内核用例}" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
        return 1
    fi
    initrd_ready "$INITRD" || {
        skip_case "initramfs" "tools/build_initramfs.sh failed"
        return 1
    }
}

# TSC 频率已经确定，且路径与 guest 内核配置相符。
#
# 内核开了 CONFIG_KVM_GUEST 并检测到 KVM 时（日志有 "kvm-clock: Using msrs"），
# TSC 频率直接取自 kvmclock，根本不做 PIT 校准，只会打印
# "tsc: Detected ... MHz processor"。
#
# 没有 kvmclock 时走 PIT 校准，有三种合法结局，取决于读一次 PIT 有多贵：
#   裸机 KVM：quick_pit_calibrate() 成功 -> Fast TSC calibration using PIT
#   嵌套 KVM（WSL2）：快路在 500ppm 外推处静默返回 0，慢路接手
#                     -> Using PIT calibration value
#   慢路三轮全被判废：读次数低于 1000，或最慢一次读超过最快一次的 10 倍
#                     -> Unable to calibrate against PIT，退回 refined-jiffies
# 走哪条取决于读一次端口 0x61 的耗时和抖动，不取决于 PIT 的计时对不对：
# 嵌套环境下内核 irqchip 的 PIT 多数启动是 Unable（读得快、10 倍阈值太紧），
# split 模式的用户态 PIT 多数是 Using PIT（读得慢、读次数贴着 1000 的下限）。
# 两种 irqchip 模式下三种结局都是 Linux 对参照时钟不可信的正当反应，一并接受。
# 详见 learning-note 卷七第 3 节和 blog 37（split irqchip P4）第六节。
expect_tsc_calibrated() {
    if printf '%s' "$CUR_OUT" | grep -qF -- "kvm-clock: Using msrs"; then
        expect_has "tsc: Detected "
    else
        expect_any "tsc: Fast TSC calibration using PIT" \
                   "tsc: Using PIT calibration value" \
                   "tsc: Unable to calibrate against PIT"
    fi
}

end_case() {
    if [ "$CUR_BAD" -eq 0 ]; then
        printf '   %sPASS%s\n' "$C_GRN" "$C_RST"
        N_PASS=$((N_PASS + 1))
    else
        printf '   %s--- 实际输出 ---%s\n' "$C_YEL" "$C_RST"
        printf '%s\n' "$CUR_OUT" | sed 's/^/   | /'
        save_failure
        N_FAIL=$((N_FAIL + 1))
        FAILED_CASES="$FAILED_CASES\n  - $CUR_NAME"
        # 调用方只想知道某个用例会不会失败时，把 STOP_ON_FAIL 设成它名字的一部分。
        # 在用例之间退出，EXIT trap 照常清理，这时也没有 guest
        # 在跑；从外面杀掉 suite 则两样都保证不了
        if [ -n "${STOP_ON_FAIL:-}" ] && [[ "$CUR_NAME" == *"$STOP_ON_FAIL"* ]]; then
            summary
            exit 1
        fi
    fi
}

# 原样写入（保留 \r 和终端转义序列），用例名和退出码放在开头
save_failure() {
    local f

    if [ "$FAIL_SEQ" -eq 0 ]; then
        rm -rf "$FAIL_DIR"
        mkdir -p "$FAIL_DIR" || return 0
    fi
    FAIL_SEQ=$((FAIL_SEQ + 1))
    f="$(printf '%s/%02d.txt' "$FAIL_DIR" "$FAIL_SEQ")"
    { printf 'case: %s\nrc: %s\n\n' "$CUR_NAME" "$CUR_RC"; printf '%s\n' "$CUR_OUT"; } > "$f" &&
        printf '   %sfull output saved to %s%s\n' "$C_YEL" "$f" "$C_RST"
}

skip_case() {
    printf '%s->%s %s\n   %sSKIP%s %s\n' \
        "$C_CYA" "$C_RST" "$1" "$C_YEL" "$C_RST" "${2:-}"
    N_SKIP=$((N_SKIP + 1))
}

# ---- 人工验收条目 ----
#
# guide "标题" "命令" "期望现象"
guide() {
    printf '\n%s[人工]%s %s\n' "$C_YEL" "$C_RST" "$1"
    printf '  运行:\n'
    printf '%s\n' "$2" | sed 's/^/    /'
    printf '  期望:\n'
    printf '%s\n' "$3" | sed 's/^/    /'
}

summary() {
    head1 "结果"
    printf '  PASS %d  FAIL %d  SKIP %d\n' "$N_PASS" "$N_FAIL" "$N_SKIP"
    if [ "$N_FAIL" -ne 0 ]; then
        printf '%s失败的用例:%s' "$C_RED" "$C_RST"
        printf "$FAILED_CASES\n"
        printf 'full outputs of failed cases: %s\n' "$FAIL_DIR"
        return 1
    fi
    rm -rf "$FAIL_DIR"
    printf '%s全部通过%s\n' "$C_GRN" "$C_RST"
    return 0
}

# ---- suite 的入口 ----
#
# -a 只跑自动用例，-m 只打印人工验收指引，不带参数时两者都有。人工指引放在汇总之后，
# 否则失败列表会被它顶出屏幕。
suite_main() {
    local rc=0

    case "${1:-all}" in
    -m|--manual)   manual_guide; return 0 ;;
    -a|--auto|all) ;;
    *) echo "usage: $0 [-a (automatic cases only) | -m (manual guide only)]"; return 2 ;;
    esac
    need_kvm
    need_build
    auto_tests
    summary || rc=1
    [ "${1:-all}" != all ] || manual_guide
    return $rc
}

# 不需要 /dev/kvm、也没有人工指引的 suite 用它
offline_main() {
    case "${1:-all}" in
    -m|--manual) return 0 ;;
    esac
    auto_tests
    summary
}
