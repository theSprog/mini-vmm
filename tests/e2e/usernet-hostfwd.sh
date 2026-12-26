#!/usr/bin/env bash
# tests/e2e/usernet-hostfwd.sh — --netdev user 的端口转发：外面的人连进 guest（TCP、UDP、ssh），guest 看到的客户端地址，没有人监听，运行时增删，guest 重启，默认只对本机开放
#
#   网络的样子见 tests/internet.sh。
#
# 用法：
#   ./tests/e2e/usernet-hostfwd.sh       全部
#   ./tests/e2e/usernet-hostfwd.sh -a    只跑自动用例
#   ./tests/e2e/usernet-hostfwd.sh -m    只看人工指引
#
# 判据来自协议栈之外：客户端是 VMM 所在的 namespace 和 far 里的普通程序，服务端是 guest 里的 BusyBox
# 和 OpenSSH，内容比较 sha256，客户端地址由 guest 的服务程序说出来。协议栈主动打开连接的每个状态
# 转移由单元测试 usernet_accept_test 验证。
#
# 需要非特权 user namespace 和 dnsmasq，缺了整个 suite SKIP；ssh 那一组需要 host 的 ssh 客户端和带
# openssh 的 Arch 镜像，缺了 SKIP，见 tools/build_arch_image.sh。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
source "$(dirname "${BASH_SOURCE[0]}")/../internet.sh"

CLIENT="python3 $TESTS_DIR/monitor_client.py --timeout 10"
# build_internet 在 /run 上挂了一个自己的文件系统。放在 $WORK 里的话，仓库的路径一长就超过了 unix socket
# 地址的上限
MONITOR=/run/monitor
UDP_CLIENT="python3 $TESTS_DIR/udp_client.py"
SMALL=100000
BIG=$((20 << 20))
CONNECTIONS=40
# guest 里的服务：算 sha256，说出客户端的地址，送出文件，原样送回数据报
SUM_PORT=7000
WHO_PORT=7001
FILE_PORT=7002
UDP_PORT=5300
# guest 里没有人监听
CLOSED_PORT=7009
# host 自己的服务，一个只在回环地址上，一个在网卡的地址上
LOCAL_PORT=7100
OUTER_PORT=7101
SSH_PORT=2222

FORWARDS="hostfwd=tcp::$SUM_PORT-:$SUM_PORT,hostfwd=tcp::$WHO_PORT-:$WHO_PORT,hostfwd=tcp::$FILE_PORT-:$FILE_PORT"
FORWARDS+=",hostfwd=tcp:$VMM_IP:$WHO_PORT-:$WHO_PORT,hostfwd=tcp::$CLOSED_PORT-:$CLOSED_PORT"
FORWARDS+=",hostfwd=udp::$UDP_PORT-:$UDP_PORT,hostfwd=udp:0.0.0.0:5301-:$UDP_PORT"

# ------------------------------------------------------------------ namespace 里
GUEST_SERVERS="head -c $BIG /dev/urandom > /tmp/file; sha256sum < /tmp/file;
tcpsvd -c 100 0 $SUM_PORT sha256sum & tcpsvd 0 $WHO_PORT sh -c 'echo CLIENT-\$TCPREMOTEADDR' &
tcpsvd 0 $FILE_PORT cat /tmp/file & udpwho $UDP_PORT &
until [ \$(netstat -ltun | grep -cE ':($SUM_PORT|$WHO_PORT|$FILE_PORT|$UDP_PORT) ') = 4 ]; do sleep 0.1; done"

count_sockets='ls -l /proc/$VMM_PID/fd | grep -c socket'

# 一条连接先发一半，撤掉它用的转发之后再发另一半
held_connection() {
    cat << END
mkfifo '$WORK/hold'; busybox nc 127.0.0.1 $SUM_PORT < '$WORK/hold' > '$WORK/held' & exec 3> '$WORK/hold'; echo first >&3
until $CLIENT $MONITOR 'info usernet' > '$WORK/info'; grep -q 'ESTABLISHED.*to-guest 0 to-host 0' '$WORK/info'; do :; done
cat '$WORK/info'; $CLIENT $MONITOR 'hostfwd_remove tcp::$SUM_PORT'
busybox nc -vv 127.0.0.1 $SUM_PORT < /dev/null
echo second >&3; exec 3>&-; wait; sed 's/^/HELD-/' '$WORK/held'
END
}

boot_guest() {
    ip netns exec vmm python3 "$GUEST_SHELL" --timeout 100 \
        --cmd "${GUEST_SERVERS//$'\n'/ }" \
        --host "$count_sockets > '$WORK/sockets'; busybox nc 127.0.0.1 $SUM_PORT < '$WORK/up'" \
        --host "busybox nc 127.0.0.1 $FILE_PORT < /dev/null | sha256sum" \
        --host "i=0; while [ \$i -lt $CONNECTIONS ]; do n=\$(($SMALL + i * 50021)); { head -c \$n '$WORK/up' | busybox nc 127.0.0.1 $SUM_PORT | sed \"s/^/MANY-\$n /\"; } & i=\$((i + 1)); done; wait" \
        --host "echo WHO-LOCAL; busybox nc 127.0.0.1 $WHO_PORT < /dev/null; ip netns exec far busybox nc $VMM_IP $WHO_PORT < /dev/null" \
        --host "echo FROM-FAR; ip netns exec far busybox nc -vv $VMM_IP $SUM_PORT < /dev/null" \
        --host "echo NO-LISTENER; busybox nc -vv 127.0.0.1 $CLOSED_PORT < /dev/null" \
        --host "$UDP_CLIENT 127.0.0.1 $UDP_PORT one two three; $UDP_CLIENT 127.0.0.2 5301 four; ip netns exec far $UDP_CLIENT $VMM_IP 5301 five" \
        --host "$(held_connection)" \
        --host "$CLIENT $MONITOR 'hostfwd_add tcp::7010-:$WHO_PORT' 'hostfwd_add n0 tcp::7010-:$WHO_PORT' 'hostfwd_add tcp:7010'; echo ADDED; busybox nc 127.0.0.1 7010 < /dev/null" \
        --host "i=0; until n=\$($count_sockets); [ \$n = \$(cat '$WORK/sockets') ] || [ \$i = 50 ]; do i=\$((i + 1)); sleep 0.1; done; echo SOCKETS-\$((n - \$(cat '$WORK/sockets')))" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 256M --monitor $MONITOR --netdev "user,id=n0,pcap=$WORK/n0.pcap,$FORWARDS" \
        --device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd "$INITRD" "$VMLINUX"
}

# $1 是网络后端的其余属性
boot_loopback() {
    ip netns exec vmm python3 "$GUEST_SHELL" --timeout 60 \
        --cmd "echo hello | nc -vv $GATEWAY $LOCAL_PORT; echo LOCAL-DONE; echo hello | nc $VMM_IP $OUTER_PORT" \
        --cmd "tcpsvd 0 $WHO_PORT sh -c 'echo CLIENT-\$TCPREMOTEADDR' & until netstat -ltn | grep -q :$WHO_PORT; do sleep 0.1; done" \
        --host "busybox nc 127.0.0.1 $WHO_PORT < /dev/null" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 256M --netdev "user,id=n0,hostfwd=tcp::$WHO_PORT-:$WHO_PORT$1" \
        --device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd "$INITRD" "$VMLINUX"
}

in_netns_busybox() {
    build_internet || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    boot_guest
}

in_netns_loopback() {
    build_internet && start_peer vmm tcp_peer.py 127.0.0.1:$LOCAL_PORT=hash $VMM_IP:$OUTER_PORT=hash || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    boot_loopback "" > "$WORK/on"
    boot_loopback ",host-loopback=off" > "$WORK/off"
}

in_netns_distro() {
    build_internet && start_dns $FAR $FAR || {
        echo "NETNS-SETUP-FAILED"
        return 1
    }
    mkdir "$WORK/www" && ln -s "$IMG/repo" "$WORK/www/repo"
    start_http "$WORK/www"
    ssh-keygen -q -t ed25519 -N '' -C test -f "$WORK/key" < /dev/null
    # 第一次记下 guest 的主机密钥，之后必须还是它
    local ssh="ssh -F none -i '$WORK/key' -p $SSH_PORT -o BatchMode=yes -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile='$WORK/known' root@127.0.0.1"
    ip netns exec vmm bash -c 'distro_guest "$@"' - "$WORK/disk.img" ",hostfwd=tcp:127.0.0.1:$SSH_PORT-:22" \
        --cmd "$LOCAL_REPO; pacman --config /tmp/local.conf -Syu --noconfirm openssh; echo PACMAN-RC-\$?" \
        --cmd "mkdir -pm 700 /root/.ssh; echo '$(cat "$WORK/key.pub")' > /root/.ssh/authorized_keys; systemctl enable --now sshd; echo SSHD-RC-\$?" \
        --host "$ssh 'sed s/^/BOOT-/ /proc/sys/kernel/random/boot_id'; $ssh sha256sum < '$WORK/up'; $ssh 'cat > /tmp/up; cat /tmp/up' < '$WORK/up' | sha256sum" \
        --reboot "exec systemctl reboot" \
        --cmd "systemctl start sshd; echo SSHD-RC-\$?" \
        --host "$ssh 'sed s/^/BOOT-/ /proc/sys/kernel/random/boot_id'"
}

# ------------------------------------------------------------------
content_cases() {
local sum
check_case "从 host 连进 guest：上传和下载的内容一致，一端说完之后另一端还能回答（半关闭）"
sum="$(sha256sum < "$WORK/up")"
section "nc 127.0.0.1 $SUM_PORT < "
expect_line "$sum"
section "nc 127.0.0.1 $FILE_PORT < "
expect_line "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep -m 1 -E '^[0-9a-f]{64}  -$')"
end_case

check_case "$CONNECTIONS 条连接同时进来，每一条的内容都对"
local i n
expect_same "digests" "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | sed -n 's/^MANY-//p' | sort -n)" \
    "$(for ((i = 0; i < CONNECTIONS; i++)); do n=$((SMALL + i * 50021)); echo "$n $(head -c $n "$WORK/up" | sha256sum)"; done)"
end_case
}

address_cases() {
check_case "guest 看到的客户端：host 自己是 $GATEWAY，别的机器是它真正的地址"
section "echo WHO-LOCAL"
expect_re "^CLIENT-$GATEWAY:[0-9]+$"
expect_re "^CLIENT-$FAR:[0-9]+$"
end_case

check_case "没有写监听地址的转发只对本机开放，别的机器被拒绝"
section "echo FROM-FAR"
expect_re "^nc: $VMM_IP .*: Connection refused"
end_case

check_case "guest 里没有人监听：host 的内核先替我们接受了连接，随后它被断开"
section "echo NO-LISTENER"
expect_re "^127\.0\.0\.1 .* open$"
expect_line "nc: net read: Connection reset by peer"
end_case

check_case "UDP：三个客户端同时发问，各自得到自己的回答；回答从客户端用的那个地址发出"
section "127.0.0.1 $UDP_PORT one two three"
local text
for text in one two three four; do
    expect_re "^CLIENT-$GATEWAY:[0-9]+ $text$"
done
expect_same "different ports" "$(printf '%s\n' "$CUR_OUT" | grep -E ' (one|two|three)$' | cut -d' ' -f1 | sort -u | wc -l)" 3
expect_re "^CLIENT-$FAR:[0-9]+ five$"
end_case
}

monitor_cases() {
check_case "info usernet 列出转发、连接的状态和窗口、UDP 流和计数"
section "mkfifo "
expect_line "  hostfwd tcp:127.0.0.1:$SUM_PORT-$GUEST_IP:$SUM_PORT"
expect_re "^  tcp $GUEST_IP:$SUM_PORT <- $GATEWAY:[0-9]+ ESTABLISHED snd-wnd [0-9]+ rcv-wnd [0-9]+ cwnd [0-9]+ unacked 0 to-guest 0 to-host 0$"
expect_re "^  udp $GUEST_IP:$UDP_PORT <- $FAR:[0-9]+ idle [0-9]+ s$"
expect_re "^  counters: .*tcp\.accepted [0-9]+"
end_case

check_case "撤掉转发：新的连接被拒绝，已经建立的那一条继续把话说完"
section "mkfifo "
expect_re "^nc: 127\.0\.0\.1 .*: Connection refused"
expect_line "HELD-$(printf 'first\nsecond\n' | sha256sum)"
end_case

check_case "运行时加一条转发马上能用；端口已被占用、写错的规则报告原因"
section "hostfwd_add tcp::7010"
expect_re "^ERR .*Address already in use"
expect_re "^ERR .*'tcp:7010' is not "
CUR_OUT="${CUR_OUT##*ADDED}"
expect_re "^CLIENT-$GATEWAY:[0-9]+$"
end_case

check_case "客户端都走了之后，host 的 socket 一个不多，协议栈没有收到坏包"
expect_rc 0
expect_line "SOCKETS-0"
expect_not ".bad_"
end_case

command -v tcpdump > /dev/null || {
    skip_case "pcap" "tcpdump is not installed"
    return
}
check_case "tcpdump 读得懂协议栈主动发出的 SYN 和之后的每一段，校验和都对"
CUR_OUT="$(tcpdump -nn -vv -r "$WORK/n0.pcap" "tcp[tcpflags] & (tcp-syn|tcp-ack) == tcp-syn and dst port $SUM_PORT" 2>&1)"
expect_re "$GATEWAY\.[0-9]+ > $GUEST_IP\.$SUM_PORT: Flags \[S\], cksum 0x[0-9a-f]+ \(correct\), .*options \[mss 1460,"
expect_re "options \[.*wscale 2"
expect_re "options \[.*sackOK"
expect_re "options \[.*TS val"
CUR_OUT="$(tcpdump -nn -vv -r "$WORK/n0.pcap" "tcp and not src $GUEST_IP" 2>&1 | grep -aoE 'cksum 0x[0-9a-f]+ \([a-z]+|bad [a-z]+|truncated' | sed 's/0x[0-9a-f]*//' | sort | uniq -c)"
expect_re "^ *[0-9]+ cksum  \(correct$"
expect_same "kinds of lines" "$(printf '%s\n' "$CUR_OUT" | wc -l)" 1
end_case
}

loopback_cases() {
check_case "默认：$GATEWAY 就是 host 的 127.0.0.1"
CUR_OUT="$(tr -d '\r' < "$WORK/on")"
expect_same "answers" "$(printf '%s\n' "$CUR_OUT" | grep -c "^6 $(echo hello | sha256sum | cut -d' ' -f1)")" 2
end_case

check_case "host-loopback=off：guest 碰不到只在回环地址上的服务，host 网卡地址上的服务和端口转发照常"
CUR_OUT="$(tr -d '\r' < "$WORK/off")"
expect_re "^nc: $GATEWAY .*: Connection refused"
expect_same "answers" "$(printf '%s\n' "$CUR_OUT" | grep -c "^6 $(echo hello | sha256sum | cut -d' ' -f1)")" 1
expect_re "^CLIENT-$GATEWAY:[0-9]+$"
end_case
}

distro_cases() {
local sum
check_case "从 host 用 ssh 登录 Arch Linux，标准输入和输出的内容一致"
expect_rc 0
expect_has "PACMAN-RC-0"
sum="$(sha256sum < "$WORK/up")"
expect_same "copies" "$(printf '%s\n' "$BOOT_OUT" | grep -acF "$sum")" 2
end_case

check_case "guest 重启之后同一条转发继续可用"
expect_same "different boots" "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep -a '^BOOT-' | sort -u | wc -l)" 2
end_case
}

# 三个环境同时跑，各有自己的 namespace
auto_tests() {
guest_ready || return
internet_ready usernet-hostfwd || return
local distro="" loopback missing
missing="$(distro_missing)"
[ -n "$missing" ] || ls "$IMG"/repo/openssh-*.zst > /dev/null 2>&1 || missing="repo/openssh"
command -v ssh ssh-keygen > /dev/null || missing="ssh on the host"
head -c $BIG /dev/urandom > "$WORK/up"
mkdir "$WORK/loopback"
run_in_internet "$0" --in-netns "$WORK/loopback" loopback > "$WORK/loopback.out" &
loopback=$!
if [ -z "$missing" ]; then
    mkdir "$WORK/distro"
    cp --sparse=always "$IMG/disk.img" "$WORK/distro/disk.img"
    ln "$WORK/up" "$WORK/distro/up"
    run_in_internet "$0" --in-netns "$WORK/distro" distro > "$WORK/distro.out" &
    distro=$!
fi
BOOT_OUT="$(run_in_internet "$0" --in-netns "$WORK" busybox)"
BOOT_RC=$?

head1 "内容"
content_cases
head1 "谁能连进来"
address_cases
head1 "运行时控制"
monitor_cases

head1 "host 的回环地址"
wait "$loopback"
BOOT_RC=$?
BOOT_OUT="$(cat "$WORK/loopback.out")"
WORK="$WORK/loopback" loopback_cases

head1 "ssh"
if [ -z "$distro" ]; then
    skip_case "ssh 用例" "missing: $missing; run tools/build_arch_image.sh (-r adds only the packages, needs network) or set ARCH_IMAGE=/path"
    return
fi
wait "$distro"
BOOT_RC=$?
BOOT_OUT="$(cat "$WORK/distro.out")"
WORK="$WORK/distro" distro_cases
}

manual_guide() {
guide "从 host 用 ssh 登录 guest" \
"$VMM --mode linux --smp 2 --mem 1G --monitor /tmp/mon --device ahci,drive=d0 --drive id=d0,file=arch.img --netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22 --device e1000,netdev=n0 ..." \
"guest 里要有 sshd。host 上 ssh -p 2222 root@127.0.0.1，另开一个终端看
$CLIENT /tmp/mon 'info usernet'"
}

case "${1:-}" in
--in-netns) WORK="$2"; "in_netns_$3"; exit ;;
esac
# 发行版的盘有几 GiB，不放 /tmp：那里常常是内存文件系统
mkdir -p "$ROOT/build"
WORK="$(mktemp -d "$ROOT/build/usernet-hostfwd.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
suite_main "$@"
