#!/usr/bin/env bash
# tests/e2e/usernet-dhcp.sh — --netdev user 的 DHCP：BusyBox udhcpc、内核的 ip=dhcp、systemd-networkd 都能零配置得到地址；没有服务的端口立刻报告不可达
#
#   三次启动，每次用一个互相独立的 DHCP 客户端：
#     udhcpc            得到地址、自动续租、释放、别人拿走地址之后续租被拒绝
#     内核 ip=dhcp      挂根文件系统之前自己配好网卡，它的请求不带 UDP 校验和
#     systemd-networkd  发行版的默认配置（无镜像时 SKIP）
#
# 用法：
#   ./tests/e2e/usernet-dhcp.sh       全部
#   ./tests/e2e/usernet-dhcp.sh -a    只跑自动用例
#   ./tests/e2e/usernet-dhcp.sh -m    只看人工指引
#
# 判据来自协议栈之外：各个客户端自己报告的租约，guest 内核配上的地址和路由、它的错误计数，以及
# tcpdump 对 pcap 里每条消息的解析和校验和检查。畸形的消息、租约到期的各种边界由单元测试
# usernet_dhcp_test、usernet_udp_test 和 fuzz target usernet_fuzz 验证。
#
# 都直接以当前用户运行，不建任何网卡。tcpdump 没有安装时，读 pcap 的用例 SKIP。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

IMG="${ARCH_IMAGE:-$ROOT/arch-image}"
GUEST_IP=10.0.2.15
NEXT_IP=10.0.2.16
GATEWAY=10.0.2.2
DNS=10.0.2.3
MAC=52:54:00:ab:cd:ef
# udhcpc 过了租期的一多半会自己续租，用例要等到那时候
LEASE=16

# udhcpc 把得到的配置放在环境变量里，调用这个脚本。/tmp/log 只记下来，/tmp/apply 还配到网卡上
WRITE_SCRIPTS='printf "%s\n" "#!/bin/sh" "echo \"\$TAG-\$1 ip=\$ip/\$mask router=\$router dns=\$dns lease=\$lease server=\$serverid\" | tee -a /tmp/events" > /tmp/log'
WRITE_SCRIPTS+='; printf "%s\n" "#!/bin/sh" "/tmp/log \$1" "case \$1 in deconfig) ip addr flush dev \$interface; ip link set \$interface up;; bound) ip addr add \$ip/\$mask dev \$interface; ip route add default via \$router;; esac" > /tmp/apply; chmod +x /tmp/log /tmp/apply'
# 等 /tmp/events 里出现第 $1 个匹配 $2 的行。上限只兜它永远不出现的情况
wait_event() {
    echo "for i in \$(seq 300); do [ \$(grep -c '$2' /tmp/events) -ge $1 ] && break; sleep 0.1; done"
}
# 内核丢掉的坏包：IP 首部错误、各层的校验和错误
GUEST_ERRORS='awk "/^(Ip|Icmp|Udp):/ { if (!(\$1 in h)) { h[\$1] = \$0 } else { split(h[\$1], n); for (i = 2; i <= NF; i++) if (n[i] ~ /^(InHdrErrors|InTruncatedPkts|InCsumErrors)\$/) s += \$i } } END { print \"ERRORS-\" s + 0 }" /proc/net/snmp'

boot_udhcpc() {
    # MAIN 是一直在运行的客户端，用 MAC 作标识。AGAIN 用同样的标识再问一次，然后释放；OTHER 是另
    # 一个标识，指名要刚释放的地址。之后 MAIN 的地址已经是别人的了，续租就会被拒绝。后台运行的
    # udhcpc 不再往终端打印，它的事件最后从文件里一起读出来
    python3 "$GUEST_SHELL" --timeout 120 \
        --cmd "$WRITE_SCRIPTS" \
        --cmd "TAG=MAIN udhcpc -i eth0 -s /tmp/apply -x lease:$LEASE -p /tmp/pid" \
        --cmd "ip -4 addr show dev eth0; ip route; ping -c 1 -W 5 $GATEWAY && echo PING-ok" \
        --cmd "traceroute -n -w 2 $DNS" \
        --cmd "udpping $DNS 9 10" \
        --cmd "$(wait_event 1 MAIN-renew); $GUEST_ERRORS" \
        --cmd "TAG=AGAIN udhcpc -i eth0 -s /tmp/log -p /tmp/pid2" \
        --cmd "kill -USR2 \$(cat /tmp/pid2); $(wait_event 2 AGAIN-deconfig); kill \$(cat /tmp/pid2)" \
        --cmd "TAG=OTHER udhcpc -i eth0 -s /tmp/log -n -q -B -x 0x3d:00aabb -r $GUEST_IP" \
        --cmd "TAG=THIRD udhcpc -i eth0 -s /tmp/log -n -q" \
        --cmd "kill -USR1 \$(cat /tmp/pid); $(wait_event 2 MAIN-bound); $GUEST_ERRORS" \
        --cmd "sed 's/^/EVENT /' /tmp/events" \
        --cmd "echo NOW-\$(ip -4 addr show dev eth0 | awk '/inet/ { print \$2 }')" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev "user,id=n0,pcap=$WORK/udhcpc.pcap" \
        --device "virtio-net-pci,netdev=n0,mac=$MAC" --initrd "$INITRD" "$VMLINUX"
}

boot_kernel() {
    python3 "$GUEST_SHELL" --timeout 120 \
        --cmd "ip -4 addr show dev eth0; ip route; sed 's/^/PNP /' /proc/net/pnp" \
        --cmd "ping -c 1 -W 5 $GATEWAY && echo PING-ok; $GUEST_ERRORS" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --netdev "user,id=n0,pcap=$WORK/kernel.pcap" \
        --device "e1000,netdev=n0,mac=$MAC" --append "ip=dhcp" --initrd "$INITRD" "$VMLINUX"
}

boot_networkd() {
    local disk="$WORK_DISK" uuid
    cp --sparse=always "$IMG/disk.img" "$disk"
    uuid="$(blkid -p -o value -s UUID "$disk")"
    # 续租的结果 networkd 不报告，从 pcap 里看：第二个 ACK
    python3 "$GUEST_SHELL" --timeout 300 --login root \
        --cmd "/usr/lib/systemd/systemd-networkd-wait-online --any -4 --timeout=60; echo ONLINE-RC-\$?" \
        --cmd "networkctl --no-pager status \$(ls /sys/class/net | grep ^en); ip -c=never -4 route" \
        --cmd "ping -c 1 -W 5 $GATEWAY && echo PING-ok" \
        --cmd "networkctl renew \$(ls /sys/class/net | grep ^en); echo RENEW-RC-\$?" \
        --host "for i in \$(seq 100); do [ \$(tcpdump -vv -nn -r '$WORK/networkd.pcap' 2>/dev/null | grep -c ': ACK') -ge 2 ] && break; sleep 0.1; done" \
        --cmd "$GUEST_ERRORS" \
        --stop "exec systemctl poweroff" -- \
        "$VMM" --mode linux --smp 2 --mem 1G \
        --device ahci,drive=d0 --drive "id=d0,file=$disk" \
        --netdev "user,id=n0,pcap=$WORK/networkd.pcap" --device "virtio-net-pci,netdev=n0,mac=$MAC" \
        --initrd "$IMG/initramfs-linux.img" --append "root=UUID=$uuid rw" "$IMG/vmlinuz-linux"
}

# ------------------------------------------------------------------
use_boot() {
    BOOT_OUT="$(cat "$WORK/$1.out")"
    BOOT_RC="$(cat "$WORK/$1.rc")"
}

# 名为 $1 的启动里 DHCP 消息的类型，按先后排成一行
dhcp_types() {
    tcpdump -vv -nn -r "$WORK/$1.pcap" port 67 2>/dev/null |
        sed -n 's/.*DHCP-Message (53), length 1: //p' | tr '\n' ' '
}

# $1 是标题，$2 是启动的名字
pcap_case() {
command -v tcpdump > /dev/null || {
    skip_case "$1：pcap" "tcpdump is not installed"
    return
}
check_case "$1：tcpdump 读得懂每条消息，网关发出的校验和都对"
CUR_OUT="$(tcpdump -nn -e -vv -r "$WORK/$2.pcap" 2>&1)"
CUR_RC=$?
expect_rc 0
expect_re "$GATEWAY\.67 > .*\[udp sum ok\] BOOTP/DHCP, Reply"
expect_not "wrong icmp cksum"
expect_not "truncated"
expect_not "invalid"
# guest 的校验和可能留给了网卡
CUR_OUT="$(tcpdump -nn -vv -r "$WORK/$2.pcap" "udp and src $GATEWAY" 2>&1)"
expect_not "bad udp cksum"
end_case
}

udhcpc_cases() {
use_boot udhcpc

check_case "udhcpc：得到地址、子网掩码、网关、DNS 和要求的租期，配上之后能用"
expect_rc 0
expect_line "EVENT MAIN-bound ip=$GUEST_IP/24 router=$GATEWAY dns=$DNS lease=$LEASE server=$GATEWAY"
expect_re "inet $GUEST_IP/24 "
expect_has "default via $GATEWAY dev eth0"
expect_line "PING-ok"
end_case

check_case "udhcpc：租期过半时自动续租"
expect_line "EVENT MAIN-renew ip=$GUEST_IP/24 router=$GATEWAY dns=$DNS lease=$LEASE server=$GATEWAY"
end_case

check_case "traceroute 一跳就到：端口不可达的报告从探测的那个地址发回来"
expect_re "^ 1  $DNS  [0-9.]+ ms  [0-9.]+ ms  [0-9.]+ ms"
expect_not "^ 2  "
end_case

check_case "没有服务的 UDP 端口立刻报错，不必等超时"
expect_re "^UDP 10 error ECONNREFUSED icmp 3/3 from $DNS "
end_case

check_case "释放之后，指名要这个地址的另一个客户端得到它，原来的客户端换一个"
expect_re "^EVENT AGAIN-bound ip=$GUEST_IP/"
expect_re "^EVENT OTHER-bound ip=$GUEST_IP/"
expect_re "^EVENT THIRD-bound ip=$NEXT_IP/"
end_case

check_case "地址已经是别人的，续租被拒绝，udhcpc 重新申请"
expect_re "^EVENT MAIN-nak "
expect_re "^EVENT MAIN-bound ip=$NEXT_IP/"
expect_line "NOW-$NEXT_IP/24"
end_case

check_case "guest 没有丢掉任何坏包"
expect_line "ERRORS-0"
expect_not "ERRORS-[1-9]"
end_case

pcap_case udhcpc udhcpc
}

kernel_cases() {
use_boot kernel

check_case "内核 ip=dhcp：进入用户态之前网卡已经配好"
expect_rc 0
expect_re "inet $GUEST_IP/24 "
expect_has "default via $GATEWAY dev eth0"
expect_line "PNP nameserver $DNS"
expect_line "PING-ok"
expect_line "ERRORS-0"
end_case

pcap_case "内核 ip=dhcp" kernel
command -v tcpdump > /dev/null || return
check_case "内核 ip=dhcp：四条消息就完成，请求不带校验和也收下"
expect_same "messages" "$(dhcp_types kernel)" "Discover Offer Request ACK "
CUR_OUT="$(tcpdump -vv -nn -r "$WORK/kernel.pcap" 2>/dev/null)"
expect_re "0\.0\.0\.0\.68 > 255\.255\.255\.255\.67: \[no cksum\] BOOTP/DHCP, Request"
end_case
}

networkd_cases() {
if [ ! -f "$WORK/networkd.rc" ]; then
    skip_case "systemd-networkd" "$IMG is incomplete: run tools/build_arch_image.sh (needs network) or set ARCH_IMAGE=/path"
    return
fi
use_boot networkd

check_case "systemd-networkd：发行版的默认配置得到地址、网关、DNS"
expect_rc 0
expect_line "ONLINE-RC-0"
expect_re "^ *Address: $GUEST_IP \(DHCPv4 via $GATEWAY\)"
expect_re "^ *Gateway: $GATEWAY[[:space:]]*$"
expect_re "^ *DNS: $DNS[[:space:]]*$"
expect_re "^default via $GATEWAY dev en[^ ]* proto dhcp"
expect_line "PING-ok"
expect_line "ERRORS-0"
end_case

pcap_case systemd-networkd networkd
command -v tcpdump > /dev/null || return
check_case "systemd-networkd：续租成功，关机时释放"
expect_line "RENEW-RC-0"
expect_same "messages" "$(dhcp_types networkd)" "Discover Offer Request ACK Request ACK Release "
end_case
}

# ------------------------------------------------------------------
auto_tests() {
guest_ready || return
local b boots=(udhcpc kernel) pids=()

if [ -f "$IMG/disk.img" ] && [ -f "$IMG/vmlinuz-linux" ] && [ -f "$IMG/initramfs-linux.img" ]; then
    boots+=(networkd)
    mkdir -p "$ROOT/build"
    # 不放 /tmp：那里常常是 tmpfs，1 GiB 以上的盘会吃掉内存
    WORK_DISK="$(mktemp "$ROOT/build/usernet-dhcp.XXXXXX.img")"
fi
for b in "${boots[@]}"; do
    { "boot_$b" > "$WORK/$b.out" 2>&1 < /dev/null; echo $? > "$WORK/$b.rc"; } &
    pids+=($!)
done
wait "${pids[@]}"

head1 "BusyBox udhcpc"
udhcpc_cases
head1 "内核自带的客户端（ip=dhcp）"
kernel_cases
head1 "Arch Linux 的 systemd-networkd"
networkd_cases
}

manual_guide() {
guide "看一次 DHCP 对话" \
"$VMM --mode linux --netdev user,id=n0,pcap=/tmp/n0.pcap --device virtio-net-pci,netdev=n0 --append ip=dhcp --initrd $INITRD $VMLINUX" \
"guest 里 ip addr 已经有 $GUEST_IP。另开一个终端运行 tcpdump -nn -vv -r /tmp/n0.pcap port 67，
依次是 Discover、Offer、Request、ACK 四条消息，后两条里的地址是 $GUEST_IP"
}

WORK="$(mktemp -d "${TMPDIR:-/tmp}/usernet-dhcp.XXXXXX")"
WORK_DISK=
trap 'rm -rf "$WORK" ${WORK_DISK:+"$WORK_DISK"}' EXIT
suite_main "$@"
