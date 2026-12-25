#!/usr/bin/env bash
# 从 tools/device_template/ 生成一个新的 PCI 设备：编程接口、设备模型和单元测试各一个文件。
# 生成的设备不用改别的文件就能编译、测试和在 guest 里枚举到
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TEMPLATE="$ROOT/tools/device_template"

usage() {
    cat <<EOF
Usage: tools/new_device.sh NAME [DESCRIPTION]

Create a PCI device from a template: one register BAR, one interrupt, a reset
and a unit test. No existing file is changed.

  NAME         the name for --device: a letter, then lower-case letters, digits
               and '-'
  DESCRIPTION  one line for '--device help' (default: "NAME device")

Files, with '-' in NAME replaced by '_':
  include/devices/pci/NAME_regs.h   registers, for the device and a guest driver
  src/devices/pci/NAME.c            the device
  tests/unit/NAME_test.c            its unit test

EXAMPLE:
  tools/new_device.sh my-gpu "GPU with one command queue"
  make && build/tests/my_gpu_test
EOF
}

die() { echo "new_device.sh: $*" >&2; exit 1; }

case "${1:-}" in
-h|--help) usage; exit 0 ;;
esac
if [ $# -lt 1 ] || [ $# -gt 2 ]; then
    usage >&2
    exit 2
fi
name="$1"
desc="${2:-$name device}"
# 名字会进入 C 标识符和字符串，描述会进入 C 字符串和注释
[[ "$name" =~ ^[a-z][a-z0-9-]*$ ]] || die "invalid name '$name' (a letter, then lower-case letters, digits and '-')"
[[ "$desc" != *[\"\\]* && "$desc" != *'*/'* && "$desc" != *$'\n'* ]] ||
    die "the description must be one line without quotes, backslashes and '*/'"
ident="${name//-/_}"
upper="${ident^^}"

regs="include/devices/pci/${ident}_regs.h"
model="src/devices/pci/$ident.c"
test="tests/unit/${ident}_test.c"
for f in "$regs" "$model" "$test"; do
    [ ! -e "$ROOT/$f" ] || die "$f already exists"
done
# 名字不和已有的设备重复，包括定义在别处的 virtio 设备
if grep -rqF ".name   = \"$name\"" "$ROOT/src"; then
    die "a device named '$name' already exists"
fi

# 取第一个没人用的 device ID。0x0100 以下留给仓库里原有的设备
id=0x0100
while grep -rqiE "_DEVICE_ID[[:space:]]+$id\b" "$ROOT/include" "$ROOT/src"; do
    id="$(printf '0x%04x' $((id + 1)))"
done

fill() {
    local text
    text="$(cat "$TEMPLATE/$1")"
    text="${text//@name@/"$name"}"
    text="${text//@ident@/"$ident"}"
    text="${text//@UPPER@/"$upper"}"
    text="${text//@device_id@/"$id"}"
    text="${text//@desc@/"$desc"}"
    printf '%s\n' "$text" > "$ROOT/$2"
    echo "created $2"
}
fill regs.h "$regs"
fill device.c "$model"
fill test.c "$test"
cat <<EOF

Next:
  make && build/vmm --device help | grep $name
  make build/tests/${ident}_test && build/tests/${ident}_test
Give the device to a guest with --device $name; it appears as PCI ID 1234:${id#0x}.
EOF
