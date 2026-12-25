#!/usr/bin/env bash
# tests/offline/grun.sh — tools/guest_run/ 的判定、KTAP 对比、同步点事件和内核配置检查，以及构建被测内核的脚本对源码树和片段的处理（假源码树）
#
# 用法：./tests/offline/grun.sh

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

auto_tests() {
head1 "the pure logic of guest_run.py"

run_case "verdict, KTAP, events, kernel config" python3 "$ROOT/tests/guest_run/test_guest_run.py"
expect_rc 0
end_case

head1 "build_guest_kernel.sh building a kernel under test"

W="$(mktemp -d)"
trap 'rm -rf -- "$W"' EXIT
# 假的源码树：构建脚本用到的 make 目标和 merge_config.sh 都是空壳，只走脚本自己的逻辑
mkdir -p "$W/src/scripts/kconfig" "$W/cwd"
touch "$W/src/Kconfig"
printf '%s\n' 'kernelversion kernelrelease:' '\t@echo 1.0.0' \
    'x86_64_defconfig:' '\t@: > $(O)/.config' \
    'olddefconfig vmlinux bzImage modules scripts_gdb:' '\t@:' |
    sed 's/^\\t/\t/' > "$W/src/Makefile"
printf '#!/bin/sh\nout=$4; shift 5; cat "$@" >> "$out/.config"\n' > "$W/src/scripts/kconfig/merge_config.sh"
chmod +x "$W/src/scripts/kconfig/merge_config.sh"
echo "CONFIG_EXTRA=y" > "$W/cwd/extra.config"

run_case "another tree is refused by default" \
    "$ROOT/tools/build_guest_kernel.sh" --src "$W/src" --out "$W/out"
expect_rc 1
expect_has "but the fragment is written for"
end_case

run_case "--any-version with a relative --fragment" \
    env -C "$W/cwd" "$ROOT/tools/build_guest_kernel.sh" --src "$W/src" --out "$W/out" \
    --any-version --fragment extra.config
expect_rc 0
expect_has "done: Linux 1.0.0"
end_case

run_case "extra fragment reaches .config" grep -x CONFIG_EXTRA=y "$W/out/.config"
expect_rc 0
end_case
}

offline_main "$@"
