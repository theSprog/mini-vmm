#!/bin/sh
# tools/guest/kv/build.sh — 在 host 上为一棵内核构建树编译 virtio-kv 驱动和 guest 里的程序
set -eu
usage() {
    cat <<'END'
usage: tools/guest/kv/build.sh KERNEL OUT

Build virtio_kv.ko for the kernel build directory KERNEL, and the static programs
kvctl and kvcheck, into the directory OUT. Compiler output goes to OUT/build.log.

KERNEL must hold a finished build: Module.symvers and a 'source' link, as
tools/build_guest_kernel.sh leaves them. Its kernel must allow modules.

EXAMPLE:
  tools/guest/kv/build.sh guest-kernel build/kv
  tools/guest_run/guest_run.py --programs build/kv --device virtio-kv-pci,id=a \
      -- sh -c 'insmod virtio_kv.ko && ./kvctl info'
END
}
case "${1:-}" in -h|--help) usage; exit 0 ;; esac
[ $# = 2 ] || { usage >&2; exit 2; }

here="$(cd "$(dirname "$0")" && pwd)"
kernel="$(readlink -f "$1")"
mkdir -p "$2/obj"
out="$(readlink -f "$2")"
# 源文件复制一份再编，源码目录里不留下目标文件，同一份源码也能同时为几棵内核编译
cp "$here"/*.[ch] "$here/Makefile" "$here/../../../include/virtio/kv_abi.h" "$out/obj/"
{
    # 直接在源码树上给 O= 和 M=：构建目录里生成的 Makefile 记着它建立时的路径
    make -C "$(readlink -f "$kernel/source")" O="$kernel" M="$out/obj" modules
    make -C "$out/obj" programs
    cp "$out/obj/virtio_kv.ko" "$out/obj/kvctl" "$out/obj/kvcheck" "$out/"
} > "$out/build.log" 2>&1 || { tail -n 20 "$out/build.log" >&2; exit 1; }
