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
#   资源：/proc/VMM_PID/fd 的条数。挂载前是基线，两次比较之间 guest 全部归还。
#   属主：VMM 以普通用户运行，只能新建属于自己的文件，它在 guest 里就是 root；别人的文件
#     显示为 65534，权限由 host 内核检查。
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

# share_case 的附加步骤：guest 通过共享映射写的内容 host 能看到；host 改了文件之后，guest
# 里已经存在的映射也跟着变。后一条要求协议能让 guest 的缓存作废，不是每种都有
MAP_GUEST_WRITES=(--cmd 'mapfile write mapped BBBBBBBB; echo WROTE-$?'
                  --host "echo HOSTMAP-\$(head -c 8 $SHARE/mapped)")
MAP_HOST_WRITES=(
    --cmd 'mapfile wait mapped CCCCCCCC 20 > /tmp/map & until [ -s /tmp/map ]; do usleep 10000; done; echo READY-1'
    --host "printf CCCCCCCC | dd of=$SHARE/mapped conv=notrunc 2>/dev/null"
    --cmd 'wait; sed s/^/MAP-/ /tmp/map')

expect_map_guest_writes() {
    expect_line "WROTE-0"
    expect_line "HOSTMAP-BBBBBBBB"
}

# 在 MAP_GUEST_WRITES 之后
expect_map_host_writes() {
    check "a mapping in the guest follows the host (got $(tag MAP | tr '\n' ' '))" \
        test "$(tag MAP | tr '\n' ' ')" = "mapped BBBBBBBB mapped CCCCCCCC "
}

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
    expect_has "guest requested reset via i8042"
    expect_has "AGAIN-host"
    expect_same G4 H4
    expect_line "UMOUNT-ok"
    expect_has "guest requested poweroff via ACPI S5"
    expect_not "Kernel panic"
    expect_not "needs reset"
}

# ------------------------------------------------------------------
# 每个进程各写各读一批文件，几条请求同时在途。校验和不对、少一个文件或残留都会改变输出
PARALLEL='work() { mkdir p$1; for i in $(seq 60); do head -c $((i * 3000)) /dev/urandom > p$1/$i; sha256sum p$1/$i >> /tmp/sums$1; mv p$1/$i p$1/m$i; done; sed -i "s# p$1/# p$1/m#" /tmp/sums$1; sha256sum -c /tmp/sums$1 | grep -c OK; }'

COUNT_FDS='echo FDS-$(ls /proc/$VMM_PID/fd | wc -l)'

# resource_case TYPE MOUNT HELD
#   给由 VMM 自己执行请求的后端。TYPE 是 --device 的类型；MOUNT 是挂载命令，后面接 tag
#   和目录；HELD 是列过一个 700 个文件的目录、并开着一个文件时，VMM 至少多出的 fd 数
resource_case() {
    local type="$1" mount="mkdir -p /mnt; $2 t /mnt && cd /mnt" fds
    fresh_share
    mkdir "$SHARE/many"
    (cd "$SHARE/many" && seq 700 | xargs touch)
    boot_case "$type：多个进程同时读写；卸载、开着文件重启之后 VMM 的 fd 都回到挂载前的数量" \
        --host "$COUNT_FDS" \
        --cmd "$mount && echo MANY-\$(ls -l many | grep -c '^-'); exec 3<mapped" --host "$COUNT_FDS" \
        --cmd "exec 3<&-; $PARALLEL; for p in 1 2 3 4; do work \$p > /tmp/ok\$p & done; wait; echo OK-\$(cat /tmp/ok?)" \
        --cmd "$(manifest G1 /mnt)" --host "$(host_manifest H1)" \
        --cmd 'exec 3<hello; rm -r p? hello; read -r l <&3; echo UNLINKED-$l; exec 3<&-; cd /; umount /mnt; echo UMOUNT-$?' \
        --host "$COUNT_FDS" \
        --cmd "$mount && ls -l many > /dev/null; exec 3<mapped" --host "$COUNT_FDS" \
        --cmd 'reboot -f' \
        --cmd 'echo BACK' --host "$COUNT_FDS" \
        --stop 'poweroff -f' \
        -- "$VMM" --mode linux --smp 2 --mem 512M --device "$type,shared-dir=$SHARE,tag=t" \
           --initrd "$INITRD" "$VMLINUX"
    fds="$(tag FDS | tr '\n' ' ')"
    printf '   fds before, mounted, unmounted, mounted again, after a reboot: %s\n' "$fds"
    expect_rc 0
    expect_line "MANY-700"
    expect_line "OK-60 60 60 60"
    expect_same G1 H1
    expect_line "UNLINKED-from the host"
    expect_line "UMOUNT-0"
    check "the guest gave everything back" bash -c '
        [ $# = 6 ] && [ $3 -ge $(($2 + $1)) ] && [ $4 = $2 ] && [ $5 -ge $(($2 + $1)) ] && [ $6 = $2 ]' _ "$3" $fds
    expect_not "Kernel panic"
    end_case
}

# ------------------------------------------------------------------
# bounds_case NAME MOUNT
#   给由 VMM 自己执行请求的后端。设备类型是 NAME-pci 和 NAME-mmio；MOUNT 同上
bounds_case() {
    local name="$1" mount="$2"
    if [ "$(id -u)" = 0 ]; then
        skip_case "属主与共享目录之外的文件" "run as an ordinary user"
        return
    fi
    fresh_share
    echo secret > "$WORK/secret"
    ln -s "$WORK/secret" "$SHARE/abs"
    ln -s ../secret "$SHARE/rel"
    mkfifo "$SHARE/pipe"
    boot_case "$name：两个共享目录，属主的映射，符号链接和 .. 走不出去" \
        --cmd "mkdir -p /mnt /etc2; $mount t /mnt && $mount etc /etc2 && cd /mnt && stat -c 'OWN-%n %u:%g' hello /etc2/passwd" \
        --cmd 'cat rel 2>&1 | sed s/^/OUT-/; echo LINK-$(readlink abs); ls /mnt/.. | grep -c secret | sed s/^/UP-/' \
        --cmd 'touch /etc2/x 2>&1 | sed s/^/DENIED-/; cat /etc2/shadow 2>&1 | sed s/^/DENIED-/' \
        --cmd 'chown 5:6 hello 2>&1 | sed s/^/DENIED-/; chmod 777 .; chpst -u 7:8 touch mine 2>&1 | sed s/^/DENIED-/' \
        --cmd 'mknod disk b 254 0 2>&1 | sed s/^/DENIED-/' \
        --cmd '(cat pipe | sed s/^/PIPE-/) & echo through > pipe; wait' \
        --host "$BUSYBOX ls $SHARE | tr '\\n' ' ' | sed 's/^/HOST-/'; echo" \
        --stop 'poweroff -f' \
        -- "$VMM" --mode linux --mem 256M --device "$name-pci,shared-dir=$SHARE,tag=t" \
           --device "$name-mmio,shared-dir=/etc,tag=etc" --initrd "$INITRD" "$VMLINUX"
    expect_rc 0
    expect_line "OWN-hello 0:0"
    expect_line "OWN-/etc2/passwd 65534:65534"
    expect_has "OUT-cat: can't open 'rel': No such file or directory"
    expect_line "LINK-$WORK/secret"
    expect_line "UP-0"
    expect_has "DENIED-touch: /etc2/x: Permission denied"
    expect_has "DENIED-cat: can't open '/etc2/shadow': Permission denied"
    expect_has "DENIED-chown: hello: Operation not permitted"
    expect_has "DENIED-touch: mine: Operation not permitted"
    expect_has "DENIED-mknod: disk: Operation not permitted"
    expect_line "PIPE-through"
    expect_line "HOST-abs hello link mapped pipe rel sub "
    expect_not "Kernel panic"
    end_case
}

# owner_case NAME MOUNT：参数同 bounds_case。guest 里的普通用户在共享目录里干活
owner_case() {
    local name="$1" mount="$2" as='chpst -u 1000:1000'
    fresh_share
    boot_case "$name：owner=1000 时 guest 的 1000 号用户能新建、改写、改名，别的普通用户不能" \
        --cmd "dmesg -n 1; mkdir -p /mnt; $mount t /mnt && cd /mnt && stat -c 'OWN-%n %u:%g' . hello" \
        --cmd "$as sh -c 'umask 022; mkdir out && echo one > out/a && echo two >> out/a && chmod 600 out/a && mv out/a out/b' && stat -c 'OWN-%n %a %u:%g' out/b" \
        --cmd "chpst -u 7:8 touch other 2>&1 | sed s/^/DENIED-/" \
        --cmd "echo three > byroot && stat -c 'OWN-%n %u:%g' byroot && $as sh -c 'echo four >> byroot' && echo SHARED-ok" \
        --host "stat -c 'HOST-%n %U' $SHARE/byroot; tr '\n' ' ' < $SHARE/out/b | sed 's/^/HOST-/'; echo" \
        --stop 'poweroff -f' \
        -- "$VMM" --mode linux --mem 256M --device "$name-pci,shared-dir=$SHARE,tag=t,owner=1000" \
           --initrd "$INITRD" "$VMLINUX"
    expect_rc 0
    expect_line "OWN-. 1000:1000"
    expect_line "OWN-hello 1000:1000"
    expect_line "OWN-out/b 600 1000:1000"
    expect_has "DENIED-touch: other: "
    expect_line "OWN-byroot 1000:1000"
    expect_line "SHARED-ok"
    expect_line "HOST-$SHARE/byroot $(id -un)"
    expect_line "HOST-one two "
    expect_not "Kernel panic"
    end_case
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
