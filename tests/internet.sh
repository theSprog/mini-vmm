# tests/internet.sh — 在 namespace 里搭一个小互联网，给访问外面的网络 suite 用。被 source，不直接执行
#
#   VMM 以普通进程的身份待在最左边的 namespace vmm 里，外面的主机在最右边的 far 里：
#
#     guest ─ VMM 192.0.2.2 ─ r1 192.0.2.1 | 198.51.100.1 ─ r2 198.51.100.2 | 203.0.113.1 ─ far 203.0.113.2, .3
#                                                                      MTU 1300
#
# 用法：suite 先用 internet_ready 检查条件，再用 run_in_internet 把自己重新执行一次；那一次在新的
# namespace 里，先调用 build_internet。这时只有 IPv4，相当于一台没有 IPv6 的 host；add_ipv6 在同样的
# 线路上再铺一层 IPv6。

GUEST_IP=10.0.2.15
GATEWAY=10.0.2.2
DNS=10.0.2.3
VMM_IP=192.0.2.2
R1=192.0.2.1
R2=198.51.100.2
FAR=203.0.113.2
FAR2=203.0.113.3
NOBODY=203.0.113.99
# 在 r1 的路由表里：标成禁止的，悄悄丢掉的。最后一个在 VMM 所在的 namespace 里就没有路由
FORBIDDEN=198.18.0.1
BLACKHOLE=198.18.0.2
NO_ROUTE=100.64.0.1
FAR_MTU=1300

# 同样的角色在 IPv6 里的地址
GATEWAY6=fd6d:766d:6d00::2
DNS6=fd6d:766d:6d00::3
VMM_IP6=2001:db8:1::2
R1_6=2001:db8:1::1
R2_6=2001:db8:2::2
FAR6=2001:db8:3::2
NOBODY6=2001:db8:3::99
FORBIDDEN6=2001:db8:f::1
BLACKHOLE6=2001:db8:f::2
NO_ROUTE6=2001:db9::1

# 不满足条件时记一个 SKIP，用例名是 $1
internet_ready() {
    command -v dnsmasq > /dev/null || {
        skip_case "$1" "dnsmasq is not installed"
        return 1
    }
    unshare -Urnmpf --mount-proc --kill-child true 2>/dev/null || {
        skip_case "$1" "unprivileged user namespaces are disabled (sysctl kernel.unprivileged_userns_clone / user.max_user_namespaces)"
        return 1
    }
}

# 自己的 pid namespace：里面的服务随第一个进程一起结束
run_in_internet() {
    unshare -Urnmpf --mount-proc --kill-child bash "$@" 2>&1 < /dev/null
}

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

# 在 namespace $1 里起 tests/$2（一个绑定好端口就打印 ready 的服务），端口都能用了才返回
start_peer() {
    local ns="$1" prog="$2" fifo="$WORK/peer.$1.$2" line; shift 2
    mkfifo "$fifo"
    ip netns exec "$ns" python3 "$TESTS_DIR/$prog" "$@" > "$fifo" &
    read -r line < "$fifo" && [ "$line" = ready ]
}

# 只回答 far.test 的域名服务器，监听 $1，把它解析成 $2，其余参数交给 dnsmasq。dnsmasq 绑定好端口才转入后台，命令返回就说
# 明能用了。--local 让它对 AAAA 回答“没有这种记录”，否则是“拒绝”，guest 会当作整个查询失败
start_dns() {
    local listen="$1" answer="$2"; shift 2
    ip netns exec far dnsmasq --conf-file=/dev/null --no-resolv --no-hosts --user=root --group= \
        --pid-file= --bind-interfaces --listen-address="$listen" --except-interface=lo --local=/far.test/ \
        --address="/far.test/$answer" "$@"
}

# 从 $1 所在的那条命令（guest 或 host 的）到下一条命令，成为当前用例的输出。$1 出现在命令的开头：太长
# 的命令会被终端折成几行。guest 命令的那一行以提示符开头，或者跟在 host 命令的结果后面
section() {
    CUR_OUT="$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | awk -v s="$1" '
        /^\[guest / || /^\[host\] \$ / || after_host { on = index($0, s) > 0 }
        { after_host = /^\[host\] rc=/ }
        on')"
}

# ------------------------------------------------------------------ 发行版 guest
IMG="${ARCH_IMAGE:-$ROOT/arch-image}"
HTTP_PORT=8080
# guest 里执行：让 pacman 只用 far 上的仓库，签名照样校验
LOCAL_REPO="printf '[options]\\nArchitecture = auto\\nSigLevel = Required DatabaseOptional\\n[mvmm]\\nServer = http://far.test:$HTTP_PORT/repo\\n' > /tmp/local.conf"

# 打印缺了镜像里的哪个文件，不缺时什么也不打印
distro_missing() {
    local f
    for f in disk.img vmlinuz-linux initramfs-linux.img repo/mvmm.db; do
        [ -f "$IMG/$f" ] || { echo "$f"; return; }
    done
}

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

# 启动 Arch：distro_guest 盘 网络后端的其余属性（空，或者以逗号开头） guest_shell.py 的步骤...
# 网卡的型号由环境变量 DISTRO_NIC 决定，默认是 e1000
distro_guest() {
    local disk="$1" props="$2" append
    shift 2
    append="root=UUID=$(blkid -p -o value -s UUID "$disk") rw"
    python3 "$GUEST_SHELL" --timeout 200 --login root \
        --cmd "/usr/lib/systemd/systemd-networkd-wait-online --any -4 --timeout=60; echo ONLINE-RC-\$?" \
        "$@" --stop "exec systemctl poweroff" -- \
        "$VMM" --mode linux --smp 2 --mem 1G --device ahci,drive=d0 --drive "id=d0,file=$disk" \
        --netdev "user,id=n0$props" --device "${DISTRO_NIC:-e1000},netdev=n0" --initrd "$IMG/initramfs-linux.img" \
        --append "$append" "$IMG/vmlinuz-linux"
}
# ip netns exec 和 timeout 只能启动程序，用 bash -c 'distro_guest "$@"' 调用上面的函数
export -f distro_guest
export VMM GUEST_SHELL IMG
