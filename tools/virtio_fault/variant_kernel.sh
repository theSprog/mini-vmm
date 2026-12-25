#!/usr/bin/env bash
# variant_kernel.sh — 在一个编好的内核上改几处，另外编出一个来，原来的源码树和构建目录都不动
#
# 源码树和构建目录各盖一层 overlayfs，改动和重新编译的目标文件都落在上面那层。路径因此和原来
# 一样，make 只重编改到的文件；换一个目录编译则全部要重来，因为目标文件里记着绝对路径。

set -eu

usage() {
    cat <<'EOF'
usage: variant_kernel.sh --base BUILD_DIR --out DIR [--revert COMMIT]... [--patch FILE]...
                         [--config FILE] [--gcov OBJECT]... [-j N]

Build a kernel that differs from the one in BUILD_DIR by the given changes, and
put it into DIR, which can then be given to virtio_fault.py --kernel. The source
tree and BUILD_DIR stay as they are; only what the changes touch is recompiled.

  --revert COMMIT  undo a commit of the source repository, in the given order
  --patch FILE     apply a patch, after the reverts
  --config FILE    merge a config fragment
  --gcov OBJECT    count how often each line of OBJECT.c runs, for coverage.py; only
                   these files, since counting in the whole kernel is slow

DIR/obj and DIR/src hold the files that differ from BUILD_DIR and its source.

EXAMPLE:
  variant_kernel.sh --base guest-kernel-debug --out build/variants/no-fix --revert 2a24ba1694f1
EOF
}

die() { echo "variant_kernel: $*" >&2; exit 1; }

base='' out='' config='' jobs=4 changes=() gcov=()
while [ $# -gt 0 ]; do
    case "$1" in
    -h|--help) usage; exit 0 ;;
    --base|--out|--revert|--patch|--config|--gcov|-j)
        [ $# -ge 2 ] || die "$1 needs a value (see --help)"
        case "$1" in
        --base) base="$2" ;;
        --out) out="$2" ;;
        --config) config="$(realpath -- "$2")" ;;
        --gcov) gcov+=("GCOV_PROFILE_$2.o=y") ;;
        -j) jobs="$2" ;;
        *) changes+=("$1" "$2") ;;
        esac
        shift 2 ;;
    -j[0-9]*) jobs="${1#-j}"; shift ;;
    *) die "unknown argument: $1 (see --help)" ;;
    esac
done
[ -n "$base" ] && [ -n "$out" ] || die "--base and --out are required (see --help)"
[ -f "$base/arch/x86/boot/bzImage" ] || die "$base holds no built kernel"
[ ! -e "$out" ] || die "$out exists"
base="$(realpath -- "$base")"
src="$(realpath -- "$base/source")"

for ((i = 0; i < ${#changes[@]}; i += 2)); do
    [ "${changes[i]}" = --revert ] || changes[i + 1]="$(realpath -- "${changes[i + 1]}")"
done
mkdir -p "$out"/{src,src.work,obj,obj.work,arch/x86/boot,include/config}
out="$(realpath -- "$out")"

build() {
    mount -t overlay overlay -o "userxattr,lowerdir=$src,upperdir=$out/src,workdir=$out/src.work" "$src"
    mount -t overlay overlay -o "userxattr,lowerdir=$base,upperdir=$out/obj,workdir=$out/obj.work" "$base"
    cd "$src"
    while [ $# -gt 0 ]; do
        case "$1" in
        --revert) git show --format= "$2" | git apply -R - || die "cannot revert $2" ;;
        --patch) git apply "$2" || die "cannot apply $2" ;;
        esac
        shift 2
    done
    if [ -n "$config" ]; then
        scripts/kconfig/merge_config.sh -m -Q -O "$base" "$base/.config" "$config"
    fi
    [ -z "$profile" ] || scripts/config --file "$base/.config" -e GCOV_KERNEL -d GCOV_PROFILE_ALL
    make -s O="$base" olddefconfig
    # shellcheck disable=SC2086
    make -s O="$base" -j"$jobs" $profile vmlinux bzImage
    cp "$base/arch/x86/boot/bzImage" "$out/arch/x86/boot/bzImage"
    cp "$base/vmlinux" "$base/.config" "$out/"
    cp "$base/include/config/kernel.release" "$out/include/config/"
}
export -f build die
profile="${gcov[*]}"
export src base out config jobs profile
unshare -rm bash -euc 'build "$@"' build "${changes[@]}"
printf '%s\n' "${changes[@]}" > "$out/changes"
echo "$out"
