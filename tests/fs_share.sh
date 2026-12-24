# tests/fs_share.sh — 共享目录的 e2e 共用步骤：同一组文件操作，换一种设备或后端再跑一遍
#
# 由 tests/e2e 下测试共享目录的 suite 在 source tests/lib.sh 之后 source。临时目录
# WORK 由本文件建立，suite 自己在 EXIT 时删除。
#
# 判据的来源：
#   两侧一致：同一条命令（manifest）分别在 guest 的挂载点和 host 的目录里执行，两
#     边都用 BusyBox，输出逐行相同。它列出每个文件的类型和权限、大小、硬链接数、符
#     号链接的目标和内容摘要。只比较两边不够：两边可能都没有变，所以每一步另外核对
#     一个具体的结果。
#   等 1.5 秒：guest 可以把目录项和属性缓存 1 秒，host 改了文件之后，guest 到期重
#     新核对才保证看到。
#   出错方式由 host 的文件系统决定，guest 里的 BusyBox 把错误码翻译成文字。

INITRD="$ROOT/build/initramfs.cpio.gz"
VMLINUX="${VMLINUX:-}"
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"
BUSYBOX="${BUSYBOX:-$(command -v busybox)}"

WORK="$(mktemp -d)"
MON="$WORK/mon.sock"
SHARE="$WORK/share"

check() {
    local what="$1"; shift
    if ! "$@"; then
        printf '   %sFAIL%s %s\n' "$C_RED" "$C_RST" "$what"
        CUR_BAD=1
    fi
}

boot_case() {
    CUR_NAME="$1"; shift
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    rm -f "$MON"
    CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 120 "$@" 2>&1 </dev/null)"
    CUR_RC=$?
}

# CUR_OUT 里以 $1- 开头的全部行，去掉这个前缀
tag() {
    printf '%s\n' "$CUR_OUT" | tr -d '\r' | sed -n "s/^$1-//p"
}

# 目录 $2 下每个文件一行，每行前面加 $1-
manifest() {
    echo "cd $2 && find . | sort | while read -r f; do echo \"$1-\$f \$(stat -c '%f %h' \"\$f\") \$(readlink \"\$f\") \$([ -f \"\$f\" ] && echo \$(stat -c %s \"\$f\") \$(sha256sum < \"\$f\"))\"; done"
}

# host 侧在共享目录里执行 manifest，$1 是前缀。结果写进文件，不和 guest 的混在一起
host_manifest() {
    echo "$BUSYBOX sh -c $(printf %q "$(manifest "$1" "$SHARE")") > $WORK/$1"
}

# 在 guest 里得到的 $1 和 host 侧的 $2 相同
expect_same() {
    local g h
    g="$(tag "$1")"; h="$(sed "s/^$2-//" "$WORK/$2")"
    check "$1: the guest and the host see the same tree" test -n "$g" -a "$g" = "$h"
    [ "$g" = "$h" ] || diff <(echo "$g") <(echo "$h") | head -20
}

fresh_share() {
    rm -rf "$SHARE"; mkdir -p "$SHARE/sub/deep"
    echo "from the host" > "$SHARE/hello"
    head -c 3000000 /dev/urandom > "$SHARE/sub/random"
    chmod 640 "$SHARE/sub/random"
    ln -s sub/random "$SHARE/link"
    printf 'AAAAAAAA%08192d' 0 > "$SHARE/mapped"
}

# guest 里的改动，每一类操作至少一个
GUEST_CHANGES='echo new > created; head -c 2000000 /dev/urandom > big; echo more >> hello; truncate -s 100 sub/random; mkdir -p d1/d2; mv big d1/d2/renamed; echo old > victim; echo winner > w; mv w victim; ln created hard; ln -s d1/d2 dirlink; chmod 4711 created; rm link; rmdir sub/deep; mv d1/d2 moved'
GUEST_ERRORS='cat nothing 2>&1 | sed s/^/ERR-/; mkdir sub 2>&1 | sed s/^/ERR-/; rmdir sub 2>&1 | sed s/^/ERR-/; echo x 2>/dev/null > sub || echo ERR-EISDIR; chmod 600 victim; chpst -u 5:5 cat victim 2>&1 | sed s/^/ERR-/'
HOST_CHANGES="cd $SHARE && echo host > from-host && rm hello && mv victim victim2 && echo tail >> created && chmod 700 moved && mkdir hd && mv moved hd/"

# share_case NAME MOUNT [--cmd CMD | --host CMD]... -- VMM...
#   MOUNT 是在 guest 里把共享目录挂到 /mnt 的命令。附加的步骤在第一次启动的末尾执
#   行，当前目录是 /mnt。随后 guest 在写文件的途中重启，重新挂载，再正常卸载
share_case() {
    local name="$1" mount="mkdir -p /mnt; $2" more=()
    shift 2
    while [ "$1" != -- ]; do more+=("$1"); shift; done
    boot_case "$name" \
        --cmd "$mount && cd /mnt && echo MOUNTED-\$(cat hello)" \
        --cmd 'echo BUS-$(readlink -f /sys/bus/virtio/devices/virtio0)' \
        --cmd "$(manifest G1 /mnt)" --host "$(host_manifest H1)" \
        --cmd "$GUEST_CHANGES" \
        --cmd "$(manifest G2 /mnt)" --host "$(host_manifest H2)" \
        --cmd "$GUEST_ERRORS" \
        --host "$HOST_CHANGES" --cmd 'sleep 1.5' \
        --cmd "$(manifest G3 /mnt)" --host "$(host_manifest H3)" \
        --cmd 'mapfile write mapped BBBBBBBB; echo WROTE-$?' \
        --host "echo HOSTMAP-\$(head -c 8 $SHARE/mapped)" \
        --cmd 'mapfile wait mapped CCCCCCCC 20 > /tmp/map & until [ -s /tmp/map ]; do usleep 10000; done; echo READY-1' \
        --host "printf CCCCCCCC | dd of=$SHARE/mapped conv=notrunc 2>/dev/null" \
        --cmd 'wait; sed s/^/MAP-/ /tmp/map' \
        ${more[@]+"${more[@]}"} \
        --cmd 'dd if=/dev/zero of=inflight bs=1M count=200 2>/dev/null & exec 3<created; rm created' \
        --cmd 'reboot -f' \
        --cmd "$mount && cd /mnt && rm -f inflight && echo AGAIN-\$(cat from-host)" \
        --cmd "$(manifest G4 /mnt)" --host "$(host_manifest H4)" \
        --cmd 'cd /; umount /mnt && echo UMOUNT-ok' \
        --stop 'poweroff -f' "$@"
}

# share_case 之后核对共同的结果。$1 是设备在 guest 的 /sys/devices 下的路径，正则
expect_share() {
    expect_rc 0
    expect_line "MOUNTED-from the host"
    expect_re "^BUS-/sys/devices/$1"
    expect_same G1 H1
    expect_same G2 H2
    expect_has "G2-./created 89c9 2  4"
    expect_has "G2-./dirlink a1ff 1 d1/d2"
    expect_re '^G2-\./sub/random 81a0 1  100'
    expect_re '^G2-\./moved/renamed 81a4 1  2000000'
    expect_not "G2-./link "
    expect_not "G2-./sub/deep"
    expect_has "ERR-cat: can't open 'nothing': No such file or directory"
    expect_has "ERR-mkdir: can't create directory 'sub': File exists"
    expect_has "ERR-rmdir: 'sub': Directory not empty"
    expect_line "ERR-EISDIR"
    expect_has "ERR-cat: can't open 'victim': Permission denied"
    expect_same G3 H3
    expect_has "G3-./from-host"
    expect_has "G3-./hd/moved/renamed"
    expect_has "G3-./victim2"
    expect_not "G3-./hello"
    expect_has "WROTE-0"
    expect_has "HOSTMAP-BBBBBBBB"
    check "a mapping in the guest follows the host (got $(tag MAP | tr '\n' ' '))" \
        test "$(tag MAP | tr '\n' ' ')" = "mapped BBBBBBBB mapped CCCCCCCC "
    expect_has "guest requested reset via i8042"
    expect_has "AGAIN-host"
    expect_same G4 H4
    expect_line "UMOUNT-ok"
    expect_has "guest requested poweroff via ACPI S5"
    expect_not "Kernel panic"
    expect_not "needs reset"
}

# guest 里的命令：让内核丢掉缓存，被丢掉的文件会引出 FORGET，等到 $1 这个队列有了中断
# （最多 5 秒），再打印各参数命名的队列的中断数，每个一行 IRQ-名字 次数
irq_counts() {
    local count='count() { awk -v q=$1 "\$NF ~ q {for (i = 2; i < 4; i++) s += \$i} END {print s + 0}" /proc/interrupts; }'
    echo "$count; echo 3 > /proc/sys/vm/drop_caches; ls -lR > /dev/null; echo 3 > /proc/sys/vm/drop_caches; for i in \$(seq 250); do [ \$(count $1) != 0 ] && break; usleep 20000; done; for q in $*; do echo \"IRQ-\$q \$(count \$q)\"; done"
}

# 需要 guest 内核、initramfs 和 host 上的 BusyBox。不满足时记一条 SKIP 并返回 1
share_ready() {
    if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
        skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
        return 1
    fi
    initrd_ready "$INITRD" || {
        skip_case "initramfs" "tools/build_initramfs.sh failed"
        return 1
    }
    [ -n "$BUSYBOX" ] || {
        skip_case "共享目录用例" "install busybox or set BUSYBOX=/path/to/busybox"
        return 1
    }
}
