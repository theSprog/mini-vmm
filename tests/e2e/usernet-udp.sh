#!/usr/bin/env bash
# tests/e2e/usernet-udp.sh — --netdev user 的 guest 经 host 的 socket 访问外面：UDP、DNS、ping、traceroute、路径 MTU、分片，以及外面报告的各种 ICMP 错误
#
#   在 namespace 里搭一个小互联网，VMM 以普通进程的身份待在最左边：
#
#     guest ─ VMM 192.0.2.2 ─ r1 192.0.2.1 | 198.51.100.1 ─ r2 198.51.100.2 | 203.0.113.1 ─ far 203.0.113.2, .3
#                                                                      MTU 1300
#
# 用法：
#   ./tests/e2e/usernet-udp.sh       全部
#   ./tests/e2e/usernet-udp.sh -a    只跑自动用例
#   ./tests/e2e/usernet-udp.sh -m    只看人工指引
#
# 判据来自协议栈之外：回答由另一个 namespace 里的程序给出，ICMP 错误由那里的内核（路由器）发出，
# 收下它们的是没改过的 guest 内核，错误的类型、发出者和学到的 MTU 都由 guest 的 socket 报告。
# 流的时限、分片的各种畸形由单元测试 usernet_flow_test、usernet_frag_test 和 fuzz target
# usernet_fuzz 验证。
#
# 需要非特权 user namespace 和 dnsmasq，缺了整个 suite SKIP；tcpdump 没有安装时，读 pcap 的
# 用例 SKIP。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

GUEST_IP=10.0.2.15
GATEWAY=10.0.2.2
DNS=10.0.2.3
VMM_IP=192.0.2.2
R1=192.0.2.1
R2=198.51.100.2
FAR=203.0.113.2
FAR2=203.0.113.3
NOBODY=203.0.113.99
# r1 的路由表里标成禁止的，和 VMM 所在的 namespace 没有路由的
FORBIDDEN=198.18.0.1
NO_ROUTE=100.64.0.1
FAR_MTU=1300
ECHO_PORT=7000
WHO_PORT=7001
WHO2_PORT=7002
LOCAL_PORT=7003
# 协议栈的流表能放下多少条流
FLOWS=256

# 内核丢掉的坏包：IP 首部错误、重组失败、各层的校验和错误。ICMP 的 InErrors 不算：traceroute 用原始
# socket 发探测，内核找不到差错对应的 UDP socket 也记在那里
GUEST_ERRORS='awk "/^(Ip|Icmp|Udp):/ { if (!(\$1 in h)) { h[\$1] = \$0 } else { split(h[\$1], n); for (i = 2; i <= NF; i++) if (n[i] ~ /^(InHdrErrors|InTruncatedPkts|InCsumErrors|ReasmFails)\$/) s += \$i } } END { print \"ERRORS-\" s + 0 }" /proc/net/snmp'

# ------------------------------------------------------------------ namespace 里
# 两端各在一个 namespace 的线：link NS1 名字 地址 NS2 名字 地址
link() {
    ip link add "$2" netns "$1" type veth peer name "$5" netns "$4" &&
        ip -n "$1" addr add "$3/24" dev "$2" && ip -n "$1" link set "$2" up &&
        ip -n "$4" addr add "$6/24" dev "$5" && ip -n "$4" link set "$5" up
}

build_internet() {
    local ns
    mount -t tmpfs tmpfs /run && mkdir /run/netns || return 1
    for ns in vmm r1 r2 far; do
        ip netns add $ns && ip -n $ns link set lo up || return 1
    done
    link vmm v0 $VMM_IP r1 v0 $R1 && link r1 v1 198.51.100.1 r2 v1 $R2 &&
        link r2 v2 203.0.113.1 far v2 $FAR || return 1
    ip -n r2 link set v2 mtu $FAR_MTU && ip -n far link set v2 mtu $FAR_MTU &&
        ip -n far addr add $FAR2/24 dev v2 &&
        ip -n vmm route add 198.51.100.0/24 via $R1 && ip -n vmm route add 203.0.113.0/24 via $R1 &&
        ip -n vmm route add $FORBIDDEN via $R1 && ip -n r1 route add prohibit $FORBIDDEN &&
        ip -n r1 route add 203.0.113.0/24 via $R2 && ip -n r2 route add 192.0.2.0/24 via 198.51.100.1 &&
        ip -n far route add default via 203.0.113.1 || return 1
    # 路由器默认限制每个目标每秒收到的 ICMP 错误，traceroute 会缺几行
    for ns in r1 r2 far; do
        ip netns exec $ns sysctl -qw net.ipv4.ip_forward=1 net.ipv4.icmp_ratelimit=0 || return 1
    done
    printf 'nameserver %s\n' $FAR > "$WORK/resolv.conf" &&
        mount --bind "$WORK/resolv.conf" /etc/resolv.conf
}

# 在 namespace $1 里起一个 udp_peer.py，绑定好端口才返回
start_peer() {
    local ns="$1" fifo="$WORK/peer.$1" line; shift
    mkfifo "$fifo"
    ip netns exec "$ns" python3 "$TESTS_DIR/udp_peer.py" "$@" > "$fifo" &
    read -r line < "$fifo" && [ "$line" = ready ]
}

# 只回答 far.test 的域名服务器，监听 $1，把它解析成 $2。dnsmasq 绑定好端口才转入后台，命令返回就说
# 明能用了。--local 让它对 AAAA 回答“没有这种记录”，否则是“拒绝”，guest 会当作整个查询失败
start_dns() {
    ip netns exec far dnsmasq --conf-file=/dev/null --no-resolv --no-hosts --user=root --group= \
        --pid-file= --bind-interfaces --listen-address="$1" --except-interface=lo --local=/far.test/ --address="/far.test/$2"
}

# 新的 namespace 不许任何人打开 ping socket，所以第一步是被拒绝的样子
boot_guest() {
    ip netns exec vmm python3 "$GUEST_SHELL" --timeout 150 \
        --cmd "for i in 1 2; do ping -c 1 -W 2 $FAR; echo DENIED-\$?; done; ping -c 1 -W 5 $GATEWAY && echo PING-GW-still" \
        --host "sysctl -qw net.ipv4.ping_group_range='0 0'" \
        --cmd "echo nameserver $DNS > /etc/resolv.conf; udpping $FAR $ECHO_PORT 100" \
        --cmd "for p in $WHO_PORT $WHO2_PORT; do udpping -p 4000 -t $FAR \$p 1; done; udpping -p 4001 -t $FAR $WHO_PORT 1" \
        --cmd "udpping $GATEWAY $LOCAL_PORT 200" \
        --cmd "ping -c 3 -W 5 $FAR; ping -c 1 -W 5 far.test" \
        --host "echo nameserver $FAR2 > '$WORK/resolv.conf'" \
        --cmd "ping -c 1 -W 5 far.test" \
        --cmd "traceroute -n -q 1 -w 5 -m 8 $FAR" \
        --cmd "traceroute -I -n -q 1 -w 5 -m 8 $FAR" \
        --cmd "for a in $FAR $NOBODY $FORBIDDEN $NO_ROUTE; do echo TO-\$a; udpping \$a 9 10; done" \
        --cmd "udpping -f $FAR $ECHO_PORT 1400; udpping -d $FAR $ECHO_PORT 1401; udpping -d $FAR $ECHO_PORT 1402" \
        --cmd "udpping $FAR $ECHO_PORT 1403; udpping $FAR $ECHO_PORT 9000; udpping $GATEWAY $LOCAL_PORT 65507" \
        --cmd "ping -c 1 -W 5 -s 5000 $FAR && echo PING-5000-ok; ping -c 1 -W 5 -s 5000 $GATEWAY && echo PING-GW-ok" \
        --cmd "$GUEST_ERRORS" \
        --cmd "i=0; while [ \$i -lt $((FLOWS + 50)) ]; do udpping -p \$((10000 + i)) $FAR $ECHO_PORT 20; i=\$((i + 1)); done | sort | uniq -c" \
        --host "echo SOCKETS-\$(ls -l /proc/\$VMM_PID/fd | grep -c socket)" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev "user,id=n0,pcap=$WORK/n0.pcap" \
        --device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd "$INITRD" "$VMLINUX"
}

in_netns() {
    build_internet && start_peer far $ECHO_PORT $WHO_PORT=who $WHO2_PORT=who &&
        start_peer vmm 127.0.0.1:$LOCAL_PORT && start_dns $FAR $FAR && start_dns $FAR2 $FAR2 || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    boot_guest
}

# ------------------------------------------------------------------
# 输出里从 $1 所在的行到下一个提示符，成为当前用例的输出
section() {
    CUR_OUT="$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | awk -v s="$1" '
        /^\[guest / { on = 0 }
        /^\[guest / && index($0, s) { on = 1 }
        on')"
}

flow_cases() {
check_case "UDP 往返，回答的来源和 guest 发往的地址一致"
expect_rc 0
expect_line "UDP 100 ok"
end_case

check_case "guest 的一个端口对外是一个端口，发给不同的目标也不变；另一个端口对外不同"
section "udpping -p 4000"
local seen=()
mapfile -t seen < <(printf '%s\n' "$CUR_OUT" | sed -n "s/^UDP 1 reply $VMM_IP://p")
expect_same "replies" "${#seen[@]}" 3
expect_same "the port seen by two destinations" "${seen[0]:-}" "${seen[1]:-}"
expect_test "want another port, got ${seen[2]:-nothing}" "${seen[0]:-}" != "${seen[2]:-}"
end_case

check_case "$GATEWAY 上的服务就是 host 自己 127.0.0.1 上的服务"
expect_line "UDP 200 ok"
end_case

check_case "流的数目有上限：guest 用了更多端口，每个都通，host 的 socket 不超过 $FLOWS 个"
expect_re "^ *$((FLOWS + 50)) UDP 20 ok"
local n
n="$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^SOCKETS-//p')"
# 网卡和协议栈之间的 socketpair 也算在内
expect_test "want at most $((FLOWS + 2)) sockets, got $n" "$n" -le $((FLOWS + 2))
expect_test "want the table full, got $n" "$n" -ge "$FLOWS"
end_case
}

name_cases() {
check_case "guest 经 $DNS 解析名字；host 换了域名服务器，下一次查询就用新的"
expect_re "^PING far\.test \($FAR\)"
expect_re "^PING far\.test \($FAR2\)"
expect_re "^64 bytes from $FAR2: seq=0 "
end_case

check_case "ping 外面的主机"
section "ping -c 3"
expect_has "3 packets transmitted, 3 packets received, 0% packet loss"
end_case
}

error_cases() {
local how
for how in "traceroute -n" "traceroute -I"; do
    check_case "$how：每一跳都是真正的路由器"
    section "$how"
    local hops
    hops="$(printf '%s\n' "$CUR_OUT" | awk '$1 ~ /^[0-9]+$/ { printf "%s ", $2 }')"
    expect_same "hops" "$hops" "$GATEWAY $R1 $R2 $FAR "
    end_case
done

check_case "外面报告的不可达到了 guest 的 socket，类型和发出者都是原来的"
section "for a in $FAR"
expect_same "errors" "$(printf '%s\n' "$CUR_OUT" | sed -n 's/^UDP 10 error \(.*\) mtu.*/\1/p')" \
"ECONNREFUSED icmp 3/3 from $FAR
EHOSTUNREACH icmp 3/1 from $R2
EHOSTUNREACH icmp 3/13 from $R1
ENETUNREACH icmp 3/0 from $GATEWAY"
end_case

check_case "host 不许打开 ping socket 时，guest 立刻得知被禁止，警告只有一次，网关照样回答"
expect_line "DENIED-1"
expect_not "DENIED-0"
expect_line "PING-GW-still"
expect_same "warnings" "$(printf '%s\n' "$BOOT_OUT" | grep -c 'the guest cannot ping other hosts')" 1
end_case
}

fragment_cases() {
check_case "guest 不许分片，路上的 MTU 又太小：guest 得知这条路的 MTU，下一次自己拒绝"
expect_line "UDP 1401 error EMSGSIZE icmp 3/4 from $R2 mtu $FAR_MTU"
expect_line "UDP 1402 error EMSGSIZE local mtu $FAR_MTU"
end_case

check_case "允许分片时，太大的数据报由路上的路由器切开，来回都完整"
expect_line "UDP 1400 ok"
end_case

check_case "guest 自己切开的数据报重组后送出，大的回答切开后送回"
expect_line "UDP 1403 ok"
expect_line "UDP 9000 ok"
expect_line "UDP 65507 ok"
expect_line "PING-5000-ok"
expect_line "PING-GW-ok"
expect_re "user network:.* frag\.reassembled "
expect_not "frag.bad"
expect_not "frag.timeout"
expect_not "frag.evicted"
end_case

check_case "guest 没有丢掉任何坏包，协议栈也没有收到坏包"
expect_line "ERRORS-0"
expect_not ".bad_"
end_case

command -v tcpdump > /dev/null || {
    skip_case "pcap" "tcpdump is not installed"
    return
}
check_case "tcpdump 读得懂每一帧，协议栈算的校验和都对"
CUR_OUT="$(tcpdump -nn -vv -r "$WORK/n0.pcap" "src net 10.0.2.0/28 and not src $GUEST_IP or src net not 10.0.2.0/24" 2>&1)"
CUR_RC=$?
expect_rc 0
expect_re "$FAR\.$ECHO_PORT > $GUEST_IP\.[0-9]+: \[udp sum ok\]"
expect_re "ICMP $FAR udp port 9 unreachable"
expect_not "bad udp cksum"
expect_not "bad cksum"
expect_not "wrong icmp cksum"
expect_not "truncated"
end_case
}

auto_tests() {
guest_ready || return
command -v dnsmasq > /dev/null || {
    skip_case "usernet-udp" "dnsmasq is not installed"
    return
}
# 自己的 pid namespace：里面的服务随第一个进程一起结束
unshare -Urnmpf --mount-proc --kill-child true 2>/dev/null || {
    skip_case "usernet-udp" "unprivileged user namespaces are disabled (sysctl kernel.unprivileged_userns_clone / user.max_user_namespaces)"
    return
}
BOOT_OUT="$(unshare -Urnmpf --mount-proc --kill-child bash "$0" --in-netns "$WORK" 2>&1 < /dev/null)"
BOOT_RC=$?
case "$BOOT_OUT" in *NETNS-SETUP-FAILED*)
    check_case "搭好测试用的网络"
    expect_not "NETNS-SETUP-FAILED"
    end_case
    return ;;
esac

head1 "UDP 流"
flow_cases
head1 "DNS 和 ping"
name_cases
head1 "ICMP 错误"
error_cases
head1 "分片和路径 MTU"
fragment_cases
}

manual_guide() {
guide "从 guest 访问真正的互联网" \
"$VMM --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd $INITRD $VMLINUX" \
"guest 里 echo nameserver $DNS > /etc/resolv.conf，然后 ping、nslookup、traceroute -n 任何名字，
结果和在 host 上做的一样，只是 traceroute 多出第一跳 $GATEWAY。ping 要求 host 上当前用户的组在
sysctl net.ipv4.ping_group_range 的范围里"
}

case "${1:-}" in
--in-netns) WORK="$2"; in_netns; exit ;;
esac
WORK="$(mktemp -d "${TMPDIR:-/tmp}/usernet-udp.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
suite_main "$@"
