#!/usr/bin/env bash
# tests/e2e/usernet-link.sh — --netdev user：不需要特权，e1000 和 virtio-net 的 guest 都能 ping 通进程内的网关；--netdev 的 pcap= 存下的帧 tcpdump 能读
#
#   guest 手工配好 10.0.2.15/24，和 VMM 进程里的网关 10.0.2.2 通信：各种长度的 ping、网关反过来
#   问 guest 的地址、地址冲突探测、改 MAC。每次启动同时存 pcap，另外用 TAP 启动一次存 pcap
#
# 用法：
#   ./tests/e2e/usernet-link.sh       全部
#   ./tests/e2e/usernet-link.sh -a    只跑自动用例
#   ./tests/e2e/usernet-link.sh -m    只看人工指引
#
# 判据都来自协议栈之外：没改过的 Linux 网络栈和 BusyBox 的 ping、arping 收不收它的帧，guest 的
# 错误计数，以及 tcpdump 对 pcap 里每一帧的解析和校验和检查。畸形的帧 Linux 不会发，由单元测试
# usernet_test 和 fuzz target usernet_fuzz 验证。
#
# 除了 TAP 那次启动（在 unshare -rn 的 namespace 里），都直接以当前用户运行，不建任何网卡。
# tcpdump 没有安装时，读 pcap 的用例 SKIP。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

GUEST_IP=10.0.2.15
GUEST_MAC=52:54:00:ab:cd:ef
NEW_MAC=52:54:00:ab:cd:01
GATEWAY=10.0.2.2
GATEWAY_MAC=52:55:0a:00:02:02
HOST_IP=10.0.2.1

GUEST_UP="ip link set eth0 up; ip addr add $GUEST_IP/24 dev eth0; for i in \$(seq 100); do [ \"\$(cat /sys/class/net/eth0/carrier 2>/dev/null)\" = 1 ] && break; sleep 0.1; done"
# 网卡的每一种错误，和 IP、ICMP 的首部错误、校验和错误，全部加起来
GUEST_ERRORS='N=$(cat /sys/class/net/eth0/statistics/*_errors | awk "{ s += \$1 } END { print s }"); P=$(awk "/^(Ip|Icmp):/ { if (!(\$1 in h)) { h[\$1] = \$0 } else { split(h[\$1], n); for (i = 2; i <= NF; i++) if (n[i] ~ /^(InHdrErrors|InTruncatedPkts|InErrors|InCsumErrors)\$/) s += \$i } } END { print s + 0 }" /proc/net/snmp); echo ERRORS-$N-$P'

# ping 一次，$1 是数据的字节数，成功时打印 PING-<字节数>-ok
ping_of() {
    echo "ping -c 1 -W 5 -s $1 $GATEWAY && echo PING-$1-ok"
}

# $1 是网卡类型，$2 是工作目录里的文件名
boot_user() {
    # 广播 ping 放在读错误计数之后：guest 自己也收到这个广播，Linux 不回答它并记一次 InErrors。
    # 第一个 ping 之前 guest 写死了网关的地址，不会去问，网关也就无从知道 guest 的地址，要自己
    # 问一次才能回答
    python3 "$GUEST_SHELL" --timeout 120 \
        --cmd "$GUEST_UP" \
        --cmd "arp -s $GATEWAY $GATEWAY_MAC && $(ping_of 56 | sed s/PING-56/PING-static/)" \
        --cmd "arp -d $GATEWAY; ping -c 3 -W 5 $GATEWAY" \
        --cmd "echo NEIGH-\$(ip neigh show $GATEWAY | awk '{ print \$5 }')" \
        --cmd "$(ping_of 0)" --cmd "$(ping_of 1)" --cmd "$(ping_of 1472)" \
        --cmd "arping -c 2 -I eth0 $GATEWAY; echo ARPING-\$?" \
        --cmd "arping -D -c 2 -I eth0 $GATEWAY; echo DAD-USED-\$?" \
        --cmd "arping -D -c 1 -w 1 -I eth0 10.0.2.99; echo DAD-FREE-\$?" \
        --cmd "ping -c 1 -W 1 10.0.2.99; echo NOBODY-\$?" \
        --cmd "ip link set eth0 down; ip link set eth0 address $NEW_MAC; ip link set eth0 up; $(ping_of 100)" \
        --cmd "$GUEST_ERRORS" \
        --cmd "ping -c 1 -W 1 10.0.2.255; echo BROADCAST-\$?" \
        --cmd "echo OFFLOADS-\$(cut -c1-3,8-9,12-13 /sys/class/net/eth0/device/features 2>/dev/null)" \
        --host "grep CapEff /proc/\$VMM_PID/status; echo TUN-FDS-\$(ls -l /proc/\$VMM_PID/fd | grep -c net/tun)" \
        --host "cp '$WORK/$2.pcap' '$WORK/$2.live.pcap'" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev "user,id=n0,pcap=$WORK/$2.pcap" \
        --device "$1,netdev=n0,mac=$GUEST_MAC" --initrd "$INITRD" "$VMLINUX"
}

# 在新的 user + net namespace 里执行
boot_tap() {
    ip link set lo up && ip tuntap add dev tap0 mode tap && ip link set tap0 up &&
        ip addr add "$HOST_IP/24" dev tap0 || { echo "NETNS-SETUP-FAILED"; return 1; }
    python3 "$GUEST_SHELL" --timeout 120 \
        --cmd "$GUEST_UP" \
        --cmd "ping -c 3 -W 5 $HOST_IP" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev "tap,id=n0,ifname=tap0,pcap=$WORK/tap.pcap" \
        --device "virtio-net-pci,netdev=n0,mac=$GUEST_MAC" --initrd "$INITRD" "$VMLINUX"
}

# ------------------------------------------------------------------
# 名为 $1 的启动的输出作为后面用例的 BOOT_OUT
use_boot() {
    BOOT_OUT="$(cat "$WORK/$1.out")"
    BOOT_RC="$(cat "$WORK/$1.rc")"
}

# netdev 关闭时报告的帧数，也就是 pcap 里应该有几帧
frames_reported() {
    printf '%s\n' "$BOOT_OUT" |
        sed -n 's/.*netdev n0: rx \([0-9]*\) frames, \([0-9]*\) dropped by the NIC.*; tx \([0-9]*\) frames.*/\1 \2 \3/p' |
        awk '{ print $1 + $2 + $3 }'
}

# tcpdump 解析 pcap 文件 $1 的结果作为当前用例的输出。-vv 让它检查每一层的校验和
dump() {
    CUR_OUT="$(tcpdump -nn -e -vv -r "$WORK/$1.pcap" 2>&1)"
    CUR_RC=$?
}

# 有多少帧匹配过滤表达式 $2
count() {
    tcpdump -nn -r "$WORK/$1.pcap" "$2" 2>/dev/null | wc -l
}

# ------------------------------------------------------------------
# 网卡类型 $1、名为 $2 的启动
user_cases() {
use_boot "$2"

check_case "$1：不需要特权，也没有打开 TAP"
expect_rc 0
[ "$(id -u)" = 0 ] || expect_re "^CapEff:	0+$"
expect_has "TUN-FDS-0"
end_case

check_case "$1：ping 通网关，MAC 是 $GATEWAY_MAC"
expect_has "3 packets transmitted, 3 packets received, 0% packet loss"
expect_line "NEIGH-$GATEWAY_MAC"
end_case

check_case "$1：没有数据、一个字节、正好填满 MTU 的 ping 都通"
expect_line "PING-0-ok"
expect_line "PING-1-ok"
expect_line "PING-1472-ok"
end_case

check_case "$1：guest 没问过网关的地址时，网关自己去问 guest 的"
expect_line "PING-static-ok"
if command -v tcpdump > /dev/null; then
    CUR_OUT="$(tcpdump -nn -r "$WORK/$2.pcap" arp 2>/dev/null)"
    expect_re "Request who-has $GUEST_IP tell $GATEWAY,"
fi
end_case

check_case "$1：arping 得到回答；探测网关的地址得知已被占用，探测没人用的地址得知空闲"
expect_line "ARPING-0"
expect_line "DAD-USED-1"
expect_line "DAD-FREE-0"
end_case

check_case "$1：别的地址没有人回答，广播 ping 也没有"
expect_line "NOBODY-1"
expect_line "BROADCAST-1"
expect_re "user network:.* icmp\.broadcast 1( |$)"
end_case

check_case "$1：guest 改了 MAC 之后照常通信"
expect_line "PING-100-ok"
end_case

# ping 通了不说明 ICMP 的校验和是对的：BusyBox 的 ping 用原始 socket，在内核检查校验和之前就拿到
# 了回答。只有内核自己的计数看得出来
check_case "$1：guest 没有看到任何错误，网关也没有收到坏帧"
expect_line "ERRORS-0-0"
expect_not "ipv4.bad"
expect_not "icmp.bad"
expect_not "arp.bad"
expect_not "eth.bad"
end_case

pcap_cases "$1" "$2" "$GATEWAY" "$GATEWAY_MAC"
}

# $1 是标题，$2 是启动的名字，$3 和 $4 是对面的 IP 和 MAC
pcap_cases() {
command -v tcpdump > /dev/null || {
    skip_case "$1：pcap" "tcpdump is not installed"
    return
}

check_case "$1：pcap 里的帧数和 netdev 报告的一样，tcpdump 读到文件末尾，没有坏校验和"
local want got
want="$(frames_reported)"
dump "$2"
got="$(count "$2" "")"
expect_rc 0
expect_same "frames in the file" "$got" "$want"
expect_not "truncated"
expect_not "bad cksum"
expect_not "wrong icmp cksum"
expect_not "invalid"
end_case

check_case "$1：pcap 里每个 echo request 都在它的 reply 之前，MAC 地址是对的"
CUR_OUT="$(tcpdump -nn -e -r "$WORK/$2.pcap" "icmp and host $3 and host $GUEST_IP" 2>/dev/null)"
expect_test "want at least 3 replies" "$(count "$2" "icmp[icmptype] == icmp-echoreply")" -ge 3
expect_re "$GUEST_MAC > $4, .* $GUEST_IP > $3: ICMP echo request"
expect_re "$4 > $GUEST_MAC, .* $3 > $GUEST_IP: ICMP echo reply"
# 把 id 和 seq 当作一问一答的名字：回答时必须已经问过，最后没有剩下没回答的
expect_same "requests and replies pair up" "$(printf '%s\n' "$CUR_OUT" | awk '
    match($0, /id [0-9]+, seq [0-9]+/) {
        k = substr($0, RSTART, RLENGTH)
        if (/echo request/) open[k]++
        else if (open[k]-- < 1) bad++
    }
    END { for (k in open) left += open[k]; print bad + left + 0 }')" 0
end_case
}

# ------------------------------------------------------------------
auto_tests() {

head1 "命令行约束"

run_case "--netdev help 列出 user，并说明 pcap=" "$VMM" --netdev help
expect_rc 0
expect_re '^  user +a gateway inside this process at 10.0.2.2 with DHCP and DNS'
expect_has "Every type takes pcap=FILE"
end_case

run_case "pcap= 不能和 vhost=on 一起用" \
    "$VMM" --mode linux --netdev tap,id=n0,ifname=t0,vhost=on,pcap=/tmp/x --device virtio-net-pci,netdev=n0 \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "pcap= does not work with vhost=on"
expect_not "KVM API"
end_case

guest_ready || return

head1 "guest（$GUEST_IP）和进程内的网关（$GATEWAY）"
local spec pids=()
for spec in e1000 virtio-net-pci; do
    { boot_user "$spec" "$spec" > "$WORK/$spec.out" 2>&1 < /dev/null; echo $? > "$WORK/$spec.rc"; } &
    pids+=($!)
done
if unshare -rn true 2>/dev/null; then
    { unshare -rn bash "$0" --in-netns "$WORK" > "$WORK/tap.out" 2>&1 < /dev/null; echo $? > "$WORK/tap.rc"; } &
    pids+=($!)
fi
wait "${pids[@]}"

user_cases e1000 e1000
user_cases virtio-net-pci virtio-net-pci

check_case "virtio-net-pci：没有协商任何校验和、分段的 offload，guest 发来的帧都是完整的"
expect_line "OFFLOADS-0000000"
end_case

if command -v tcpdump > /dev/null; then
    # 复制文件时 guest 还在运行，VMM 还没有关闭它
    check_case "运行中的 pcap 已经能读，之前的 ping 都在里面"
    dump virtio-net-pci.live
    expect_rc 0
    expect_not "truncated"
    expect_test "want the replies to all pings" "$(count virtio-net-pci.live "icmp[icmptype] == icmp-echoreply")" -ge 8
    end_case
fi

head1 "TAP 后端的 pcap（unshare -rn，$HOST_IP <-> $GUEST_IP）"
if [ ! -f "$WORK/tap.rc" ]; then
    skip_case "TAP 后端的 pcap" "unprivileged user namespaces are disabled (sysctl kernel.unprivileged_userns_clone / user.max_user_namespaces)"
    return
fi
use_boot tap
check_case "tap：guest 和 host 互通"
expect_rc 0
expect_has "3 packets transmitted, 3 packets received, 0% packet loss"
end_case
pcap_cases tap tap "$HOST_IP" ".*"
}

manual_guide() {
guide "用 Wireshark 看 guest 的每一帧" \
"$VMM --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 --initrd $INITRD $VMLINUX" \
"在 guest 里 ip link set eth0 up; ip addr add $GUEST_IP/24 dev eth0; ping $GATEWAY。
另开一个终端运行 tail -c +1 -f /tmp/n0.pcap | tcpdump -nn -e -r -，每个 ping 立刻出现两行；
退出后用 wireshark /tmp/n0.pcap 打开，逐层展开首部"
}

case "${1:-}" in
--in-netns) WORK="$2"; boot_tap; exit ;;
esac
WORK="$(mktemp -d "${TMPDIR:-/tmp}/usernet-link.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
suite_main "$@"
