#!/usr/bin/env bash
# tests/e2e/new-device.sh — tools/new_device.sh 生成的设备不改任何已有的文件就能编译、通过单元测试，并在 guest 里枚举到
#
#   在源码的一份副本里生成一个设备，走一遍加设备的人会走的步骤：
#     只多出生成的三个文件，已有的文件一个字节不变
#     --device help 里有它，它的单元测试通过，用错的属性名会报出来
#     guest 看到它的 vendor 和 device ID，读到 ID 寄存器，写进 scratch 的值读得回来
#   坏的名字和已经存在的名字被拒绝，不留下文件
#
# 用法：
#   ./tests/e2e/new-device.sh       全部
#   ./tests/e2e/new-device.sh -a    只跑自动用例
#   ./tests/e2e/new-device.sh -m    只看人工指引

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

TREE="$(mktemp -d "$ROOT/build/new-device.XXXXXX")"
trap 'rm -rf "$TREE"' EXIT
D=/sys/bus/pci/devices/0000:00:01.0

# 编译产物用硬链接带过去，只需要编译新文件。程序本身不带，它们由副本重新链接
copy_tree() {
    cd "$ROOT" || return
    cp -a Makefile src include tests tools "$TREE" &&
        find build \( -name tmp -o -name 'new-device.*' \) -prune -o -name '*.[oda]' -type f -print0 |
        xargs -0 cp -al --parents -t "$TREE"
}

files() {
    (cd "$TREE" && find Makefile src include tests tools -type f -print0 | xargs -0 sha256sum | sort)
}

# ------------------------------------------------------------------
auto_tests() {

head1 "生成"

copy_tree || { skip_case "副本" "cannot copy the tree to $TREE"; return; }
local before NEW="$TREE/tools/new_device.sh"
before="$(files)"

local bad
for bad in "9lives" "My-Gpu" "a_b" 'a"b' "edu" "virtio-blk-pci"; do
    run_case "名字 $bad 被拒绝" "$NEW" "$bad"
    expect_rc 1
    expect_test "files changed" "$before" = "$(files)"
    end_case
done
run_case "没有名字时给出用法" "$NEW"
expect_rc 2
expect_has "Usage: tools/new_device.sh NAME"
end_case

run_case "tools/new_device.sh my-gpu：只多出三个文件" "$NEW" my-gpu "GPU with one command queue"
expect_rc 0
expect_test "existing files changed" -z "$(comm -23 <(echo "$before") <(files))"
expect_same "new files" "$(comm -13 <(echo "$before") <(files) | cut -d' ' -f3 | sort | xargs)" \
    "include/devices/pci/my_gpu_regs.h src/devices/pci/my_gpu.c tests/unit/my_gpu_test.c"
end_case

run_case "再生成一次同名的设备被拒绝" "$NEW" my-gpu
expect_rc 1
expect_has "already exists"
end_case

head1 "编译和单元测试"

# 测试由 make -jN 启动时，外层 make 的任务槽经环境变量传进来，这里的 make 用不上它，会为此打印一行警告
unset MAKEFLAGS MFLAGS
run_case "没有编译警告" make -s --no-print-directory -C "$TREE" -j4 build/vmm build/tests/my_gpu_test
expect_rc 0
expect_test "the compiler printed something" -z "$CUR_OUT"
end_case

run_case "make test 会跑它的单元测试" make -s --no-print-directory -C "$TREE" print-unit-bins
expect_re "(^| )my_gpu_test( |\$)"
end_case

run_case "它的单元测试" "$TREE/build/tests/my_gpu_test"
expect_rc 0
expect_has ", 0 failed"
end_case

run_case "--device help 里有它" "$TREE/build/vmm" --device help
expect_re '^  my-gpu +GPU with one command queue$'
end_case

run_case "拼错的属性名" "$TREE/build/vmm" --mode linux --device my-gpu,size=1 \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "--device my-gpu,size=1: unknown property 'size'"
end_case

head1 "guest"

guest_ready || return 0
boot_case "guest 枚举到设备，读到 ID 寄存器，scratch 读写一致" \
    --cmd "echo PCI-\$(cat $D/vendor)-\$(cat $D/device)" \
    --cmd "echo 1 > $D/enable; A=\$(head -n 1 $D/resource | cut -d' ' -f1)" \
    --cmd 'echo ID-$(devmem $A)' \
    --cmd 'devmem $((A + 4)) 32 0x12345678; echo SCRATCH-$(devmem $((A + 4)))' \
    --stop 'poweroff -f' \
    -- "$TREE/build/vmm" --mode linux --mem 256M --device my-gpu --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_line "PCI-0x1234-0x0100"
expect_line "ID-0x44455631"
expect_line "SCRATCH-0x12345678"
end_case
}

manual_guide() {
guide "加一个自己的设备" \
"tools/new_device.sh my-dev 'what it is'
make && build/vmm --device help
make test unit" \
"第一条命令列出它建的三个文件，--device help 里出现 my-dev，unit 里出现 my_dev_test。"
}

suite_main "$@"
