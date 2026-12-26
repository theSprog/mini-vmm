#!/usr/bin/env bash
# tests/e2e/usernet-ipv6.sh — --netdev user 的 IPv6：guest 自动得到地址和路由，经 host 的 socket 完成 ping、UDP、DNS 和 TCP；host 失去 IPv6 时立刻报错，程序退回 IPv4
#
#   网络的样子见 tests/internet.sh，那里的每条线上都再铺一层 IPv6。
#
# 用法：
#   ./tests/e2e/usernet-ipv6.sh       全部
#   ./tests/e2e/usernet-ipv6.sh -a    只跑自动用例
#   ./tests/e2e/usernet-ipv6.sh -m    只看人工指引
#
# 判据来自协议栈之外：地址、路由和重复地址检测的结论由没改过的 guest 内核给出；回答和内容来自另一个
# namespace 里的程序；ICMPv6 错误由那里的路由器发出；连不上时 guest 看到的错误，和在 VMM 所在的
# namespace 里直接运行同一个 BusyBox 得到的比较。扩展首部链、重叠的分片、邻居发现消息的各种畸形由单元
# 测试 usernet_ipv6_test、usernet_ndp_test 和 fuzz target usernet_fuzz 验证。
#
# 需要非特权 user namespace 和 dnsmasq，缺了整个 suite SKIP；没有 Arch 镜像时那一组 SKIP，见
# tools/build_arch_image.sh。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$(dirname "${BASH_SOURCE[0]}")/../internet.sh"

ECHO_PORT=7000
WHO_PORT=7001
HASH_PORT=7002
BYTES_PORT=7003
LOCAL_PORT=7004
SMALL=100000
BIG=$((20 << 20))
PREFIX=fd6d:766d:6d00
MAC=52:54:00:ab:cd:ef
# 由 MAC 推出的接口标识：第一个字节的 0x02 位取反，中间插入 ff:fe
GUEST_IP6=$PREFIX:0:5054:ff:feab:cdef
GATEWAY_LL=fe80::2
# 前几个自己会失败，最后一个什么回应也没有，只能限定等多久
CONNECT_ALL="for peer in $FAR6 $NOBODY6 $FORBIDDEN6 $NO_ROUTE6; do nc -vv -w 30 \$peer 9; done; nc -vv -w 2 $BLACKHOLE6 9"
# 等默认路由出现、每个地址的重复地址检测结束。上限只兜它们永远不来的情况
WAIT_ADDRESS="for i in \$(seq 200); do ip -6 route | grep -q ^default && ! ip -6 addr show dev eth0 | grep -q ' tentative' && break; sleep 0.1; done"
# 内核丢掉的坏包：首部错误、重组失败、各层的校验和错误
GUEST_ERRORS="awk '/^(Ip6InHdrErrors|Ip6InTruncatedPkts|Ip6ReasmFails|Icmp6InCsumErrors|Udp6InCsumErrors) / { s += \$2 } /^Tcp:/ && \$2 ~ /^[0-9]/ { s += \$14 + \$16 } END { print \"ERRORS-\" s + 0 }' /proc/net/snmp6 /proc/net/snmp"
# host 的 IPv6 断了：地址没有了，经过它们的路由也跟着消失
DROP_IPV6="ip -6 addr flush dev v0 scope global; ip -6 route flush 2001:db8::/32; ip -6 route"
# host 关掉了整个 IPv6，连 ::1 也没有。内核对此报的是另一个错误：没有能当源地址的地址
DISABLE_IPV6="sysctl -qw net.ipv6.conf.all.disable_ipv6=1; ip -6 addr"

# ------------------------------------------------------------------ namespace 里
boot_guest() {
    ip netns exec vmm python3 "$GUEST_SHELL" --timeout 100 \
        --cmd "$WAIT_ADDRESS; ip -6 addr show dev eth0; ip -6 route; echo MTU-\$(cat /proc/sys/net/ipv6/conf/eth0/mtu)" \
        --cmd "ip addr add $GATEWAY6/64 dev eth0; $WAIT_ADDRESS; ip -6 addr show dev eth0 | grep '$GATEWAY6/'; ip addr del $GATEWAY6/64 dev eth0" \
        --cmd "for a in $GATEWAY6 $GATEWAY_LL%eth0 $FAR6; do ping -c 2 -W 5 \$a; done" \
        --cmd "traceroute6 -n -q 1 -w 5 -m 8 $FAR6" \
        --cmd "udpping $FAR6 $ECHO_PORT 100; udpping $GATEWAY6 $LOCAL_PORT 200; udpping -t $FAR6 $WHO_PORT 1" \
        --cmd "for a in $FAR6 $NOBODY6 $FORBIDDEN6 $NO_ROUTE6; do udpping \$a 9 10; done" \
        --cmd "udpping -d $FAR6 $ECHO_PORT 1252; udpping -d $FAR6 $ECHO_PORT 1253; udpping -d $FAR6 $ECHO_PORT 1254" \
        --cmd "udpping $FAR6 $ECHO_PORT 1255; udpping $FAR6 $ECHO_PORT 9000; udpping $GATEWAY6 $LOCAL_PORT 65507" \
        --cmd "for a in $FAR6 $GATEWAY6; do ping -c 1 -W 5 -s 5000 \$a && echo PING-5000-ok; done" \
        --cmd "echo nameserver $DNS6 > /etc/resolv.conf; ping -c 1 -W 5 six.test; echo nameserver $DNS > /etc/resolv.conf; ping -c 1 -W 5 six.test" \
        --cmd "head -c $BIG /dev/urandom > /tmp/up; sha256sum < /tmp/up; nc $FAR6 $HASH_PORT < /tmp/up; nc $GATEWAY6 $LOCAL_PORT < /tmp/up" \
        --cmd "echo $BIG | nc $FAR6 $BYTES_PORT | sha256sum" \
        --cmd "$CONNECT_ALL" \
        --cmd "nc -vv $DNS6 80 < /dev/null" \
        --cmd "$GUEST_ERRORS" \
        --host "$DROP_IPV6" \
        --cmd "echo WITHOUT-IPV6; udpping $FAR6 $ECHO_PORT 300; nc -vv -w 30 $FAR6 $BYTES_PORT; ping -c 1 -W 5 $FAR6" \
        --cmd "echo STILL-IPV4; echo $SMALL | nc $FAR $BYTES_PORT | sha256sum; udpping $GATEWAY6 $LOCAL_PORT 300" \
        --host "$DISABLE_IPV6" \
        --cmd "echo DISABLED-IPV6; udpping $FAR6 $ECHO_PORT 400; nc -vv -w 30 $FAR6 $BYTES_PORT; echo $SMALL | nc $FAR $BYTES_PORT | sha256sum" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev "user,id=n0,pcap=$WORK/n0.pcap" \
        --device "virtio-net-pci,netdev=n0,mac=$MAC" --append ip=dhcp --initrd "$INITRD" "$VMLINUX"
}

# six.test 只有 IPv6 地址。host 自己的域名服务器只有 IPv6 地址，guest 用哪一种 IP 去问都要得到回答
in_netns_busybox() {
    build_internet && add_ipv6 && echo "nameserver $FAR6" > "$WORK/resolv.conf" &&
        ip netns exec vmm sysctl -qw net.ipv4.ping_group_range='0 0' &&
        start_dns $FAR6 $FAR --local=/six.test/ --address=/six.test/$FAR6 &&
        start_peer vmm udp_peer.py ::1:$LOCAL_PORT && start_peer vmm tcp_peer.py ::1:$LOCAL_PORT=hash &&
        start_peer far udp_peer.py $FAR6:$ECHO_PORT $FAR6:$WHO_PORT=who &&
        start_peer far tcp_peer.py $FAR6:$HASH_PORT=hash $FAR6:$BYTES_PORT=bytes $FAR:$BYTES_PORT=bytes || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    ip netns exec vmm busybox sh -c "$CONNECT_ALL" < /dev/null > "$WORK/direct" 2>&1 &
    boot_guest
}

# six.test 只有 IPv6 地址；both.test 两种都有，IPv6 的排在前面
in_netns_distro() {
    build_internet && add_ipv6 && start_dns $FAR $FAR --local=/six.test/ --address=/six.test/$FAR6 || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    mkdir "$WORK/www" && ln -s "$IMG/repo" "$WORK/www/repo"
    head -c $BIG /dev/urandom > "$WORK/www/file"
    start_http "$WORK/www" $FAR && start_http "$WORK/www" $FAR6
    local curl_both="curl -sS --resolve 'both.test:$HTTP_PORT:[$FAR6],$FAR' -o /tmp/file -w 'FROM-%{remote_ip}\\n' http://both.test:$HTTP_PORT/file; sha256sum < /tmp/file"
    # routable：默认只等到有链路本地的地址，那时全局地址还在做重复地址检测
    ip netns exec vmm bash -c 'distro_guest "$@"' - "$WORK/disk.img" ",pcap=$WORK/n0.pcap" \
        --cmd "/usr/lib/systemd/systemd-networkd-wait-online --any -6 -o routable --timeout=60; echo ONLINE6-RC-\$?" \
        --cmd "networkctl --no-pager status \$(ls /sys/class/net | grep ^en)" \
        --cmd "$curl_both" \
        --cmd "${LOCAL_REPO/far.test/six.test}; pacman --config /tmp/local.conf -Syu --noconfirm tree; echo PACMAN-RC-\$?; tree --version" \
        --host "$DROP_IPV6" \
        --cmd "curl -sS -6 http://six.test:$HTTP_PORT/file; echo ONLY6-RC-\$?" \
        --cmd "$curl_both"
}

# ------------------------------------------------------------------
address_cases() {
check_case "guest 不经 DHCP 得到地址、默认路由和 MTU，重复地址检测通过"
expect_rc 0
expect_re "inet6 $GUEST_IP6/64 scope global dynamic"
expect_not "inet6 $GUEST_IP6/64 .*(tentative|dadfailed)"
expect_re "^default via $GATEWAY_LL dev eth0 "
expect_line "MTU-1500"
end_case

check_case "guest 想用网关的地址：协议栈说已经有人在用，guest 内核放弃它"
section "ip addr add $GATEWAY6"
expect_re "inet6 $GATEWAY6/64 .*dadfailed"
end_case
}

datagram_cases() {
check_case "ping 网关的两种地址和外面的主机"
section "for a in $GATEWAY6"
expect_same "summaries" "$(printf '%s\n' "$CUR_OUT" | grep -c ' 0% packet loss')" 3
end_case

check_case "traceroute6：每一跳都是真正的路由器"
section "traceroute6 -n"
expect_same "hops" "$(printf '%s\n' "$CUR_OUT" | awk '$1 ~ /^[0-9]+$/ { printf "%s ", $2 }')" "$GATEWAY6 $R1_6 $R2_6 $FAR6 "
end_case

check_case "UDP 往返；$GATEWAY6 上的服务就是 host 自己 ::1 上的服务；外面看到的是 host 的地址"
expect_line "UDP 100 ok"
expect_line "UDP 200 ok"
expect_re "^UDP 1 reply \[$VMM_IP6\]:[0-9]+[[:space:]]*$"
end_case

check_case "外面报告的不可达到了 guest 的 socket，类型和发出者都是原来的"
section "for a in $FAR6"
expect_same "errors" "$(printf '%s\n' "$CUR_OUT" | sed -n 's/^UDP 10 error \(.*\) mtu.*/\1/p')" \
"ECONNREFUSED icmp 1/4 from $FAR6
EHOSTUNREACH icmp 1/3 from $R2_6
EACCES icmp 1/1 from $R1_6
ENETUNREACH icmp 1/0 from $GATEWAY6"
end_case

check_case "路上的 MTU 太小：guest 得知这条路的 MTU，下一次自己拒绝，或者自己切开"
expect_line "UDP 1252 ok"
expect_line "UDP 1253 error EMSGSIZE icmp 2/0 from $R2_6 mtu $FAR_MTU"
expect_line "UDP 1254 error EMSGSIZE local mtu $FAR_MTU"
expect_line "UDP 1255 ok"
expect_line "UDP 9000 ok"
expect_line "UDP 65507 ok"
expect_same "large pings" "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep -cx PING-5000-ok)" 2
expect_not "frag.bad"
expect_not "frag.timeout"
end_case

check_case "guest 经 IPv6 和经 IPv4 问域名，都由 host 的域名服务器回答"
expect_same "answers" "$(printf '%s\n' "$BOOT_OUT" | grep -c "^PING six\.test ($FAR6)")" 2
end_case
}

tcp_cases() {
check_case "TCP 上传：外面和 host 自己收到的内容都和 guest 发出的一致，读完之后的回答也到了"
section "head -c $BIG"
local sum
sum="$(printf '%s\n' "$CUR_OUT" | sed -n 's/^\([0-9a-f]\{64\}\)  -$/\1/p')"
expect_same "answers of both servers" "$(printf '%s\n' "$CUR_OUT" | grep "^$BIG ")" \
"$BIG $sum
$BIG $sum"
end_case

check_case "TCP 下载：guest 收到的内容和外面发出的一致"
section "echo $BIG"
expect_line "$(python3 "$TESTS_DIR/tcp_peer.py" --digest $BIG)  -"
end_case

check_case "连不上时 guest 看到的错误和 VMM 所在的主机直接连接时一样：拒绝、不可达、禁止、没有路由、没有回应"
section "for peer in"
expect_same "errors" "$(printf '%s\n' "$CUR_OUT" | grep '^nc: ')" "$(grep '^nc: ' "$WORK/direct")"
expect_has "Connection refused"
expect_has "timed out"
end_case

check_case "$DNS6 只有 DNS 一个服务，别的端口都拒绝"
section "nc -vv $DNS6"
expect_has "Connection refused"
end_case
}

without_ipv6_cases() {
check_case "host 的 IPv6 断了：guest 立刻得知没有路由，IPv4 和网关上的服务照样可用"
section "echo WITHOUT-IPV6"
expect_line "UDP 300 error ENETUNREACH icmp 1/0 from $GATEWAY6 mtu $FAR_MTU"
expect_re "^nc: .*: Network (is )?unreachable"
expect_has "100% packet loss"
section "echo STILL-IPV4"
expect_line "$(python3 "$TESTS_DIR/tcp_peer.py" --digest $SMALL)  -"
expect_line "UDP 300 ok"
end_case

check_case "host 关掉了整个 IPv6：guest 得到的错误一样，IPv4 照样可用"
section "echo DISABLED-IPV6"
expect_line "UDP 400 error ENETUNREACH icmp 1/0 from $GATEWAY6 mtu $FAR_MTU"
expect_re "^nc: .*: Network (is )?unreachable"
expect_line "$(python3 "$TESTS_DIR/tcp_peer.py" --digest $SMALL)  -"
end_case
}

wire_cases() {
check_case "guest 没有丢掉任何坏包，协议栈也没有收到坏包"
expect_line "ERRORS-0"
expect_not ".bad_"
end_case

command -v tcpdump > /dev/null || {
    skip_case "pcap" "tcpdump is not installed"
    return
}
check_case "tcpdump 读得懂协议栈发出的每一帧，校验和都对"
CUR_OUT="$(tcpdump -nn -vv -r "$WORK/n0.pcap" "ip6 and not ether src $MAC" 2>&1)"
CUR_RC=$?
expect_rc 0
expect_re "$FAR6\.$ECHO_PORT > $GUEST_IP6\.[0-9]+: \[udp sum ok\]"
expect_re "\[icmp6 sum ok\] ICMP6, router advertisement"
expect_re "\[icmp6 sum ok\] ICMP6, neighbor advertisement"
expect_not "bad icmp6 cksum"
expect_not "truncated"
# TCP 的校验和留给了网卡；ICMPv6 错误里引用的是 guest 的原包，它的校验和也一样
CUR_OUT="$(tcpdump -nn -vv -r "$WORK/n0.pcap" "ip6 and udp and not ether src $MAC" 2>&1)"
expect_not "bad udp cksum"
end_case
}

distro_cases() {
local sum
sum="$(sha256sum < "$WORK/www/file" | cut -d' ' -f1)  -"

check_case "Arch Linux 的默认配置得到 IPv6 地址、网关和域名服务器"
expect_rc 0
expect_line "ONLINE6-RC-0"
expect_re "^ +$PREFIX:0:[0-9a-f:]+[[:space:]]*$"
expect_re "^ +$GATEWAY_LL[[:space:]]*$"
expect_re "^ +$DNS6[[:space:]]*$"
end_case

check_case "Arch Linux 的 pacman 从只有 IPv6 地址的仓库装包，校验签名"
expect_has "PACMAN-RC-0"
expect_re "^tree v"
end_case

check_case "curl 先试 IPv6；host 的 IPv6 断了之后退回 IPv4，内容仍然完整"
expect_line "ONLY6-RC-7"
expect_same "servers" "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^FROM-//p')" \
"$FAR6
$FAR"
expect_same "copies" "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep -cxF "$sum")" 2
end_case
}

# 两个 guest 同时跑
auto_tests() {
guest_ready || return
internet_ready usernet-ipv6 || return
local distro="" missing
missing="$(distro_missing)"
if [ -z "$missing" ]; then
    mkdir "$WORK/distro"
    cp --sparse=always "$IMG/disk.img" "$WORK/distro/disk.img"
    run_in_internet "$0" --in-netns "$WORK/distro" distro > "$WORK/distro.out" &
    distro=$!
fi
BOOT_OUT="$(run_in_internet "$0" --in-netns "$WORK" busybox)"
BOOT_RC=$?

head1 "自动配置"
address_cases
head1 "ping、UDP 和 DNS"
datagram_cases
head1 "TCP"
tcp_cases
head1 "host 没有 IPv6"
without_ipv6_cases
head1 "线上的样子"
wire_cases

head1 "发行版"
if [ -z "$distro" ]; then
    skip_case "Arch guest 用例" "$IMG/$missing missing: run tools/build_arch_image.sh (needs network) or set ARCH_IMAGE=/path"
    return
fi
wait "$distro"
BOOT_RC=$?
BOOT_OUT="$(cat "$WORK/distro.out")"
WORK="$WORK/distro" distro_cases
}

manual_guide() {
guide "从 guest 经 IPv6 访问真正的互联网（host 自己要有 IPv6）" \
"$VMM --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd $INITRD $VMLINUX" \
"guest 里 ip -6 addr 看到 $PREFIX 开头的地址，echo nameserver $DNS6 > /etc/resolv.conf 之后
ping6 和 traceroute6 -n 任何有 IPv6 地址的名字，结果和在 host 上做的一样，只是多出第一跳"
}

case "${1:-}" in
--in-netns) WORK="$2"; "in_netns_$3"; exit ;;
esac
# 发行版的盘有几 GiB，不放 /tmp：那里常常是内存文件系统
mkdir -p "$ROOT/build"
WORK="$(mktemp -d "$ROOT/build/usernet-ipv6.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
suite_main "$@"
