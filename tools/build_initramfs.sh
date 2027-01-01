#!/usr/bin/env bash
# tools/build_initramfs.sh — linux-boot 等 e2e 用的最小 busybox initramfs
#
# 用法：tools/build_initramfs.sh [输出文件] [--add 源[:目的]]... [--add-program 程序]...
#       默认 build/initramfs.cpio.gz
#
# 依赖一个静态链接的 busybox（Ubuntu: apt install busybox-static，
# 或者 BUSYBOX=/path/to/busybox 指定）。initramfs 里没有动态链接器，
# 动态 busybox 放进去会报 "No such file or directory"（找不到 ld.so）。
# 打包用 bsdtar（libarchive），原因见下方 /dev/console 一段。
# tools/guest/ 下的 C 工具用 $CC（默认 cc）静态编译进 /sbin，需要静态 libc。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

usage() {
    cat <<EOF
usage: tools/build_initramfs.sh [OUTPUT] [--add SRC[:DEST]]... [--add-program PROGRAM]...

OUTPUT defaults to build/initramfs.cpio.gz.

Pack static busybox plus every tools/guest/*.c (compiled with \$CC, static) into a gzip cpio.

  --add SRC[:DEST]  also pack SRC at DEST (absolute path in the initramfs,
                    default /root/<basename>); may be repeated
  --add-program PROGRAM
                    pack a program of this host (a name in PATH, or a path) as
                    /bin/<basename>, with the shared libraries it needs; may be repeated
  -h, --help        show this help

Environment: BUSYBOX=/path/to/static/busybox, CC=compiler.

EXAMPLE
  tools/build_initramfs.sh build/iperf.cpio.gz --add-program iperf3
EOF
}

OUT=""
adds=()
programs=()
while [ $# -gt 0 ]; do
    case "$1" in
    --add) [ $# -ge 2 ] || { echo "--add needs SRC[:DEST]" >&2; exit 2; }
           adds+=("$2"); shift 2 ;;
    --add-program) [ $# -ge 2 ] || { echo "--add-program needs PROGRAM" >&2; exit 2; }
           programs+=("$2"); shift 2 ;;
    -h|--help) usage; exit 0 ;;
    -*) echo "unknown option: $1 (see --help)" >&2; exit 2 ;;
    *) [ -z "$OUT" ] || { echo "unexpected argument: $1 (see --help)" >&2; exit 2; }
       OUT="$1"; shift ;;
    esac
done
OUT="${OUT:-$ROOT/build/initramfs.cpio.gz}"
BUSYBOX="${BUSYBOX:-$(command -v busybox || true)}"

if [ -z "$BUSYBOX" ] || [ ! -x "$BUSYBOX" ]; then
    echo "busybox not found, set BUSYBOX=/path/to/static/busybox" >&2
    exit 1
fi
if ! command -v bsdtar >/dev/null; then
    echo "bsdtar not found (package: libarchive / libarchive-tools)" >&2
    exit 1
fi
if ! file -L "$BUSYBOX" | grep -q 'statically linked'; then
    echo "$BUSYBOX is not statically linked" >&2
    exit 1
fi

# 把 host 上的一个程序变成一组 --add：程序本身，加上它运行时载入的共享库。库放在和 host 相同的
# 路径上，动态链接器就能照原样找到它们。
add_program() {
    local prog lib libs
    prog="$(command -v "$1" || true)"
    [ -f "$prog" ] || { echo "--add-program: $1 not found" >&2; exit 1; }
    adds+=("$prog:/bin/$(basename "$prog")")
    # 静态链接的程序没有库，ldd 对它返回失败
    libs="$(ldd "$prog" 2>/dev/null || true)"
    if grep 'not found' <<< "$libs" >&2; then
        echo "--add-program: $prog misses libraries on this host" >&2
        exit 1
    fi
    # 每一行里的绝对路径，动态链接器那一行有两个，两处都要有
    for lib in $(grep -o '/[^ ]*' <<< "$libs" || true); do
        adds+=("$lib:$lib")
        # glibc 在线程退出时才载入 libgcc_s，ldd 列不出来，缺了它程序会在那时中止
        lib="$(dirname "$lib")/libgcc_s.so.1"
        [ ! -e "$lib" ] || adds+=("$lib:$lib")
    done
}
for prog in "${programs[@]}"; do
    add_program "$prog"
done

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

# 它就是 guest 的 /。mktemp 建的目录是 0700，照搬过去 guest 里的非 root 用户连
# /bin/sh 都执行不了
chmod 755 "$STAGE"
mkdir -p "$STAGE"/{bin,sbin,etc,proc,sys,dev,tmp,root,usr/bin,usr/sbin}
cp "$BUSYBOX" "$STAGE/bin/busybox"
for app in $("$STAGE/bin/busybox" --list-full); do
    [ "$app" = "bin/busybox" ] && continue
    mkdir -p "$STAGE/$(dirname "$app")"
    ln -sf /bin/busybox "$STAGE/$app"
done

# guest 侧的小工具（tools/guest/*.c），静态链接，理由同 busybox。
# 先删再拷：busybox 若自带同名 applet，上面已经建了指向 /bin/busybox 的
# 软链，直接 cp 会顺着软链把 busybox 本身覆盖掉。
CC="${CC:-cc}"
for src in "$ROOT"/tools/guest/*.c; do
    tool="$(basename "$src" .c)"
    rm -f "$STAGE/sbin/$tool"
    "$CC" -static -O2 -Wall -Wextra -Werror -o "$STAGE/sbin/$tool" "$src"
done

# /init 是内核解开 initramfs 后执行的第一个用户态程序（PID 1），这里让它就是
# busybox 本身（argv[0] 为 init，即 busybox init）。
#
# 为什么不写成 #!/bin/sh 脚本：执行脚本要靠内核的 binfmt_script，发行版式配置
# 常把它编成模块（CONFIG_BINFMT_SCRIPT=m），而 initramfs 里没有模块，
# 内核会报 "Failed to execute /init (error -8)"。ELF 的 /init 不依赖它。
# 同理 inittab 里调用脚本一律显式写 /bin/sh 前缀：busybox init 对不含 shell
# 元字符的命令直接 execve，脚本同样会撞上 binfmt_script。
#
# PID 1 退出会导致 kernel panic，busybox init 自己永不退出。流程是 sysinit
# 跑初始化，第一条 wait 跑交互 shell，shell 退出后第二条 wait 跑 poweroff，
# 让 VMM 正常结束。
ln -sf /bin/busybox "$STAGE/init"

mkdir -p "$STAGE/etc/init.d"
cat > "$STAGE/etc/init.d/rcS" <<'EOF'
mount -t proc     proc     /proc
mount -t sysfs    sysfs    /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null
mkdir -p /dev/pts && mount -t devpts devpts /dev/pts

echo
echo "mini-vmm initramfs: $(uname -sr), $(nproc) CPU(s), $(awk '/MemTotal/{print $2" kB"}' /proc/meminfo)"
echo "type 'poweroff -f' to exit the VM"
echo

# init 的 once 条目排在所有 wait 条目之后，也就是交互 shell 退出之后，所以由这里启动
/sbin/testagent /dev/ttyS1 &
EOF

# busybox init 给每个子进程 setsid()，cttyhack 再把 /dev/console 背后的真实
# 终端（ttyS0）设成 shell 的控制终端，Ctrl-C 才有效。
#
# testagent 在第二个串口上替 host 执行命令（tools/guest/testagent.c），没有这个串口时它马上退出。
cat > "$STAGE/etc/inittab" <<'EOF'
::sysinit:/bin/sh /etc/init.d/rcS
::wait:/bin/cttyhack /bin/sh -l
::wait:/sbin/poweroff -f
EOF

# inittab 和 /init 里写的绝对路径必须在 initramfs 内真实存在。busybox 把每个
# applet 装在 --list-full 给出的固定目录（例如 poweroff 在 sbin，sh 在 bin），
# 路径写错不会在构建时暴露：guest 里 init 只打印 "can't run" 然后跳过这一条，
# 关机那一条失效时 VM 就停在 init 里不退出。所以这里在打包前逐个核对。
#
# 链接按 initramfs 根解析而不是 host 根：applet 链接的目标是 /bin/busybox，
# 直接 test -e 会去看 host 的 /bin/busybox，host 有没有它都和 guest 无关。
stage_has() {
    local p="$1" n
    for n in 1 2 3 4 5 6 7 8; do
        if [ -L "$STAGE$p" ]; then
            local t
            t="$(readlink "$STAGE$p")"
            case "$t" in
                /*) p="$t" ;;
                *)  p="$(dirname "$p")/$t" ;;
            esac
        else
            [ -e "$STAGE$p" ]
            return
        fi
    done
    return 1
}
missing=0
for p in /init $(cut -d: -f4- "$STAGE/etc/inittab" | tr ' ' '\n' | grep '^/'); do
    if ! stage_has "$p"; then
        echo "initramfs self-check: $p does not exist in the image" >&2
        missing=1
    fi
done
[ "$missing" -eq 0 ] || exit 1

cat > "$STAGE/etc/profile" <<'EOF'
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PS1='[guest \w]# '
EOF

for spec in "${adds[@]}"; do
    add_src="${spec%%:*}"
    if [ "$add_src" = "$spec" ]; then
        add_dest="/root/$(basename "$add_src")"
    else
        add_dest="${spec#*:}"
    fi
    [ -f "$add_src" ] || { echo "--add source not found: $add_src" >&2; exit 1; }
    case "$add_dest" in
    /*) ;;
    *) echo "--add destination must be absolute: $add_dest" >&2; exit 2 ;;
    esac
    case "/$add_dest/" in
    *"/../"*) echo "--add destination must not contain ..: $add_dest" >&2; exit 2 ;;
    esac
    mkdir -p "$STAGE$(dirname "$add_dest")"
    # 目的地可能是指向 busybox 的 applet 链接，不先删掉就会写穿到 busybox 上
    cp --remove-destination "$add_src" "$STAGE$add_dest"
done

# 内核在执行 /init 之前就要打开 /dev/console 作为 PID 1 的 stdin/stdout/stderr，
# 此时 /init 还没来得及挂 devtmpfs，所以设备节点必须预先放进 cpio。
# 缺了它内核报 "unable to open an initial console"，/init 的输出全部丢失。
# 普通用户不能 mknod，这里用 bsdtar 从 mtree 描述直接生成设备节点条目，不需要 root。
cat > "$STAGE.mtree" <<'EOF'
#mtree
./dev/console type=char mode=0600 uid=0 gid=0 device=native,5,1
EOF
trap 'rm -rf "$STAGE" "$STAGE.mtree"' EXIT

# 先写同目录的临时文件再 rename：别的测试进程可能正拿着旧的 initramfs 启动
# guest，直接覆盖会让它读到写了一半的文件；rename 之后已打开的读者仍然看到
# 旧内容，新启动的读者看到完整的新文件。
mkdir -p "$(dirname "$OUT")"
TMP_OUT="$OUT.tmp.$$"
trap 'rm -rf "$STAGE" "$STAGE.mtree" "$TMP_OUT"' EXIT
( cd "$STAGE" && bsdtar --format newc -cf - . "@$STAGE.mtree" ) | gzip -9 > "$TMP_OUT"
mv -f "$TMP_OUT" "$OUT"
echo "wrote $OUT ($(stat -c %s "$OUT") bytes)"
