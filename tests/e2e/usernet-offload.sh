#!/usr/bin/env bash
# tests/e2e/usernet-offload.sh — --netdev user 和网卡分工：virtio-net 上校验和与分段留给对方，两个方向都走大段；关掉之后和 e1000 上，每一帧都是完整的
#
#   网络的样子见 tests/internet.sh。
#
# 用法：
#   ./tests/e2e/usernet-offload.sh       全部
#   ./tests/e2e/usernet-offload.sh -a    只跑自动用例
#   ./tests/e2e/usernet-offload.sh -m    只看人工指引
#
# 收下大段的 guest 不检查留给网卡的校验和，也不管段是不是切得开，填错了也照样收到正确的内容。所以有
# 一组用例让 Arch guest 把包转发给自己里面的另一个 namespace，中间的虚拟网卡关掉所有 offload：guest
# 内核只好按协议栈的说明切段、填校验和，再由另一端逐段检查。协议栈怎样处理重传、窗口和对端的 MSS 由
# 单元测试 usernet_offload_test 验证。
#
# 需要非特权 user namespace、dnsmasq 和 tcpdump，缺了整个 suite SKIP；没有 Arch 镜像时那一组 SKIP，
# 见 tools/build_arch_image.sh。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$(dirname "${BASH_SOURCE[0]}")/../internet.sh"

HASH_PORT=7000
BYTES_PORT=7001
BIG=$((20 << 20))
# 以太网首部加上 1500 字节的 MTU
FRAME_MAX=1514
FEATURES="tx-checksum-ip-generic tx-tcp-segmentation tx-tcp6-segmentation"
ADD_IPV6='for i in $(seq 200); do ip -6 route | grep -q ^default && ! ip -6 addr show dev eth0 | grep -q " tentative" && break; sleep 0.1; done'
# 内核丢掉的坏包和坏段
GUEST_ERRORS="awk '/^(Ip6InHdrErrors|Ip6InTruncatedPkts) / { s += \$2 } /^Tcp:/ && \$2 ~ /^[0-9]/ { s += \$14 + \$16 } END { print \"ERRORS-\" s + 0 }' /proc/net/snmp6 /proc/net/snmp"
# Arch guest 里面的 namespace
INNER=10.0.2.100
INNER6=fd6d:766d:6d00::100

# ------------------------------------------------------------------ namespace 里
upload() {
    echo "echo UP-$1; nc $1 $HASH_PORT < /tmp/up"
}

download() {
    echo "echo DOWN-$1; echo $BIG | nc $1 $BYTES_PORT | sha256sum"
}

# boot_guest 网卡型号 抓包文件 其余的 guest_shell.py 步骤...
boot_guest() {
    local nic="$1" pcap="$2"; shift 2
    ip netns exec vmm python3 "$GUEST_SHELL" --timeout 100 \
        --cmd "$ADD_IPV6; head -c $BIG /dev/urandom > /tmp/up; echo SUM-\$(sha256sum < /tmp/up)" \
        --cmd "$(upload $FAR)" --cmd "$(download $FAR)" --cmd "$(upload $FAR6)" --cmd "$(download $FAR6)" \
        "$@" --cmd "$GUEST_ERRORS" --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev "user,id=n0,pcap=$pcap" \
        --device "$nic,netdev=n0" --append ip=dhcp --initrd "$INITRD" "$VMLINUX"
}

setup() {
    build_internet && add_ipv6 || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
}

start_servers() {
    start_peer far tcp_peer.py $FAR:$HASH_PORT=hash $FAR2:$HASH_PORT=hash $FAR6:$HASH_PORT=hash \
        $FAR:$BYTES_PORT=bytes $FAR2:$BYTES_PORT=bytes $FAR6:$BYTES_PORT=bytes || echo "NETNS-SETUP-FAILED"
}

# 前一半用网卡的 offload，关掉之后和 $FAR2 再来一遍，抓包里凭地址分得开
in_netns_virtio() {
    setup && start_servers || return 1
    boot_guest virtio-net-pci "$WORK/virtio.pcap" \
        --cmd "for f in $FEATURES rx-gro-hw; do ethfeat eth0 \$f off; done" \
        --cmd "$(upload $FAR2)" --cmd "$(download $FAR2)"
}

in_netns_e1000() {
    setup && start_servers || return 1
    boot_guest e1000 "$WORK/e1000.pcap"
}

# guest 替里面的 namespace 应答 ARP 和邻居请求，再把包转发给它
in_netns_distro() {
    setup && start_dns $FAR $FAR || return 1
    mkdir "$WORK/www"
    head -c $BIG /dev/urandom > "$WORK/www/file"
    gzip -dc "$INITRD" | (cd "$WORK" && cpio -i --quiet --to-stdout ./sbin/ethfeat) > "$WORK/www/ethfeat"
    start_http "$WORK/www" $FAR && start_http "$WORK/www" $FAR6
    local url=http://$FAR:$HTTP_PORT url6="http://[$FAR6]:$HTTP_PORT" inside="ip netns exec inside"
    export DISTRO_NIC=virtio-net-pci
    ip netns exec vmm bash -c 'distro_guest "$@"' - "$WORK/disk.img" ",pcap=$WORK/n0.pcap" \
        --cmd "/usr/lib/systemd/systemd-networkd-wait-online --any -6 -o routable --timeout=60; echo ONLINE6-RC-\$?" \
        --cmd "curl -sS $url/ethfeat -o /tmp/ethfeat; chmod +x /tmp/ethfeat; nic=\$(ls /sys/class/net | grep ^en); echo DRIVER-\$(basename \$(readlink /sys/class/net/\$nic/device/driver))" \
        --cmd "ip netns add inside && ip link add outer type veth peer name inner netns inside && ip link set outer up && $inside ip link set inner up && $inside ip addr add $INNER/24 dev inner && $inside ip addr add $INNER6/64 dev inner nodad; echo INSIDE-RC-\$?" \
        --cmd "for f in $FEATURES; do /tmp/ethfeat outer \$f off; done" \
        --cmd "sysctl -qw net.ipv4.ip_forward=1 net.ipv6.conf.all.forwarding=1 net.ipv6.conf.all.proxy_ndp=1 net.ipv4.conf.\$nic.proxy_arp=1 && ip route add $INNER dev outer && ip -6 route add $INNER6 dev outer && ip -6 neigh add proxy $INNER6 dev \$nic; echo FORWARD-RC-\$?" \
        --cmd "$inside ip route add default via $GUEST_IP; $inside ip -6 route add default via \$(ip -6 -o addr show dev outer scope link | awk '{ sub(\"/.*\", \"\", \$4); print \$4 }') dev inner; echo ROUTE-RC-\$?" \
        --cmd "for u in $url '$url6'; do $inside curl -sS -g \$u/file | sha256sum; done" \
        --cmd "echo SEGMENTS-\$($inside cat /sys/class/net/inner/statistics/rx_packets)" \
        --cmd "$inside $GUEST_ERRORS" \
        --cmd "echo TOO-BIG-\$(nstat -asz IpFragFails Ip6InTooBigErrors | awk '!/^#/ { s += \$2 } END { print s + 0 }')"
}

# ------------------------------------------------------------------
# transfer_cases 地址...：每个地址上传和下载各一次，内容都对
transfer_cases() {
    local a sum
    sum="$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^SUM-\([0-9a-f]*\) .*/\1/p')"
    for a in "$@"; do
        section "echo UP-$a"
        expect_line "$BIG $sum"
        section "echo DOWN-$a"
        expect_line "$(python3 "$TESTS_DIR/tcp_peer.py" --digest $BIG)  -"
    done
    CUR_OUT="$BOOT_OUT"
    expect_line "ERRORS-0"
    expect_not ".bad_"
}

# 抓包 $1 里符合 $2 的 TCP 帧有几个
frames() {
    tcpdump -nn -r "$1" "tcp and $2" 2> /dev/null | wc -l
}

# 抓包 $1 里协议栈发出的、符合 $2 的每一段，校验和都对
expect_sums() {
    CUR_OUT="$(tcpdump -nn -vv -r "$1" "tcp and $2" 2>&1 | grep -aoE 'cksum 0x[0-9a-f]+ \([a-z]+|bad [a-z]+|truncated' | sed 's/0x[0-9a-f]*//' | sort | uniq -c)"
    expect_re "^ *[0-9]+ cksum  \(correct$"
    expect_same "kinds of lines" "$(printf '%s\n' "$CUR_OUT" | wc -l)" 1
}

LARGE="greater $((FRAME_MAX + 1))"

virtio_cases() {
local peer way pcap="$WORK/virtio.pcap"
check_case "virtio-net：上传和下载的内容都对，IPv4 和 IPv6，打开和关闭 offload"
expect_rc 0
transfer_cases $FAR $FAR6 $FAR2
end_case

check_case "打开时两个方向都有超过 MTU 的帧，IPv4 和 IPv6 都有"
for peer in $FAR $FAR6; do
    for way in src dst; do
        expect_test "want large frames with $way $peer" "$(frames "$pcap" "$way host $peer and $LARGE")" -gt 0
    done
done
end_case

check_case "关闭之后没有一帧超过 MTU"
expect_test "want frames" "$(frames "$pcap" "host $FAR2")" -gt 0
expect_test "want no large frames" "$(frames "$pcap" "host $FAR2 and $LARGE")" -eq 0
end_case
}

e1000_cases() {
local pcap="$WORK/e1000.pcap"
check_case "e1000：内容都对，没有一帧超过 MTU，协议栈自己算的校验和都对"
expect_rc 0
transfer_cases $FAR $FAR6
expect_test "want no large frames" "$(frames "$pcap" "$LARGE")" -eq 0
expect_sums "$pcap" "(src host $FAR or src host $FAR6)"
end_case
}

distro_cases() {
local sum segments
check_case "Arch guest 把大段转发出去：内核切得开，另一端逐段检查，没有一段的校验和是错的"
expect_rc 0
expect_line "DRIVER-virtio_net"
expect_line "FORWARD-RC-0"
expect_line "tx-checksum-ip-generic: off"
expect_line "tx-tcp-segmentation: off"
expect_line "tx-tcp6-segmentation: off"
sum="$(sha256sum < "$WORK/www/file" | cut -d' ' -f1)"
expect_same "copies" "$(printf '%s\n' "$BOOT_OUT" | grep -ac "^$sum  -")" 2
expect_line "ERRORS-0"
expect_line "TOO-BIG-0"
# 确实在这里切开了：到达的段不比文件除以 MTU 少，协议栈发出的帧却大
segments="$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^SEGMENTS-//p')"
expect_test "want single segments, got $segments" "${segments:-0}" -ge $((2 * BIG / 1500))
for peer in $INNER $INNER6; do
    expect_test "want large frames to $peer" "$(frames "$WORK/n0.pcap" "dst host $peer and $LARGE")" -gt 0
done
end_case
}

# 三个 guest 同时跑
auto_tests() {
guest_ready || return
internet_ready usernet-offload || return
command -v tcpdump > /dev/null || {
    skip_case "usernet-offload" "tcpdump is not installed"
    return
}
local distro="" e1000 missing
missing="$(distro_missing)"
if [ -z "$missing" ]; then
    mkdir "$WORK/distro"
    cp --sparse=always "$IMG/disk.img" "$WORK/distro/disk.img"
    run_in_internet "$0" --in-netns "$WORK/distro" distro > "$WORK/distro.out" &
    distro=$!
fi
mkdir "$WORK/e1000"
run_in_internet "$0" --in-netns "$WORK/e1000" e1000 > "$WORK/e1000.out" &
e1000=$!
BOOT_OUT="$(run_in_internet "$0" --in-netns "$WORK" virtio)"
BOOT_RC=$?

head1 "virtio-net"
virtio_cases

head1 "e1000"
wait "$e1000"
BOOT_RC=$?
BOOT_OUT="$(cat "$WORK/e1000.out")"
WORK="$WORK/e1000" e1000_cases

head1 "转发"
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
guide "比较各种网络后端的吞吐、CPU 开销和 exit 次数" \
"python3 $TESTS_DIR/net_compare.py --help" \
"每个后端各启动一个 guest，用 iperf3 跑上传和下载。机器上不能有别的负载，否则数字没有意义"
}

case "${1:-}" in
--in-netns) WORK="$2"; "in_netns_$3"; exit ;;
esac
# 发行版的盘有几 GiB，不放 /tmp：那里常常是内存文件系统
mkdir -p "$ROOT/build"
WORK="$(mktemp -d "$ROOT/build/usernet-offload.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
suite_main "$@"
