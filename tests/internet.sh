# tests/internet.sh — 在 namespace 里搭一个小互联网，给访问外面的网络 suite 用。被 source，不直接执行
#
#   VMM 以普通进程的身份待在最左边的 namespace vmm 里，外面的主机在最右边的 far 里：
#
#     guest ─ VMM 192.0.2.2 ─ r1 192.0.2.1 | 198.51.100.1 ─ r2 198.51.100.2 | 203.0.113.1 ─ far 203.0.113.2, .3
#                                                                      MTU 1300
#
# build_internet 要在独立的 user、mount 和 network namespace 里调用，因为它要挂载 /run 和 /etc/resolv.conf。
# 默认只有 IPv4，相当于一台没有 IPv6 的 host；add_ipv6 在同样的线路上再铺一层 IPv6。

VMM_IP=192.0.2.2
R1=192.0.2.1
R2=198.51.100.2
FAR=203.0.113.2
FAR2=203.0.113.3
# 在 r1 的路由表里标成禁止或悄悄丢掉。
FORBIDDEN=198.18.0.1
BLACKHOLE=198.18.0.2
FAR_MTU=1300

# 同样的角色在 IPv6 里的地址
VMM_IP6=2001:db8:1::2
R1_6=2001:db8:1::1
R2_6=2001:db8:2::2
FAR6=2001:db8:3::2
FORBIDDEN6=2001:db8:f::1
BLACKHOLE6=2001:db8:f::2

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
        ip -n vmm route add 198.18.0.0/24 via $R1 && ip -n r1 route add prohibit $FORBIDDEN &&
        ip -n r1 route add blackhole $BLACKHOLE &&
        ip -n r1 route add 203.0.113.0/24 via $R2 && ip -n r2 route add 192.0.2.0/24 via 198.51.100.1 &&
        ip -n far route add default via 203.0.113.1 || return 1
    # 路由器默认限制每个目标每秒收到的 ICMP 错误，traceroute 会缺几行
    for ns in r1 r2 far; do
        ip netns exec $ns sysctl -qw net.ipv4.ip_forward=1 net.ipv4.icmp_ratelimit=0 || return 1
    done
    printf 'nameserver %s\n' $FAR > "$WORK/resolv.conf" &&
        mount --bind "$WORK/resolv.conf" /etc/resolv.conf
}

# nodad：这些地址不会重复，不必等重复地址检测
add_ipv6() {
    local ns
    ip -n vmm addr add $VMM_IP6/64 dev v0 nodad && ip -n r1 addr add $R1_6/64 dev v0 nodad &&
        ip -n r1 addr add 2001:db8:2::1/64 dev v1 nodad && ip -n r2 addr add $R2_6/64 dev v1 nodad &&
        ip -n r2 addr add 2001:db8:3::1/64 dev v2 nodad && ip -n far addr add $FAR6/64 dev v2 nodad &&
        ip -n vmm route add 2001:db8::/32 via $R1_6 &&
        ip -n r1 route add prohibit $FORBIDDEN6 && ip -n r1 route add blackhole $BLACKHOLE6 &&
        ip -n r1 route add 2001:db8:3::/64 via $R2_6 && ip -n r2 route add 2001:db8:1::/64 via 2001:db8:2::1 &&
        ip -n far route add default via 2001:db8:3::1 || return 1
    for ns in r1 r2 far; do
        ip netns exec $ns sysctl -qw net.ipv6.conf.all.forwarding=1 net.ipv6.icmp.ratelimit=0 || return 1
    done
}

# 只回答 far.test 的域名服务器，监听 $1，把它解析成 $2，其余参数交给 dnsmasq。dnsmasq 绑定好端口才转入后台，命令返回就说
# 明能用了。--local 让它对 AAAA 回答“没有这种记录”，否则是“拒绝”，guest 会当作整个查询失败
start_dns() {
    local listen="$1" answer="$2"; shift 2
    ip netns exec far dnsmasq --conf-file=/dev/null --no-resolv --no-hosts --user=root --group= \
        --pid-file= --bind-interfaces --listen-address="$listen" --except-interface=lo --local=/far.test/ \
        --address="/far.test/$answer" "$@"
}

HTTP_PORT=8080

# 在 far 上用 HTTP 提供目录 $1，监听 far 的地址 $2（默认 IPv4 的）。先占好端口再转入后台，返回就说明能用了
start_http() {
    ip netns exec far python3 -c "
import functools, http.server, os, socket
h = functools.partial(http.server.SimpleHTTPRequestHandler, directory='$1')
address = '${2:-$FAR}'
http.server.ThreadingHTTPServer.address_family = socket.AF_INET6 if ':' in address else socket.AF_INET
s = http.server.ThreadingHTTPServer((address, $HTTP_PORT), h)
os.fork() and os._exit(0)
s.serve_forever()" 2> /dev/null
}
