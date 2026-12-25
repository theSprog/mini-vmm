#!/usr/bin/env bash
# 从内核源码树静态编译几个 mm kselftest，和 run.sh 一起放进 OUT，作 guest_run.py 的
# --programs 目录。源码树只读。
#
# 用法：build.sh LINUX_SRC OUT
#
# 只取自己核对结果的用例（搬移映射后比对内容、查页表确认映射状态），
# 内存在运行中变化时它们能说出数据错了，而不只是没崩。

set -euo pipefail

[ $# -eq 2 ] || { echo "usage: build.sh LINUX_SRC OUT" >&2; exit 2; }
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
src="$(cd "$1" && pwd)"
mkdir -p "$2"
out="$(cd "$2" && pwd)"
mm="$src/tools/testing/selftests/mm"
helpers=(vm_util.c "$src/tools/lib/mm/hugepage_settings.c" "$src/tools/lib/mm/file_utils.c")

for test in mremap_test mremap_dontunmap madv_populate; do
    # -w：这些是别人的源码，它们的告警与本仓库无关
    (cd "$mm" && "${CC:-gcc}" -static -O2 -w -U_FORTIFY_SOURCE -D_GNU_SOURCE \
        -I .. -I "$src" -I "$src/tools/lib" -I "$src/tools/include/uapi" \
        -o "$out/$test" "$test.c" "${helpers[@]}" -lrt -lpthread -lm)
done
install -m 755 "$here/run.sh" "$out/run.sh"
