#!/usr/bin/env bash
# tests/e2e/usernet-tcp-recovery.sh — guest 和 --netdev user 之间的网线会丢包、重复、弄坏、打乱次序时，TCP 的内容仍然一个字节不差，速度和 Linux 自己的 TCP 相当
#
# 用法：
#   ./tests/e2e/usernet-tcp-recovery.sh       全部
#   ./tests/e2e/usernet-tcp-recovery.sh -a    只跑自动用例
#   ./tests/e2e/usernet-tcp-recovery.sh -m    只看人工指引
#
# 网线的毛病由 --netdev 的属性给出（loss、delay 等），对 user 和 tap 一样，所以可以把协议栈换成 host
# 内核的 TCP，在同一条线上比较。判据来自协议栈之外：内容的 sha256 由 tests/tcp_peer.py 计算，协议栈
# 的 SACK 有没有用、合不合理由 guest 内核的计数说明，速度和 host 内核比。每种恢复的步骤由单元测试
# usernet_tcp_recovery_test 逐段验证。
#
# 需要非特权 user namespace，缺了整个 suite SKIP；比较速度的那一组还需要能打开 /dev/net/tun。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$(dirname "${BASH_SOURCE[0]}")/../internet.sh"

PLOT="$ROOT/tools/tcp_plot.py"
HASH_PORT=7000
BYTES_PORT=7002
# 每一种毛病都有，来回 10 毫秒。带宽给得足够，瓶颈是丢包
BAD_LINK="loss=3,duplicate=2,corrupt=1,reorder=3,delay=5"
SIZE=$((2 << 20))
CONNECTIONS=10
SMALL=30000
# 比较速度的线：没有瓶颈，速度由 cwnd 从随机的丢包里恢复得多快决定
FAIR_LINK="loss=1,delay=10"
FAIR=$((6 << 20))

netstat_value() {
    echo "awk '/^$1:/ { if (!n) { n = split(\$0, h); next } for (i = 2; i <= n; i++) if (h[i] == \"$2\") print \"$2-\" \$i }' /proc/net/$3"
}

# ------------------------------------------------------------------ namespace 里
setup_host() {
    ip link set lo up && mount -t tmpfs tmpfs /run && mkdir /run/netns &&
        ip netns add vmm && ip -n vmm link set lo up &&
        start_peer vmm tcp_peer.py $HASH_PORT=hash $BYTES_PORT=bytes || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
}

boot() {
    local net="$1" ip="$2"; shift 2
    ip netns exec vmm python3 "$GUEST_SHELL" --timeout 80 --cmd "ping -c 1 -W 5 $GATEWAY" "$@" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 256M --monitor "$MONITOR" --netdev "$net" --device virtio-net-pci,netdev=n0 \
        --append "$ip" --initrd "$INITRD" "$VMLINUX"
}

# 协议栈到现在为止问过几次窗口
probes() {
    python3 "$TESTS_DIR/monitor_client.py" "$MONITOR" "info usernet" | sed -n 's/.* tcp\.probe \([0-9]*\).*/\1/p' | grep . || echo 0
}

# 不能看 guest 有一阵没收到东西就当作窗口关上了：这条线会丢包，等着重传的时候也是安静的。
# 次数的上限兜的是协议栈不问
in_netns_wait_probe() {
    local n
    for ((n = 0; n < 300; n++)); do
        [ "$(probes)" -le "$(cat "$WORK/probes")" ] || return 0
        sleep 0.1
    done
}
in_netns_count_probes() { probes > "$WORK/probes"; }

in_netns_bad() {
    setup_host || return
    # 接收缓冲小一些，guest 的程序不读时窗口才关得上
    boot "user,id=n0,$BAD_LINK" ip=dhcp \
        --cmd "head -c $SIZE /dev/urandom > /tmp/up; sha256sum < /tmp/up; nc $GATEWAY $HASH_PORT < /tmp/up; rm /tmp/up" \
        --cmd "echo $SIZE | nc $GATEWAY $BYTES_PORT | sha256sum" \
        --cmd "i=0; while [ \$i -lt $CONNECTIONS ]; do n=\$(($SMALL + i * 7001)); { echo \$n | nc $GATEWAY $BYTES_PORT | sha256sum | sed \"s/^/MANY-\$n /\"; } & i=\$((i + 1)); done; wait" \
        --host "'$0' --in-netns '$WORK' count_probes" \
        --cmd "echo 4096 32768 65536 > /proc/sys/net/ipv4/tcp_rmem; mkfifo /tmp/go; { echo $((SIZE + 1)) | nc $GATEWAY $BYTES_PORT | { read x < /tmp/go; sha256sum; } > /tmp/sum; } &" \
        --host "'$0' --in-netns '$WORK' wait_probe" \
        --cmd "echo > /tmp/go; wait; cat /tmp/sum" \
        --cmd "$(netstat_value TcpExt TCPSackRecovery netstat); $(netstat_value TcpExt TCPSACKDiscard netstat); $(netstat_value TcpExt TCPRcvCollapsed netstat); $(netstat_value Tcp InErrs snmp)"
}

fair_guest() {
    boot "$1" "$2" --cmd "time -p sh -c 'echo $FAIR | nc $GATEWAY $BYTES_PORT | sha256sum'" \
        --cmd "head -c $FAIR /dev/urandom > /tmp/up; sha256sum < /tmp/up; time -p nc $GATEWAY $HASH_PORT < /tmp/up"
}

in_netns_stack() {
    setup_host && fair_guest "user,id=n0,$FAIR_LINK,congestion=$1,tcp-trace=$WORK/trace.csv" ip=dhcp
}
in_netns_cubic() { in_netns_stack cubic; }
in_netns_reno() { in_netns_stack reno; }

in_netns_linux() {
    setup_host && ip netns exec vmm sysctl -qw net.ipv4.tcp_congestion_control=cubic &&
        ip netns exec vmm ip tuntap add t0 mode tap && ip -n vmm addr add $GATEWAY/24 dev t0 &&
        ip -n vmm link set t0 up || {
        echo "NETNS-SETUP-FAILED"
        return
    }
    fair_guest "tap,id=n0,ifname=t0,$FAIR_LINK" "ip=$GUEST_IP::$GATEWAY:255.255.255.0::eth0:off"
}

# ------------------------------------------------------------------
digest() {
    python3 "$TESTS_DIR/tcp_peer.py" --digest "$@"
}

# 协议栈的计数 $1，没有出现过就是 0
counter() {
    printf '%s\n' "$BOOT_OUT" | sed -n "s/.*user network:.* $1 \([0-9]*\).*/\1/p" | grep . || echo 0
}

expect_upload() {
    local sum
    section "head -c $1"
    sum="$(printf '%s\n' "$CUR_OUT" | sed -n 's/^\([0-9a-f]\{64\}\)  -$/\1/p')"
    expect_same "digest of the upload" "$(printf '%s\n' "$CUR_OUT" | grep "^$1 ")" "$1 $sum"
}

bad_link_cases() {
check_case "网线真的有每一种毛病（$BAD_LINK）"
expect_rc 0
local dir
for dir in "from the guest" "to the guest"; do
    expect_re "link: $dir: [0-9]+ frames, [1-9][0-9]* lost, [1-9][0-9]* duplicated, [1-9][0-9]* corrupted, [1-9][0-9]* reordered"
done
end_case

check_case "guest 发出的内容完整：先到的段留着，等前面的补上（$(counter tcp.early) 段先到）"
expect_test "want early segments" "$(counter tcp.early)" -gt 0
expect_upload $SIZE
end_case

check_case "guest 的内核用协议栈报告的 SACK 找到了丢掉的段，没有一条是它认为不合理的"
expect_re "^TCPSackRecovery-[1-9]"
expect_line "TCPSACKDiscard-0"
end_case

check_case "发给 guest 的内容完整：丢了的重传（$(counter tcp.retransmitted) 段，$(counter tcp.recovery) 次由 SACK 发现，$(counter tcp.rto) 次超时）"
expect_test "want retransmitted segments" "$(counter tcp.retransmitted)" -gt 0
expect_test "want losses found by SACK" "$(counter tcp.recovery)" -gt 0
expect_line "$(digest $SIZE)  -"
end_case

check_case "坏了的段两边都扔掉"
expect_test "want bad checksums" $(($(counter tcp.bad_checksum) + $(counter ipv4.bad_checksum))) -gt 0
expect_re "^InErrs-[1-9]"
end_case

check_case "$CONNECTIONS 条短的连接同时在这条线上，每一条的内容都对"
local i sizes=()
for ((i = 0; i < CONNECTIONS; i++)); do
    sizes+=($((SMALL + i * 7001)))
done
expect_same "digests" "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^MANY-\([0-9]* [0-9a-f]*\) .*/\1/p' | sort -n)" \
    "$(paste -d' ' <(printf '%s\n' "${sizes[@]}") <(digest "${sizes[@]}"))"
end_case

check_case "guest 的程序不读，窗口关上：协议栈隔一阵问一次（$(counter tcp.probe) 次）；接着读，内容完整"
expect_test "want window probes" "$(counter tcp.probe)" -gt 0
expect_line "$(digest $((SIZE + 1)))  -"
end_case
}

# $1 的 guest 里第 $2 次 time 量出的时间，单位是 10 毫秒
centiseconds() {
    tr -d '\r' < "$WORK/$1.out" | awk -v n="$2" '$1 == "real" && ++k == n { print int($2 * 100) }'
}

fair_cases() {
local who down up
for who in cubic reno; do
    check_case "拥塞控制 $who：两个方向的内容完整（下载 $(centiseconds $who 1)0 ms，上传 $(centiseconds $who 2)0 ms）"
    BOOT_OUT="$(cat "$WORK/$who.out")"
    CUR_OUT="$BOOT_OUT"
    expect_line "$(digest $FAIR)  -"
    expect_upload $FAIR
    end_case
done

run_case "tcp-trace 记下的和计数一致，能画成图" \
    "$PLOT" "cubic=$WORK/cubic/trace.csv" "reno=$WORK/reno/trace.csv" --connection ":$BYTES_PORT" -o "$WORK/plot.svg"
expect_rc 0
# SYN 和 FIN 也各占一个序号
for who in cubic reno; do
    BOOT_OUT="$(cat "$WORK/$who.out")"
    expect_re "^$who: .* acked $((FAIR + 2)) bytes .* recoveries $(counter tcp.recovery), timeouts $(counter tcp.rto),"
done
python3 -c 'import sys, xml.dom.minidom as m; m.parse(sys.argv[1])' "$WORK/plot.svg" || expect_test "want well-formed SVG" 1 -eq 0
end_case

check_case "丢一次包，cubic 把窗口减到七成，reno 减到一半"
CUR_OUT="$(for who in cubic reno; do
    awk -F, -v w=$who '$3 == "recovery" { r[n++] = $6 / before } { before = $5 }
        END { for (i = 0; i < n; i++) for (j = i + 1; j < n; j++) if (r[j] < r[i]) { t = r[i]; r[i] = r[j]; r[j] = t }
              m = r[int(n / 2)]; print w, (n < 3 ? "too few" : m > 0.65 && m < 0.72 ? "0.7" : m > 0.45 && m < 0.52 ? "0.5" : m) }' "$WORK/$who/trace.csv"
done)"
expect_line "cubic 0.7"
expect_line "reno 0.5"
end_case

grep -q "real" "$WORK/linux.out" || {
    skip_case "和 Linux 自己的 TCP 比较速度" "cannot create a tap device in a user namespace"
    return
}
down=$(centiseconds linux 1)
up=$(centiseconds linux 2)
check_case "同一条线换成 host 内核的 TCP：下载 ${down}0 ms，上传 ${up}0 ms。协议栈的 cubic 用时不到它的两倍"
expect_test "download of the stack against Linux" "$(centiseconds cubic 1)" -lt $((down * 2))
expect_test "upload of the stack against Linux" "$(centiseconds cubic 2)" -lt $((up * 2))
end_case
}

auto_tests() {
guest_ready || return
unshare -Urnmpf --mount-proc --kill-child true 2>/dev/null || {
    skip_case usernet-tcp-recovery "unprivileged user namespaces are disabled (sysctl kernel.unprivileged_userns_clone / user.max_user_namespaces)"
    return
}
# 几个 guest 同时跑，大部分时间在等网线。各有一个目录，里面的文件才不会撞名
local pids=() who
mkdir "$WORK"/{bad,cubic,reno,linux}
for who in cubic reno linux; do
    run_in_internet "$0" --in-netns "$WORK/$who" $who > "$WORK/$who.out" & pids+=($!)
done
BOOT_OUT="$(run_in_internet "$0" --in-netns "$WORK/bad" bad)"
BOOT_RC=$?

head1 "什么毛病都有的网线"
bad_link_cases
wait "${pids[@]}"
head1 "拥塞控制，以及和 Linux 比较"
BOOT_RC=0
fair_cases
}

manual_guide() {
guide "看拥塞窗口怎样变化" \
"$VMM --mode linux --netdev user,id=n0,rate=10,delay=10,queue=40,tcp-trace=/tmp/t.csv --device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd $INITRD $VMLINUX" \
"host 上先 python3 $TESTS_DIR/tcp_peer.py 127.0.0.1:$BYTES_PORT=bytes &，guest 里 echo 20000000 | nc $GATEWAY $BYTES_PORT | sha256sum，
关机之后 $PLOT /tmp/t.csv -o /tmp/t.svg，用浏览器打开"
}

case "${1:-}" in
--in-netns) WORK="$2"; MONITOR="$WORK/mon"; "in_netns_$3"; exit ;;
esac
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
suite_main "$@"
