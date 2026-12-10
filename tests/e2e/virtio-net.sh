#!/usr/bin/env bash
# tests/e2e/virtio-net.sh — 里程碑 virtio-net 的验收
#
#   没改过的 Linux virtio_net 驱动绑上 virtio-net-pci（后端是带 IFF_VNET_HDR
#   的 TAP）：协商出的 feature、双向 ping、TCP 双向传输（哈希一致、GSO 帧
#   确实走了、两端校验和错误为 0）、接收过滤（不是自己的单播被设备丢掉，
#   promisc 之后收到）、运行中改 MAC、UDP 洪泛时环满暂停再恢复；guest 关掉
#   rx-gro-hw 之后 TAP 不再给它 GSO 帧；split irqchip 下整机复位之后 MAC
#   恢复、收发照常
#
# 用法：
#   ./tests/e2e/virtio-net.sh       全部
#   ./tests/e2e/virtio-net.sh -a    只跑自动用例
#   ./tests/e2e/virtio-net.sh -m    只看人工指引
#
# 网络头的规则、接收 buffer 的用法、过滤和控制队列命令由单元测试
# virtio_net_test 验证；这里验证真实的 vmm 程序、真实的 TAP 和真实的
# Linux 驱动之间的配合。
#
# guest 用例不需要 root：每次启动都用 `unshare -rn` 把脚本自己再执行一次，
# 进入新的 user + net namespace，在里面建 TAP（10.0.2.1）、起对端
# tests/net_peer.py，再启动 VMM（guest 是 10.0.2.15）。namespace 随进程退出
# 消失，不碰 host 的网络配置。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
NET_PEER="$ROOT/tests/net_peer.py"

HOST_IP=10.0.2.1
GUEST_IP=10.0.2.15
GUEST_MAC=52:54:00:ab:cd:ef
NEW_MAC=52:54:00:ab:cd:01
# 不属于 guest 的单播地址：host 把发往 guest IP 的帧写成这个目的 MAC
FOREIGN_MAC=52:54:00:99:99:99
FILTER_PKTS=200
UPLOAD_MIB=16
# 洪泛的包数。guest 的网卡 down 着时驱动不处理接收队列，设备填满 256 项的
# 环后返回 FULL、后端暂停读 TAP，tun 的队列（txqueuelen 1000）也满了之后
# host 内核开始丢包。3000 个包足够让这两层都满，暂停一定发生
FLOOD_PKTS=3000

# host 侧发 UDP 的脚本：每个包 18 字节负载，发往 guest 上没有人监听的端口。
# 发送缓冲调大，sendto 不会因为 socket 缓冲满而失败
FLOOD_PY='import socket, sys
n = int(sys.argv[2])
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
for i in range(n):
    s.sendto(b"x" * 18, (sys.argv[1], 9))
print(f"FLOOD-SENT-{n}")'
# 洪泛期间 host 内核自己丢掉、VMM 根本读不到的包数：VMM 因 guest 环满暂停读
# TAP 时，tun 的 ptr_ring（长度是 txqueuelen）满了就丢包并记进接口的
# tx dropped，qdisc 自己的丢包记在 tc 的 drops 里。它们不是 VMM 丢的，判据
# 里要扣掉
HOSTDROP_PY='import json, subprocess
link = json.loads(subprocess.check_output(["ip", "-j", "-s", "link", "show", "tap0"]))
qd = json.loads(subprocess.check_output(["tc", "-j", "-s", "qdisc", "show", "dev", "tap0"]))
print("HOSTDROP-%d" % (link[0]["stats64"]["tx"]["dropped"] + sum(q.get("drops", 0) for q in qd)))'

# 从 /proc/net/snmp 取 Tcp 的 InCsumErrors：第一行 Tcp: 是列名，第二行是值。
# host 和 guest（busybox awk）用同一段脚本
SNMP_CSUM_AWK='/^Tcp:/ { if (!h) { for (i = 1; i <= NF; i++) if ($i == "InCsumErrors") c = i; h = 1 } else print $c }'

# 驱动应当协商到的 feature：设备提供的全部（Linux 驱动都支持）加上 virtio
# 核心的 INDIRECT_DESC、EVENT_IDX、VERSION_1。sysfs 的 features 按 bit 0 在前
# 打印一串 0/1
NEGOTIATED_BITS="0 1 2 5 7 8 11 12 15 16 17 18 23 28 29 32"

# guest 里配地址并等 carrier。设备提供 STATUS 且链路一直是 up，驱动 probe
# 时就置 carrier，这里等它只是为了不依赖驱动内部的先后
GUEST_WAIT_CARRIER="for i in \$(seq 100); do [ \"\$(cat /sys/class/net/eth0/carrier 2>/dev/null)\" = 1 ] && break; sleep 0.1; done; echo CARRIER-\$(cat /sys/class/net/eth0/carrier)"
GUEST_UP="ip link set eth0 up; ip addr add $GUEST_IP/24 dev eth0; $GUEST_WAIT_CARRIER"
GUEST_DOWNLOAD="echo DOWN-\$(wget -q -O - http://$HOST_IP:8080/blob | sha256sum | cut -c1-64)"
GUEST_CSUM="echo GUEST-TCP-CSUM-ERRORS-\$(awk '$SNMP_CSUM_AWK' /proc/net/snmp)"

# ------------------------------------------------------------------
# 在新的 user + net namespace 里执行：建 TAP、起对端、按场景启动 guest。
# 输出全部写到 stdout，由外层的用例断言
in_netns() {
    local scenario="$1" ready up peer_out

    ip link set lo up &&
    ip tuntap add dev tap0 mode tap &&
    ip link set tap0 up &&
    ip addr add "$HOST_IP/24" dev tap0 || { echo "NETNS-SETUP-FAILED"; return 1; }

    # 对端在两个端口都 listen 之后才打印 ready，读到这一行再启动 guest
    coproc PEER { exec python3 -u "$NET_PEER" --addr "$HOST_IP" --timeout 150; }
    # coproc 一退出 bash 就清掉 PEER 数组，而对端恰好在打印完 upload 那一行
    # 后退出，所以先把读端复制到自己的 fd 上
    exec {peer_out}<&"${PEER[0]}"
    if ! read -r -t 60 -u "$peer_out" ready; then
        echo "PEER-NOT-READY"
        return 1
    fi
    echo "HOST $ready"

    "boot_$scenario"
    echo "GUEST-RC-$?"
    echo "HOST-TCP-CSUM-ERRORS-$(awk "$SNMP_CSUM_AWK" /proc/net/snmp)"

    if [ "$scenario" = main ]; then
        if read -r -t 30 -u "$peer_out" up; then
            echo "HOST $up"
        else
            echo "PEER-NO-UPLOAD"
        fi
    fi
    # 没有上传的场景里对端还在等 sink 的连接，直接结束它
    kill "$PEER_PID" 2>/dev/null
}

# host 把发往 guest 的帧写成目的 MAC $1，发 $FILTER_PKTS 个 UDP 包，再用 $2
# 作为目的 MAC ping 一次。TAP 里的帧按顺序交给设备，ping 的应答回来时前面那
# 些帧一定已经被设备处理过（收下或丢掉），guest 这时读的计数不会漏算
filter_round() {
    echo "ip neigh replace $GUEST_IP lladdr $1 dev tap0 && python3 -I -c '$FLOOD_PY' $GUEST_IP $FILTER_PKTS && ip neigh replace $GUEST_IP lladdr $2 dev tap0 && ping -c 1 -W 2 $GUEST_IP >/dev/null && echo MARK-ok"
}

VMM_NET=(--netdev tap,id=n0,ifname=tap0 --device "virtio-net-pci,netdev=n0,mac=$GUEST_MAC")

boot_main() {
    local feat_awk='{ s = substr($0, 1, 64); r = substr($0, 65); gsub(/0/, "", r); print "FEAT-" s (r == "" ? "" : "-EXTRA") }'

    python3 "$GUEST_SHELL" --timeout 180 \
        --cmd 'dmesg | grep -a virtio_net' \
        --cmd "echo DRV-\$(basename \$(readlink /sys/class/net/eth0/device/driver))" \
        --cmd "awk '$feat_awk' /sys/class/net/eth0/device/features" \
        --cmd "echo MAC-\$(cat /sys/class/net/eth0/address)" \
        --cmd "$GUEST_UP" \
        --cmd "ping -c 3 -W 2 $HOST_IP" \
        --host "ping -c 3 -W 2 $GUEST_IP" \
        --cmd "$GUEST_DOWNLOAD" \
        --cmd "dd if=/dev/urandom of=/tmp/up bs=1M count=$UPLOAD_MIB 2>/dev/null; echo UPSRC-\$(sha256sum /tmp/up | cut -c1-64)" \
        --cmd "nc $HOST_IP 9000 < /tmp/up; echo NC-RC-\$?" \
        --cmd "$GUEST_CSUM" \
        --cmd 'B=$(cat /sys/class/net/eth0/statistics/rx_packets)' \
        --host "$(filter_round "$FOREIGN_MAC" "$GUEST_MAC")" \
        --cmd 'echo FILTERED-$(($(cat /sys/class/net/eth0/statistics/rx_packets) - B))' \
        --cmd 'ip link set eth0 promisc on; B=$(cat /sys/class/net/eth0/statistics/rx_packets)' \
        --host "$(filter_round "$FOREIGN_MAC" "$GUEST_MAC")" \
        --cmd 'echo PROMISC-$(($(cat /sys/class/net/eth0/statistics/rx_packets) - B)); ip link set eth0 promisc off' \
        --cmd "ip link set eth0 address $NEW_MAC && echo MACSET-\$(cat /sys/class/net/eth0/address)" \
        --host "ip neigh replace $GUEST_IP lladdr $NEW_MAC dev tap0 && ping -c 3 -W 2 $GUEST_IP | sed 's/^/NEWMAC /'" \
        --cmd 'ip link set eth0 down; echo FLOOD-RXB-$(cat /sys/class/net/eth0/statistics/rx_packets)' \
        --host "python3 -I -c '$FLOOD_PY' $GUEST_IP $FLOOD_PKTS && python3 -I -c '$HOSTDROP_PY'" \
        --cmd "ip link set eth0 up; $GUEST_WAIT_CARRIER" \
        --host "ping -c 1 -W 5 $GUEST_IP >/dev/null && echo MARK-flood" \
        --cmd 'echo FLOOD-RXA-$(cat /sys/class/net/eth0/statistics/rx_packets)' \
        --cmd 'grep -a virtio0 /proc/interrupts; echo IRQIN-$(awk "/virtio0-input.0/{print \$2}" /proc/interrupts)' \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M "${VMM_NET[@]}" --initrd "$INITRD" "$VMLINUX"
}

boot_offload() {
    python3 "$GUEST_SHELL" --timeout 120 \
        --cmd "$GUEST_UP" \
        --cmd 'ethfeat eth0 rx-gro-hw off' \
        --cmd "$GUEST_DOWNLOAD" \
        --cmd "$GUEST_CSUM" \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M "${VMM_NET[@]}" --initrd "$INITRD" "$VMLINUX"
}

boot_reset() {
    python3 "$GUEST_SHELL" --timeout 150 \
        --cmd "$GUEST_UP" \
        --cmd "ip link set eth0 address $NEW_MAC; $GUEST_DOWNLOAD | sed s/DOWN-/DOWN1-/" \
        --cmd 'reboot -f' \
        --cmd "echo MAC2-\$(cat /sys/class/net/eth0/address)" \
        --cmd "$GUEST_UP" \
        --cmd "$GUEST_DOWNLOAD | sed s/DOWN-/DOWN2-/" \
        --cmd "ping -c 3 -W 2 $HOST_IP" \
        --cmd 'grep -a virtio0 /proc/interrupts' \
        --stop 'poweroff -f' -- \
        "$VMM" --mode linux --mem 512M --kernel-irqchip split "${VMM_NET[@]}" \
        --initrd "$INITRD" "$VMLINUX"
}

# ------------------------------------------------------------------
BOOT_OUT=""
BOOT_RC=0

netns_boot() {
    printf '   $ unshare -rn %s --in-netns %s\n' "$0" "$1"
    BOOT_OUT="$(unshare -rn bash "$0" --in-netns "$1" 2>&1 </dev/null)"
    BOOT_RC=$?
}

# 同一次启动的输出给多个用例断言，每个用例只看自己关心的那几行
check_case() {
    CUR_NAME="$1"
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    CUR_OUT="$BOOT_OUT"
    CUR_RC=$BOOT_RC
}

# 从输出里取出 "<前缀><值>" 的值，例如 field DOWN- 取 guest 算出的哈希
field() {
    printf '%s\n' "$CUR_OUT" | grep -ao -- "$1[0-9a-f]*" | tail -n1 | cut -c$((${#1} + 1))-
}

# netdev 关闭时打印的统计行里第 $2 个字段（awk 编号），$1 是匹配那一行的正则。
# 读 BOOT_OUT 而不是 CUR_OUT，用例标题里也能用（标题在 check_case 之前求值）
stat_field() {
    printf '%s\n' "$BOOT_OUT" | grep -a -- "$1" | tail -n1 | sed 's/.*\(netdev n0: \)/\1/' | awk "{print \$$2}" | tr -d ,
}

# 两个值必须非空且相等
expect_same() {
    if [ -z "$2" ] || [ "$2" != "$3" ]; then
        printf '   %sFAIL%s %s: "%s" != "%s"\n' "$C_RED" "$C_RST" "$1" "$2" "$3"
        CUR_BAD=1
    fi
}

# 条件不成立时记 FAIL，$1 是说明，其余是 test 的参数
expect_test() {
    local why="$1"

    shift
    if ! [ "$@" ] 2>/dev/null; then
        printf '   %sFAIL%s %s\n' "$C_RED" "$C_RST" "$why"
        CUR_BAD=1
    fi
}

negotiated_string() {
    local s="" i

    for i in $(seq 0 63); do
        case " $NEGOTIATED_BITS " in
        *" $i "*) s+=1 ;;
        *)        s+=0 ;;
        esac
    done
    echo "$s"
}

# ------------------------------------------------------------------
auto_tests() {

head1 "命令行约束"

run_case "--device virtio-net-pci 必须指定 netdev=" \
    "$VMM" --mode linux --netdev tap,id=n0,ifname=t0 --device virtio-net-pci \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "--device virtio-net-pci: missing property 'netdev'"
expect_not "KVM API"
end_case

run_case "mac= 不能是组播地址" \
    "$VMM" --mode linux --netdev tap,id=n0,ifname=t0 \
    --device virtio-net-pci,netdev=n0,mac=01:00:5e:00:00:01 \
    --initrd "$ROOT/Makefile" "$ROOT/Makefile"
expect_rc 1
expect_has "mac '01:00:5e:00:00:01' is a multicast address"
expect_not "KVM API"
end_case

run_case "--device help 列出 virtio-net-pci" "$VMM" --device help
expect_rc 0
expect_re '^  virtio-net-pci +virtio NIC'
end_case

guest_tests
}

guest_tests() {
if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
if ! unshare -rn true 2>/dev/null; then
    skip_case "guest 网络用例" "unprivileged user namespaces are disabled (sysctl kernel.unprivileged_userns_clone / user.max_user_namespaces)"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}

head1 "virtio-net 在真实 guest 里收发（unshare -rn，TAP $HOST_IP <-> guest $GUEST_IP）"
netns_boot main

check_case "驱动探测：virtio_net 绑定，MAC 来自 mac=，协商到设备提供的全部 feature"
expect_has "GUEST-RC-0"
expect_has "DRV-virtio_net"
expect_has "MAC-$GUEST_MAC"
expect_has "CARRIER-1"
expect_same "negotiated features" "$(printf '%s\n' "$CUR_OUT" | grep -ao 'FEAT-[01-]*[A-Z]*' | tail -n1 | cut -c6-)" "$(negotiated_string)"
end_case

check_case "guest 和 host 互相 ping 通"
expect_has "3 packets transmitted, 3 packets received, 0% packet loss"
expect_re "^3 packets transmitted, 3 received, 0% packet loss"
end_case

check_case "host -> guest TCP：64 MiB 随机数据，guest 端哈希与 host 一致"
expect_same "sha256" "$(field DOWN-)" "$(field blob_sha256=)"
end_case

check_case "guest -> host TCP：${UPLOAD_MIB} MiB 随机数据，host 端哈希与 guest 一致"
expect_has "NC-RC-0"
expect_has "HOST upload bytes=$((UPLOAD_MIB << 20)) "
expect_same "sha256" "$(field UPSRC-)" "$(field "upload bytes=$((UPLOAD_MIB << 20)) sha256=")"
end_case

# 哈希一致还不够：校验和错的段被对端丢弃后发送方会重传，数据最后照样完整
# 到达。所以两端的 TCP 校验和错误计数都必须是 0；GSO 帧数大于 0 说明两个
# 方向的大帧确实整帧经过了网络头，而不是被 TAP 或 guest 先切成了小帧
local gso_rx gso_tx
gso_rx="$(stat_field 'netdev n0: gso frames' 6)"
gso_tx="$(stat_field 'netdev n0: gso frames' 8)"
check_case "offload：两个方向都走了 GSO（rx $gso_rx, tx $gso_tx 帧），host 和 guest 的 TCP 校验和错误都为 0"
expect_test "want gso frames rx > 0" "${gso_rx:-0}" -gt 0
expect_test "want gso frames tx > 0" "${gso_tx:-0}" -gt 0
expect_same "host InCsumErrors" "$(field HOST-TCP-CSUM-ERRORS-)" 0
expect_same "guest InCsumErrors" "$(field GUEST-TCP-CSUM-ERRORS-)" 0
end_case

# 不是 promisc 时，发往别人 MAC 的帧在设备里就被丢掉，guest 的 rx_packets
# 只多出 ping 那一帧和零星的组播（host 侧 IPv6 的 ND/MLD）；promisc 之后
# 同样的帧全部到达 guest。设备丢掉的帧记在 netdev 的 "dropped by the NIC"
local filtered promisc nic_drop
filtered="$(printf '%s\n' "$BOOT_OUT" | grep -ao 'FILTERED-[0-9]*' | tail -n1 | cut -c10-)"
promisc="$(printf '%s\n' "$BOOT_OUT" | grep -ao 'PROMISC-[0-9]*' | tail -n1 | cut -c9-)"
nic_drop="$(stat_field 'netdev n0: rx .* dropped by the NIC' 6)"
check_case "接收过滤：$FILTER_PKTS 个发往别人 MAC 的帧被设备丢掉（guest 多收 $filtered 帧，设备丢 $nic_drop 帧），promisc 之后全部收到（多收 $promisc 帧）"
expect_test "MARK ping after the first round" "$(printf '%s\n' "$CUR_OUT" | grep -c '^MARK-ok')" -ge 2
expect_test "want fewer than $((FILTER_PKTS / 2)) frames past the filter" "${filtered:-$FILTER_PKTS}" -lt $((FILTER_PKTS / 2))
expect_test "want at least $FILTER_PKTS frames dropped by the NIC" "${nic_drop:-0}" -ge "$FILTER_PKTS"
expect_test "want at least $FILTER_PKTS frames in promisc mode" "${promisc:-0}" -ge "$FILTER_PKTS"
end_case

# 驱动经控制队列发 MAC_ADDR_SET；设备没更新自己的地址的话，发往新 MAC 的
# 帧会被接收过滤丢掉（此时不是 promisc）
check_case "运行中改 MAC：host 按新 MAC $NEW_MAC 发的 ping 得到应答"
expect_has "MACSET-$NEW_MAC"
expect_re "^NEWMAC 3 packets transmitted, 3 received, 0% packet loss"
end_case

# guest 的网卡 up 之后驱动消费环里的帧、补充 buffer 并 kick，设备让后端
# 恢复读 TAP。up 之后 host 再 ping 一次：TAP 里的帧按顺序处理，应答回来时
# 洪泛的帧一定都已经交给 guest 并计数。判据是 增量 >= 发出数 - host 侧丢包
# 数（见 HOSTDROP_PY），增量可以略多（ping 和同时段的其它流量）。设备在环
# 满时如果不返回 FULL 而是悄悄丢帧，增量会少于这个下限；恢复的 kick 丢了的
# 话，后端一直暂停，ping 收不到应答。后端的暂停次数必须大于 0：否则环从没
# 满过，没有测到流控
local rxb rxa pauses hostdrop
rxb="$(printf '%s\n' "$BOOT_OUT" | grep -ao 'FLOOD-RXB-[0-9][0-9]*' | tail -n1 | cut -c11-)"
rxa="$(printf '%s\n' "$BOOT_OUT" | grep -ao 'FLOOD-RXA-[0-9][0-9]*' | tail -n1 | cut -c11-)"
pauses="$(stat_field 'netdev n0: rx .* pauses' 11)"
hostdrop="$(printf '%s\n' "$BOOT_OUT" | grep -ao 'HOSTDROP-[0-9][0-9]*' | tail -n1 | cut -c10-)"
check_case "guest 网卡 down 时 host 发 $FLOOD_PKTS 个 UDP 包：后端因环满暂停（$pauses 次），up 之后除 host 内核丢的 ${hostdrop:-?} 个外 guest 一个不少地收到（$rxb -> $rxa）"
expect_has "FLOOD-SENT-$FLOOD_PKTS"
expect_re "^MARK-flood"
expect_test "want rx_packets to grow by at least $FLOOD_PKTS - ${hostdrop:-?} (dropped by the host kernel)" \
    -n "$rxb" -a -n "$rxa" -a -n "$hostdrop" -a $((${rxa:-0} - ${rxb:-0})) -ge $((FLOOD_PKTS - ${hostdrop:-0}))
expect_test "backend never paused: the RX ring did not fill, flow control was not exercised" "${pauses:-0}" -gt 0
end_case

check_case "中断：接收队列有自己的 MSI-X 向量，计数在涨"
expect_re "PCI-MSIX-[0-9:.]+ +[0-9]+-edge +virtio0-input\.0"
expect_re "virtio0-output\.0"
expect_test "want virtio0-input.0 interrupts > 0" "$(field IRQIN-)" -gt 0
end_case

head1 "guest 关掉 rx-gro-hw"
netns_boot offload

# 驱动把 rx-gro-hw 关掉时经控制队列发 GUEST_OFFLOADS_SET，去掉 TSO4/6、保留
# CSUM；设备跟着把 TAP 的 offload 设成只有 CSUM，host 内核之后把大段切成
# MTU 大小再交给 TAP，所以整次启动 rx 方向一个 GSO 帧都没有
check_case "TAP 不再交 GSO 帧（rx gso $(stat_field 'netdev n0: gso frames' 6)），下载照样完整，校验和没有错"
expect_has "GUEST-RC-0"
expect_has "rx-gro-hw: off"
expect_same "gso frames rx" "$(stat_field 'netdev n0: gso frames' 6)" 0
expect_same "sha256" "$(field DOWN-)" "$(field blob_sha256=)"
expect_same "host InCsumErrors" "$(field HOST-TCP-CSUM-ERRORS-)" 0
expect_same "guest InCsumErrors" "$(field GUEST-TCP-CSUM-ERRORS-)" 0
end_case

head1 "整机复位（--kernel-irqchip split）"
netns_boot reset

check_case "reboot -f 之后 MAC 回到 mac= 的值，驱动重新协商，收发照常"
expect_has "GUEST-RC-0"
expect_same "sha256 before reset" "$(field DOWN1-)" "$(field blob_sha256=)"
expect_has "MAC2-$GUEST_MAC"
expect_same "sha256 after reset" "$(field DOWN2-)" "$(field blob_sha256=)"
expect_has "3 packets transmitted, 3 packets received, 0% packet loss"
expect_re "virtio0-input\.0"
expect_not "needs reset"
end_case
}

manual_guide() {
guide "和 e1000 比较每帧的 exit 次数和吞吐（Arch guest，iperf3）" \
"python3 tests/net_iperf.py --help" \
"同一镜像分别挂 e1000 和 virtio-net-pci，跑 iperf3 TCP 两个方向和 UDP 小包，
按 VMM 的 --exit-stats 算每帧的 exit 次数"
}

main() {
    local mode="${1:-all}"

    case "$mode" in
    --in-netns) in_netns "$2"; return ;;
    -m|--manual) manual_guide; return 0 ;;
    -a|--auto)   ;;
    all|"")      ;;
    *) echo "用法: $0 [-a 只跑自动 | -m 只看人工指引]"; return 2 ;;
    esac

    need_kvm
    need_build
    auto_tests

    local rc=0
    summary || rc=1

    if [ "$mode" != "-a" ] && [ "$mode" != "--auto" ]; then
        manual_guide
    fi
    return $rc
}

main "$@"
