#!/usr/bin/env bash
# tools/build_guest_kernel.sh — 构建 mini-vmm 测试用的 guest 内核
#
# 配置 = x86_64_defconfig + tools/guest-kernel.config，树外构建（O=），产出
# vmlinux 和 bzImage。每次运行都从 defconfig 重新生成 .config，所以同一份
# 源码加同一份片段总是得到同一份配置；kbuild 只重编配置变化涉及的部分，
# 配置没变时第二次运行几乎不花时间。
#
# 源码树只读：kbuild 在源码树里有构建产物（.config、include/config）时拒绝
# O= 构建，所以这里先检查并给出明确提示，而不是让 make 半路报错。同一棵
# 源码树可以同时服务多个 O= 目录，不影响其他用途的构建。
set -euo pipefail

readonly EXIT_OK=0
readonly EXIT_FAIL=1
readonly EXIT_USAGE=2
readonly EXIT_INTERRUPTED=130   # shell 对 SIGINT 的约定 128+2

# guest 内核钉在上游 mainline 的一个 commit 上：片段按它编写和验证，测试
# 期望里的内核文本（dmesg 措辞、驱动的 sysfs 取值）也以它为准。用最新上游
# 而不是某个 LTS，是为了让 guest 侧的新行为和上游回归尽早暴露；钉住 commit
# 是为了让同一份仓库在任何时候构建出同一个内核。升级时改这两行，重新构建，
# 跑一遍完整的 make test 和 IRQCHIP=split make test，逐条确认变红的期望是
# 内核措辞变了还是 VMM 出了问题。文档和注释里的内核源码引用用
# tools/kernel_bump.py 迁移和复核：remap（需要旧版本的源码树）、refs、logs、
# expect-not，用法见它的 --help。
readonly KERNEL_VERSION="7.4.0-rc2"
readonly KERNEL_COMMIT="7e1392a42ea288d70a266f6553fe06f57f8647ea"
readonly BASE_DEFCONFIG="x86_64_defconfig"

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly ROOT
readonly BASE_FRAGMENT="$ROOT/tools/guest-kernel.config"

usage() {
    cat <<EOF
Usage: tools/build_guest_kernel.sh --src DIR [--out DIR] [--fragment FILE]... [--any-version] [-j N]

Build the guest kernel used by mini-vmm's e2e tests: $BASE_DEFCONFIG plus
tools/guest-kernel.config, built out of tree. Prints the paths of vmlinux and
bzImage on stdout when done; progress goes to stderr.

Options:
  --src DIR        Linux source tree at commit $KERNEL_COMMIT
                   ($KERNEL_VERSION), or set LINUX_SRC; it is never written to
  --out DIR        build directory (default: guest-kernel/ in the repository)
  --fragment FILE  extra Kconfig fragment applied after tools/guest-kernel.config,
                   for debug configurations such as KASAN (see
                   tools/debug-kernel.config); may be repeated
  --any-version    accept a source tree that is not the pinned commit, for a
                   kernel under test (mainline tip, a maintainer tree). The
                   fragments are still checked option by option; the e2e tests'
                   expected kernel messages are only valid for the pinned one
  -j N             parallel jobs (default: number of CPUs, at most 8)
  -h, --help       show this help

EXAMPLE:
  git -C ~/linux worktree add --detach ~/linux-guest $KERNEL_COMMIT
  tools/build_guest_kernel.sh --src ~/linux-guest
  tools/build_guest_kernel.sh --src ~/linux-next --any-version \\
      --fragment tools/debug-kernel.config --out ~/build/next-debug
  LINUX_SRC=~/linux-guest tools/build_guest_kernel.sh -j 4
  VMLINUX=guest-kernel/vmlinux make test linux-boot

NOTE:
  The e2e tests pick up guest-kernel/vmlinux and guest-kernel/arch/x86/boot/bzImage
  automatically when VMLINUX / BZIMAGE are not set.
  The default build directory is outside build/ so that 'make clean' does not
  throw away a kernel build.
  .config is regenerated from scratch on every run; options listed in the
  fragments are checked afterwards and the build stops if Kconfig changed any.
  Module.symvers is produced as well so the tree can build out-of-tree modules.
  The source tree must have no in-tree build artifacts (kbuild refuses O= builds
  otherwise); run 'make mrproper' in it if needed.
  Exit codes: 0 success, 1 build or configuration failure, 2 usage error,
              130 interrupted.
EOF
}

die() {
    printf 'build_guest_kernel: %s\n' "$1" >&2
    exit "${2:-$EXIT_FAIL}"
}

usage_error() {
    printf 'build_guest_kernel: %s\n' "$1" >&2
    printf "Try 'tools/build_guest_kernel.sh --help'.\n" >&2
    exit "$EXIT_USAGE"
}

log() { printf '==> %s\n' "$*" >&2; }

trap 'printf "build_guest_kernel: interrupted\n" >&2; exit $EXIT_INTERRUPTED' INT

src="${LINUX_SRC:-}"
out="$ROOT/guest-kernel"
fragments=("$BASE_FRAGMENT")
ncpu="$(nproc)"
jobs=$(( ncpu < 8 ? ncpu : 8 ))
pinned=1

while [ $# -gt 0 ]; do
    case "$1" in
    --src)  [ $# -ge 2 ] || usage_error "--src needs a directory"; src="$2"; shift 2 ;;
    --out)  [ $# -ge 2 ] || usage_error "--out needs a directory"; out="$2"; shift 2 ;;
    --fragment) [ $# -ge 2 ] || usage_error "--fragment needs a file"; fragments+=("$2"); shift 2 ;;
    --any-version) pinned=0; shift ;;
    -j)     [ $# -ge 2 ] || usage_error "-j needs a number"; jobs="$2"; shift 2 ;;
    -h|--help) usage; exit "$EXIT_OK" ;;
    *)      usage_error "unknown argument: $1" ;;
    esac
done

[ -n "$src" ] || usage_error "no source tree given: use --src DIR or set LINUX_SRC"
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || usage_error "-j expects a positive integer, got '$jobs'"
[ -f "$src/Makefile" ] && [ -f "$src/Kconfig" ] || die "$src does not look like a Linux source tree"
for i in "${!fragments[@]}"; do
    [ -f "${fragments[i]}" ] || die "config fragment missing: ${fragments[i]}"
    # merge_config.sh 在源码目录里运行，相对路径到那里就指向别处了
    fragments[i]="$(realpath -- "${fragments[i]}")"
done
src="$(cd "$src" && pwd)"

version="$(make -s -C "$src" kernelversion)"

check_pinned() {
    [ "$version" = "$KERNEL_VERSION" ] ||
        die "$src is Linux $version, but the fragment is written for $KERNEL_VERSION at $KERNEL_COMMIT (see KERNEL_COMMIT in this script; --any-version builds another tree)"
    # rc 版本号在两个 rc 之间的所有 commit 上都一样，只有 git 能确认是哪一个；
    # 不是 git 检出（例如解压的源码包）时无从核对，只提示
    if head="$(git -C "$src" rev-parse HEAD 2>/dev/null)"; then
        [ "$head" = "$KERNEL_COMMIT" ] ||
            die "$src is at $head, expected $KERNEL_COMMIT; check it out in a separate worktree: git -C $src worktree add --detach DIR $KERNEL_COMMIT"
    else
        log "warning: $src is not a git checkout, cannot verify it is $KERNEL_COMMIT"
    fi
}
[ "$pinned" -eq 0 ] || check_pinned

if [ -e "$src/.config" ] || [ -d "$src/include/config" ]; then
    die "$src has in-tree build artifacts and kbuild will refuse an O= build; run 'make mrproper' there first"
fi

mkdir -p "$out"
out="$(cd "$out" && pwd)"
[ "$out" != "$src" ] || usage_error "--out must differ from the source tree"

# 同一个 O= 目录上同时跑两个 make 不会立刻报错：一方重新生成 .config 和头文件、
# 删改目标文件时，另一方照常编译，结果是 ar 找不到 .o 或者留下半截的 .o。后者
# 时间戳是新的，之后的构建不会重编它。所以整个构建期间持有目录锁，第二个构建
# 直接拒绝。锁随进程退出自动释放，不会因中断残留。
exec 9>"$out/.build.lock"
flock -n 9 || die "another build is running in $out (lock: $out/.build.lock)"

log "Linux $version from $src, building in $out"

log "configure: $BASE_DEFCONFIG + ${fragments[*]}"
make -s -C "$src" O="$out" "$BASE_DEFCONFIG" >&2
# -m：只合并不调用 make，否则 merge_config.sh 会以 alldefconfig 而不是上面的
# defconfig 为底重新生成
( cd "$src" && scripts/kconfig/merge_config.sh -m -Q -O "$out" "$out/.config" "${fragments[@]}" ) >&2
make -s -C "$src" O="$out" olddefconfig >&2

# merge_config.sh 只对被覆盖的值告警、olddefconfig 会静默改掉依赖不满足的选项，
# 两者都不失败。这里逐条核对片段里的每个值都原样留在了最终 .config 里。
bad=0
for fragment in "${fragments[@]}"; do
    while IFS= read -r line; do
        case "$line" in
        CONFIG_*=*) want="$line" ;;
        "# CONFIG_"*" is not set") want="$line" ;;
        *) continue ;;
        esac
        if ! grep -qxF -- "$want" "$out/.config"; then
            name="${want#\# }"; name="${name%%[= ]*}"
            got="$(grep -E "^(# )?${name}[= ]" "$out/.config" || echo "(absent)")"
            printf 'build_guest_kernel: fragment wants "%s", .config has "%s"\n' "$want" "$got" >&2
            bad=1
        fi
    done < "$fragment"
done
[ "$bad" -eq 0 ] || die "Kconfig did not accept the fragments as written (unmet dependencies?)"

# scripts_gdb 不在 vmlinux/bzImage 的依赖里（只挂在 all 上），单独列出才会
# 在构建目录里生成 gdb 自动加载的 vmlinux-gdb.py
log "build: make -j$jobs vmlinux bzImage modules scripts_gdb"
make -s -C "$src" O="$out" -j"$jobs" vmlinux bzImage modules scripts_gdb >&2

release="$(make -s -C "$src" O="$out" kernelrelease)"
log "done: Linux $release"
printf '%s\n' "$out/vmlinux" "$out/arch/x86/boot/bzImage"
exit "$EXIT_OK"
