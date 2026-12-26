#!/usr/bin/env bash
# tests/e2e/usernet-tcp.sh — --netdev user 的 guest 经 host 的 socket 建立 TCP 连接：内容、半关闭、断开、连不上的各种原因、流量控制、并发，以及发行版自己的 curl 和 pacman
#
#   网络的样子见 tests/internet.sh。
#
# 用法：
#   ./tests/e2e/usernet-tcp.sh       全部
#   ./tests/e2e/usernet-tcp.sh -a    只跑自动用例
#   ./tests/e2e/usernet-tcp.sh -m    只看人工指引
#
# 判据来自协议栈之外：内容由另一个 namespace 里的 tests/tcp_peer.py 计算 sha256；连不上时 guest 看到
# 的错误，和在 VMM 所在的 namespace 里直接运行同一个 BusyBox 得到的比较；两端的计数来自各自的内核。
# 每个状态转移、序号回绕和窗口的边界由单元测试 usernet_tcp_test 验证。
#
# 需要非特权 user namespace 和 dnsmasq，缺了整个 suite SKIP；没有 Arch 镜像时那一组 SKIP，见
# tools/build_arch_image.sh。设置 USERNET_TCP_ONLINE=1 时发行版那一组再从真正的互联网装 git 并克隆
# 一个仓库；结果取决于外网，所以平时不跑也不计 SKIP。host 的环境变量里有代理时 guest 也用它。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$(dirname "${BASH_SOURCE[0]}")/../internet.sh"

IMG="${ARCH_IMAGE:-$ROOT/arch-image}"
HASH_PORT=7000
LATE_PORT=7001
BYTES_PORT=7002
RESET_PORT=7003
LOCAL_PORT=7004
HTTP_PORT=8080
SMALL=100000
BIG=$((20 << 20))
# 一端不读时另一端要被堵住：两台内核的缓冲各自最多几 MiB，这么多肯定装不下
STALLED=$((64 << 20))
STALL_MAX=$((24 << 20))
CONNECTIONS=40
# 逐个连接，打印每一次的错误。前几个自己会失败，最后一个什么回应也没有，只能限定等多久
CONNECT_ALL="for a in $FAR $NOBODY $FORBIDDEN $NO_ROUTE; do nc -vv -w 30 \$a 9; done; nc -vv -w 2 $BLACKHOLE 9"

# 内核丢掉的坏包和坏段
GUEST_ERRORS='awk "/^(Ip|Tcp):/ { if (!(\$1 in h)) { h[\$1] = \$0 } else { split(h[\$1], n); for (i = 2; i <= NF; i++) if (n[i] ~ /^(InHdrErrors|InTruncatedPkts|InErrs|InCsumErrors)\$/) s += \$i } } END { print \"ERRORS-\" s + 0 }" /proc/net/snmp'

# ------------------------------------------------------------------ namespace 里
# 等一个网卡的计数不再变：$1 是取值的命令
settled() {
    echo "a=0; b=1; while [ \$a != \$b ]; do a=\$b; sleep 0.5; b=\$($1); done"
}

count_sockets='echo SOCKETS-$(ls -l /proc/$VMM_PID/fd | grep -c socket)'

boot_guest() {
    local rx='cat /sys/class/net/eth0/statistics/rx_bytes' far_tx='ip netns exec far cat /sys/class/net/v2/statistics/tx_bytes'
    ip netns exec vmm python3 "$GUEST_SHELL" --timeout 100 \
        --cmd "ping -c 1 -W 5 $GATEWAY" --host "$count_sockets" \
        --cmd "head -c $BIG /dev/urandom > /tmp/up; sha256sum < /tmp/up; nc $FAR $HASH_PORT < /tmp/up; nc $GATEWAY $LOCAL_PORT < /tmp/up" \
        --cmd "echo $BIG | nc $FAR $BYTES_PORT | sha256sum" \
        --cmd "nc $FAR $HASH_PORT < /dev/null" \
        --cmd "echo now | nc -vv $FAR $RESET_PORT; echo $BIG | nc $FAR $BYTES_PORT | head -c 1000 | wc -c" \
        --cmd "mkfifo /tmp/go; { echo $STALLED | nc $FAR $BYTES_PORT | { read x < /tmp/go; sha256sum; } > /tmp/sum; } & $(settled "$rx"); echo GUEST-GOT-\$b" \
        --host "$(settled "$far_tx"); echo FAR-SENT-\$b" \
        --cmd "echo > /tmp/go; wait; cat /tmp/sum" \
        --cmd "{ head -c $STALLED /dev/zero | nc $FAR $LATE_PORT > /tmp/late; } & $(settled "${rx/rx_/tx_}"); echo GUEST-SENT-\$b" \
        --host "echo > '$WORK/gate'" \
        --cmd "wait; cat /tmp/late; rm -f /tmp/up" \
        --cmd "i=0; while [ \$i -lt $CONNECTIONS ]; do n=\$(($SMALL + i * 50021)); { echo \$n | nc $FAR $BYTES_PORT | sha256sum | sed \"s/^/MANY-\$n /\"; } & i=\$((i + 1)); done; wait" \
        --cmd "ping -c 1 -W 5 $GATEWAY; $GUEST_ERRORS" --host "$count_sockets; cp '$WORK/peer.log' '$WORK/peer.running'" \
        --cmd "$CONNECT_ALL" \
        --cmd "nc -vv $DNS 80 < /dev/null" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev "user,id=n0,pcap=$WORK/n0.pcap" \
        --device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd "$INITRD" "$VMLINUX"
}

in_netns_busybox() {
    mkfifo "$WORK/gate"
    build_internet && start_peer vmm tcp_peer.py 127.0.0.1:$LOCAL_PORT=hash &&
        start_peer far tcp_peer.py $HASH_PORT=hash $LATE_PORT=late $BYTES_PORT=bytes $RESET_PORT=reset \
            --gate "$WORK/gate" --log "$WORK/peer.log" || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    ip netns exec vmm busybox sh -c "$CONNECT_ALL" < /dev/null > "$WORK/direct" 2>&1 &
    boot_guest
}

DISTRO_LOCAL="printf '[options]\\nArchitecture = auto\\nSigLevel = Required DatabaseOptional\\n[mvmm]\\nServer = http://far.test:$HTTP_PORT/repo\\n' > /tmp/local.conf"

distro_guest() {
    local disk="$1" append
    shift
    append="root=UUID=$(blkid -p -o value -s UUID "$disk") rw"
    python3 "$GUEST_SHELL" --timeout 200 --login root \
        --cmd "/usr/lib/systemd/systemd-networkd-wait-online --any -4 --timeout=60; echo ONLINE-RC-\$?" \
        "$@" --stop "exec systemctl poweroff" -- \
        "$VMM" --mode linux --smp 2 --mem 1G --device ahci,drive=d0 --drive "id=d0,file=$disk" \
        --netdev user,id=n0 --device e1000,netdev=n0 --initrd "$IMG/initramfs-linux.img" \
        --append "$append" "$IMG/vmlinuz-linux"
}

in_netns_distro() {
    build_internet && start_dns $FAR $FAR || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    mkdir "$WORK/www" && ln -s "$IMG/repo" "$WORK/www/repo"
    head -c $BIG /dev/urandom > "$WORK/www/file"
    # 先占好端口再启动，guest 开机要好几秒，但是那不是保证
    ip netns exec far python3 -c "
import functools, http.server, os
h = functools.partial(http.server.SimpleHTTPRequestHandler, directory='$WORK/www')
s = http.server.ThreadingHTTPServer(('$FAR', $HTTP_PORT), h)
os.fork() and os._exit(0)
s.serve_forever()" 2> /dev/null
    export -f distro_guest
    export VMM GUEST_SHELL IMG
    ip netns exec vmm bash -c 'distro_guest "$@"' - "$WORK/disk.img" \
        --cmd "curl -sS --parallel --parallel-max 8 $(for i in 1 2 3 4 5 6 7 8; do printf 'http://far.test:%s/file -o /tmp/f%s ' $HTTP_PORT $i; done); echo CURL-RC-\$?" \
        --cmd "sha256sum /tmp/f?" \
        --cmd "curl -sS http://far.test:9/; echo REFUSED-RC-\$?" \
        --cmd "$DISTRO_LOCAL; pacman --config /tmp/local.conf -Syu --noconfirm tree; echo PACMAN-RC-\$?; tree --version"
}

# ------------------------------------------------------------------
digest() {
    python3 "$TESTS_DIR/tcp_peer.py" --digest "$@"
}

content_cases() {
check_case "上传：外面收到的内容和 guest 发出的一致，读完之后的回答也到了（半关闭）；经 $GATEWAY 是 host 自己"
section "head -c $BIG"
local sum
sum="$(printf '%s\n' "$CUR_OUT" | sed -n 's/^\([0-9a-f]\{64\}\)  -$/\1/p')"
expect_same "answers of both servers" "$(printf '%s\n' "$CUR_OUT" | grep "^$BIG ")" \
"$BIG $sum
$BIG $sum"
end_case

check_case "下载：guest 收到的内容和外面发出的一致"
expect_line "$(digest $BIG)  -"
end_case

check_case "一个字节也不发就关闭，外面读到头"
expect_line "0 $(sha256sum < /dev/null | cut -d' ' -f1)"
end_case

check_case "外面用 RST 断开，guest 得知；guest 中途不要了，外面也得知"
expect_line "nc: net read: Connection reset by peer"
expect_line "1000"
# VMM 退出时也会断开剩下的连接，所以看的是 guest 还在运行时的日志
CUR_OUT="$(cat "$WORK/peer.running")"
expect_line "bytes reset"
end_case
}

connect_cases() {
check_case "连不上时 guest 看到的错误和 VMM 所在的主机直接连接时一样：拒绝、不可达、禁止、没有路由、没有回应"
section "for a in $FAR"
expect_same "errors" "$(printf '%s\n' "$CUR_OUT" | grep '^nc: ')" "$(grep '^nc: ' "$WORK/direct")"
expect_re "^nc: $FAR .*: Connection refused"
expect_re "^nc: $BLACKHOLE .*timed out"
end_case

check_case "$DNS 只有 DNS 一个服务，别的端口都拒绝"
expect_re "^nc: $DNS .*: Connection refused"
end_case

command -v tcpdump > /dev/null || {
    skip_case "pcap" "tcpdump is not installed"
    return
}
check_case "外面没有回应时，协议栈没有替它答应"
CUR_OUT="$(tcpdump -nn -r "$WORK/n0.pcap" "host $BLACKHOLE" 2>&1)"
expect_re "$GUEST_IP\.[0-9]+ > $BLACKHOLE\.9: Flags \[S\]"
expect_not "$BLACKHOLE.9 >"
end_case

check_case "tcpdump 读得懂每一段，协议栈算的校验和都对"
CUR_OUT="$(tcpdump -nn -vv -r "$WORK/n0.pcap" "tcp and not src $GUEST_IP" 2>&1 | grep -aoE 'cksum 0x[0-9a-f]+ \([a-z]+|bad [a-z]+|truncated' | sed 's/0x[0-9a-f]*//' | sort | uniq -c)"
expect_re "^ *[0-9]+ cksum  \(correct$"
expect_same "kinds of lines" "$(printf '%s\n' "$CUR_OUT" | wc -l)" 1
end_case
}

# 从输出里取出 "$1<数字>" 的数字，有几个就取第 $2 个
number() {
    printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n "s/^$1//p" | sed -n "${2:-1}p"
}

flow_control_cases() {
local before now
check_case "guest 的程序不读：外面的服务器发不下去，没有 $((STALLED >> 20)) MiB 堆在中间；接着读，内容完整"
now="$(number GUEST-GOT-)"
before=$((2 * BIG))
expect_test "want the guest stalled, it got $now" "${now:-0}" -lt $((before + STALL_MAX))
now="$(number FAR-SENT-)"
expect_test "want the far host stalled, it sent $now" "${now:-0}" -lt $((before + STALL_MAX))
expect_line "$(digest $STALLED)  -"
end_case

check_case "外面的程序不读：guest 发不下去；接着读，内容完整"
now="$(number GUEST-SENT-)"
before=$((3 * BIG))
expect_test "want the guest stalled, it sent $now" "${now:-0}" -lt $((before + STALL_MAX))
expect_line "$STALLED $(head -c $STALLED /dev/zero | sha256sum | cut -d' ' -f1)"
end_case
}

many_cases() {
check_case "$CONNECTIONS 条连接同时下载，每一条的内容都对"
local i sizes=()
for ((i = 0; i < CONNECTIONS; i++)); do
    sizes+=($((SMALL + i * 50021)))
done
expect_same "digests" "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^MANY-\([0-9]* [0-9a-f]*\) .*/\1/p' | sort -n)" \
    "$(paste -d' ' <(printf '%s\n' "${sizes[@]}") <(digest "${sizes[@]}"))"
end_case

check_case "都关闭之后 host 的 socket 一个不剩，guest 没有收到坏段，协议栈也没有"
expect_same "sockets" "$(number SOCKETS- 2)" "$(number SOCKETS- 1)"
expect_line "ERRORS-0"
expect_not ".bad_"
expect_not "tcp.table_full"
end_case
}

distro_cases() {
check_case "Arch Linux 的 curl 用 8 条连接同时下载"
expect_rc 0
expect_line "CURL-RC-0"
expect_same "copies" "$(printf '%s\n' "$BOOT_OUT" | grep -ac "^$(sha256sum < "$WORK/www/file" | cut -d' ' -f1)  /tmp/f")" 8
expect_line "REFUSED-RC-7"
end_case

check_case "Arch Linux 的 pacman 从外面的仓库装包，校验签名"
expect_has "PACMAN-RC-0"
expect_re "^tree v"
end_case
}

online_cases() {
[ "${USERNET_TCP_ONLINE:-}" = 1 ] || return
head1 "真正的互联网（USERNET_TCP_ONLINE=1）"
cp --sparse=always "$IMG/disk.img" "$WORK/online.img"
# guest 要走和 host 一样的路，否则比的是两条不同的网络。host 的回环地址在 guest 里是网关
local proxy="${https_proxy:-${HTTPS_PROXY:-}}"
proxy="$(printf '%s\n' "$proxy" | sed -E "s#//(127\.0\.0\.1|localhost):#//$GATEWAY:#")"
# run_case 用 timeout 启动命令，它只认识程序，不认识 shell 函数
export -f distro_guest
export VMM GUEST_SHELL IMG
CASE_TIMEOUT=240 run_case "Arch Linux 从镜像自带的软件源装 git，克隆一个仓库" \
    bash -c 'distro_guest "$@"' - "$WORK/online.img" \
    --cmd "export http_proxy='$proxy' https_proxy='$proxy'; pacman -Syu --noconfirm --noprogressbar git; echo PACMAN-RC-\$?" \
    --cmd "GIT_TERMINAL_PROMPT=0 git clone https://github.com/gitster/git-manpages.git /tmp/clone; echo CLONE-RC-\$?; git -C /tmp/clone fsck; echo FSCK-RC-\$?"
expect_has "PACMAN-RC-0"
expect_line "CLONE-RC-0"
expect_line "FSCK-RC-0"
end_case
}

# 两个 guest 同时跑
auto_tests() {
guest_ready || return
internet_ready usernet-tcp || return
local distro="" missing
for missing in disk.img vmlinuz-linux initramfs-linux.img repo/mvmm.db; do
    [ -f "$IMG/$missing" ] && missing="" || break
done
if [ -z "$missing" ]; then
    mkdir "$WORK/distro"
    cp --sparse=always "$IMG/disk.img" "$WORK/distro/disk.img"
    run_in_internet "$0" --in-netns "$WORK/distro" distro > "$WORK/distro.out" &
    distro=$!
fi
BOOT_OUT="$(run_in_internet "$0" --in-netns "$WORK" busybox)"
BOOT_RC=$?

head1 "内容和关闭"
content_cases
head1 "连不上"
connect_cases
head1 "流量控制"
flow_control_cases
head1 "并发和归还"
many_cases

head1 "发行版"
if [ -z "$distro" ]; then
    skip_case "Arch guest 用例" "$IMG/$missing missing: run tools/build_arch_image.sh (needs network) or set ARCH_IMAGE=/path"
    return
fi
wait "$distro"
BOOT_RC=$?
BOOT_OUT="$(cat "$WORK/distro.out")"
WORK="$WORK/distro" distro_cases
online_cases
}

manual_guide() {
guide "从 guest 访问真正的互联网" \
"$VMM --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd $INITRD $VMLINUX" \
"guest 里 echo nameserver $DNS > /etc/resolv.conf，然后 wget -O - http://example.com。VMM 加上 -v 时，
每条连接的状态变化都打印在日志里。USERNET_TCP_ONLINE=1 $0 -a 让发行版装 git 并克隆一个仓库"
}

case "${1:-}" in
--in-netns) WORK="$2"; "in_netns_$3"; exit ;;
esac
# 发行版的盘有几 GiB，不放 /tmp：那里常常是内存文件系统
mkdir -p "$ROOT/build"
WORK="$(mktemp -d "$ROOT/build/usernet-tcp.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
suite_main "$@"
