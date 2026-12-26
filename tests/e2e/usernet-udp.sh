#!/usr/bin/env bash
# tests/e2e/usernet-udp.sh — --netdev user 的 guest 经 host 的 socket 访问外面：UDP、DNS、ping、traceroute、路径 MTU、分片，以及外面报告的各种 ICMP 错误
#
#   网络的样子见 tests/internet.sh。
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
source "$(dirname "${BASH_SOURCE[0]}")/../internet.sh"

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
    build_internet && start_peer far udp_peer.py $ECHO_PORT $WHO_PORT=who $WHO2_PORT=who &&
        start_peer vmm udp_peer.py 127.0.0.1:$LOCAL_PORT && start_dns $FAR $FAR && start_dns $FAR2 $FAR2 || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    boot_guest
}

# ------------------------------------------------------------------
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
local from_stack="(src net 10.0.2.0/28 and not src $GUEST_IP or src net not 10.0.2.0/24)"
CUR_OUT="$(tcpdump -nn -vv -r "$WORK/n0.pcap" "$from_stack" 2>&1)"
CUR_RC=$?
expect_rc 0
expect_re "$FAR\.$ECHO_PORT > $GUEST_IP\.[0-9]+: \[udp sum ok\]"
expect_re "ICMP $FAR udp port 9 unreachable"
expect_not "bad cksum"
expect_not "wrong icmp cksum"
expect_not "truncated"
# ICMP 错误里引用的是 guest 的原包，guest 把它的 UDP 校验和留给了网卡，不能算在协议栈头上
CUR_OUT="$(tcpdump -nn -vv -r "$WORK/n0.pcap" "udp and $from_stack" 2>&1)"
expect_has "udp sum ok"
expect_not "bad udp cksum"
end_case
}

auto_tests() {
guest_ready || return
internet_ready usernet-udp || return
BOOT_OUT="$(run_in_internet "$0" --in-netns "$WORK")"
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
