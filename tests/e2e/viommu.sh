#!/usr/bin/env bash
# tests/e2e/viommu.sh — virtio-iommu：guest 从 VIOT 找到它，edu、AHCI、e1000 的 DMA 按 guest 的映射翻译，没有映射的访问被拒绝并报告给 guest
#
# 用法：./tests/e2e/viommu.sh [-a|-m]
#
# edu 的驱动在 host 上对着本项目钉住的内核现场编译。要让设备访问一个驱动没有给它的地址，guest
# 里的脚本绕过驱动，直接写 edu 的 DMA 寄存器：对 IOMMU 来说这就是一个出错的或者被人利用的设备。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

RUNNER="$ROOT/tools/guest_run/guest_run.py"
W="$ROOT/build/viommu-test"
P="$W/programs"
HOST_IP=192.168.77.1
GUEST_IP=192.168.77.2

# start_guest NAME 选项... -- 命令...：结果在 $W/NAME，输出和退出码也留在里面
start_guest() {
    local name="$1"
    shift
    python3 "$RUNNER" --kernel "$KDIR" --programs "$P" --results "$W/$name" --timeout 60 \
        --device virtio-iommu-pci "$@" > "$W/$name.out" 2>&1 </dev/null
    echo "rc=$?" >> "$W/$name.out"
}

# 给 run_case 用。show NAME：那个 guest 的全部输出，退出码照旧。part NAME TAG：它在 begin TAG 和下一
# 个 begin 之间的输出
show() { sed '$d' "$1.out"; exit "$(sed -n 's/^rc=//p' "$1.out")"; }
part() { sed -n "/^begin $2\$/,/^begin /p" "$1/output.log" | grep -v '^begin '; }
export -f show part

# 编译 edu 驱动。源文件复制一份，仓库里不留下目标文件
build_edu() {
    local obj="$W/edu"
    mkdir -p "$obj"
    cp "$ROOT"/tools/guest/edu/*.[ch] "$ROOT/tools/guest/edu/Makefile" \
        "$ROOT/include/devices/pci/edu_regs.h" "$obj/"
    make -C "$(readlink -f "$KDIR/source")" O="$KDIR" M="$obj" modules &&
        ${CC:-cc} -static -O2 -o "$P/eductl" "$obj/eductl.c" && cp "$obj/edu.ko" "$P/"
}

write_programs() {
cat > "$P/common.sh" <<'EOF'
begin() { echo "begin $1"; }
# bdf ID：vendor:device 是它的 PCI 设备在哪
bdf() {
    for d in /sys/bus/pci/devices/*; do
        [ "$(cat $d/vendor):$(cat $d/device)" = "$1" ] && basename $d
    done
}
selftest() { ./eductl selftest $1 | cut -d' ' -f1-4; }
domain() { cat /sys/bus/pci/devices/$1/iommu_group/type; }
# 关机前让设备 $1 离开它的驱动和 DMA-FQ 域。没有为端点建 device link 的内核先复位 virtio-iommu，然后
# 才停网卡和磁盘（驱动里的修复叫 iommu/virtio: Add device links for endpoints），于是：
#   驱动这时归还 DMA 映射全部失败，每个 buffer 一条 WARNING；
#   DMA-FQ 域撤销映射时只把请求放进队列，由定时器稍后统一等回应，定时器在复位之后才到就永远等不到，
#   guest 关不了机。
# 换掉域时内核会等完队列里的请求，并且停掉旧域的定时器
retire() {
    echo $1 > /sys/bus/pci/devices/$1/driver/unbind
    echo DMA > /sys/bus/pci/devices/$1/iommu_group/type || echo "the domain of $1 is still in use"
}

E=$(bdf 0x1234:0x0003)
[ -n "$E" ] && BAR=$(cut -d' ' -f1 /sys/bus/pci/devices/$E/resource | head -n 1)
rd() { devmem $((BAR + $1)) 32; }
wr() { devmem $((BAR + $1)) 32 $2; }

# dma ADDR LEN in|out：命令 edu 在 ADDR 和它自己的缓冲区之间搬 LEN 字节，in 是读内存。打印结果，2
# 是总线错误
dma() {
    wr 0x20 $(($1 & 0xffffffff)); wr 0x24 $(($1 >> 32)); wr 0x28 0; wr 0x2c $2
    wr 0x30 $([ $3 = in ] && echo 1 || echo 3)
    while [ $(($(rd 0x30) & 1)) = 1 ]; do :; done
    echo "$(rd 0x34)"
}
dma_address() { echo $(($(rd 0x20) | $(rd 0x24) << 32)); }

# 这个地址在不在 guest 的内存里
is_ram() {
    sed -n 's/^\([0-9a-f]*\)-\([0-9a-f]*\) : System RAM/0x\1 0x\2/p' /proc/iomem |
    while read -r a b; do [ $1 -ge $((a)) ] && [ $1 -le $((b)) ] && echo RAM; done
}
# 内容已知的一处 guest 内存：RSDP，开头是 "RSD " = 0x20445352
RSDP=0xe0000
faults() { dmesg | sed -n 's/.*virtio_iommu [^:]*: \(.* fault from .*\)/\1/p'; }
# 映射被撤销、驱动离开之后，让设备还能发起访问
bus_master_on() {
    c=$(od -An -tu2 -j4 -N2 /sys/bus/pci/devices/$E/config)
    printf "\\$(printf %o $(((c | 4) & 255)))" |
        dd of=/sys/bus/pci/devices/$E/config bs=1 seek=4 conv=notrunc 2>/dev/null
}
EOF

cat > "$P/edu.sh" <<'EOF'
#!/bin/sh
. ./common.sh
begin probe
dmesg | sed -n 's/.*virtio_iommu [^:]*: //p'
for d in /sys/bus/pci/devices/*; do
    [ -e $d/iommu_group ] && echo "$(ls $d/iommu_group/devices | wc -l) $(cat $d/iommu_group/type)"
done | sort | uniq -c | sed 's/^ *//'
begin translated
insmod ./edu.ko || exit 99
selftest 5
A=$(dma_address)
[ -z "$(is_ram $A)" ] && echo "the address the driver gave the device is not memory"
[ $((A & 0xfff)) = 0 ] && echo "a whole page"
grun-sync mapped
begin refused
wr 0x1000 0x12345678
dma $RSDP 16 in
rd 0x1000
dma $RSDP 16 out
dma $((A + 0x1000)) 16 in
dma $((A - 16)) 16 out
faults | sed "s/$(printf %x $((A + 0x1000)))/PAGE-AFTER/;s/$(printf %x $((A - 16)))/BYTES-BEFORE/"
begin works
selftest 1
begin revoked
rmmod edu
bus_master_on
dma $A 16 out
faults | tail -n 1 | sed "s/$(printf %x $A)/OLD-ADDRESS/"
begin cycles
for i in $(seq 20); do
    insmod ./edu.ko && ./eductl selftest 1 > /dev/null || echo "round $i failed"
    rmmod edu
done
grun-sync unloaded
begin end
EOF

cat > "$P/identity.sh" <<'EOF'
#!/bin/sh
. ./common.sh
begin identity
domain $E
insmod ./edu.ko || exit 99
selftest 1
is_ram $(dma_address)
wr 0x1000 0
dma $RSDP 16 in
rd 0x1000
faults
grun-sync mapped
begin end
EOF

cat > "$P/disk.sh" <<'EOF'
#!/bin/sh
. ./common.sh
begin disk
domain $(bdf 0x1234:0x0003)
dd if=/dev/sda of=/dev/sda bs=1M count=8 seek=8 iflag=direct oflag=direct 2>/dev/null; echo "$?"
dd if=/dev/sda bs=4k skip=2048 count=2048 2>/dev/null | sha256sum | cut -d' ' -f1
retire $(bdf 0x1234:0x0003)
faults
begin end
EOF

cat > "$P/net.sh" <<'EOF'
#!/bin/sh
. ./common.sh
begin net
domain $(bdf 0x8086:0x100e)
ip link set eth0 up; ip addr add $1/24 dev eth0
until [ "$(cat /sys/class/net/eth0/carrier)" = 1 ]; do sleep 0.05; done
wget -q -O - http://$2:8080/blob | sha256sum | cut -d' ' -f1
head -c 4194304 /dev/urandom > /run/up; sha256sum /run/up | cut -d' ' -f1
nc $2 9000 < /run/up
retire $(bdf 0x8086:0x100e)
faults
begin end
EOF
chmod +x "$P"/*.sh
}

# 在新的 user + net namespace 里执行：建 TAP，起对端，跑 net guest
in_netns() {
    local peer_out ready up
    ip link set lo up && ip tuntap add dev tap0 mode tap && ip link set tap0 up &&
        ip addr add "$HOST_IP/24" dev tap0 || return 1
    coproc PEER { exec python3 -u "$ROOT/tests/net_peer.py" --addr "$HOST_IP" --timeout 60; }
    exec {peer_out}<&"${PEER[0]}"
    read -r -t 60 -u "$peer_out" ready || return 1
    echo "$ready" > "$W/peer.txt"
    start_guest net --netdev tap,id=n0,ifname=tap0 --device e1000,netdev=n0 \
        -- ./net.sh "$GUEST_IP" "$HOST_IP"
    read -r -t 30 -u "$peer_out" up && echo "$up" >> "$W/peer.txt"
}

auto_tests() {
if [ -z "${BZIMAGE:-}" ]; then
    skip_case "viommu" "no guest kernel, build one with tools/build_guest_kernel.sh"
    return
fi
export KDIR
KDIR="$(cd "$(dirname "$BZIMAGE")/../../.." && pwd)"
rm -rf -- "$W"
mkdir -p "$P"
build_edu > "$W/build.log" 2>&1
run_case "the edu driver compiles for the guest kernel" tail -n 20 "$W/build.log"
check "no edu.ko" [ -f "$P/edu.ko" ]
end_case
[ -f "$P/edu.ko" ] || return
write_programs
printf 'mapped info iommu\nunloaded info iommu\n' > "$W/edu.events"
printf 'mapped info iommu\n' > "$W/identity.events"
head -c 8M /dev/urandom > "$W/disk.img"
truncate -s 16M "$W/disk.img"

# iommu.strict=1：撤销映射立即送给设备，不攒到以后一起送
start_guest edu --events "$W/edu.events" --device edu --append iommu.strict=1 -- ./edu.sh &
start_guest identity --events "$W/identity.events" --device edu --append iommu.passthrough=1 \
    -- ./identity.sh &
start_guest disk --drive id=d0,file="$W/disk.img" --device ahci,drive=d0 -- ./disk.sh &
if unshare -rn true 2>/dev/null; then
    unshare -rn bash "$0" --in-netns > "$W/netns.out" 2>&1 &
fi
wait

# transcript 标题 GUEST TAG：那一段输出和标准输入逐行相同，同步点自己的提示行除外
transcript() {
    local title="$1" want
    want="$(cat)"
    run_case "$title" bash -c 'part "$1" "$2" | grep -v "^guest-run: "' - "$W/$2" "$3"
    check "$(diff <(echo "$want") <(printf '%s\n' "$CUR_OUT"))" [ "$CUR_OUT" = "$want" ]
    end_case
}

# finished GUEST：命令成功，内核没有报告。放在这个 guest 的最后，前面的用例先指出坏在哪一步
finished() {
    run_case "$1: the guest finished and its kernel printed no report" bash -c 'show "$1"' - "$W/$1"
    expect_rc 0
    expect_has "verdict=pass"
    end_case
}

head1 "the guest's mappings decide where the DMA goes"
transcript "the driver finds the IOMMU, every other PCI device is in a group of its own" \
    edu probe <<'EOF'
input address: 64 bits
page mask: 0xfffffffffffff000
5 1 DMA
EOF
transcript "edu works, the address it was given is an IOVA" edu translated <<'EOF'
selftest: 5 rounds ok
the address the driver gave the device is not memory
a whole page
EOF
transcript "a device that leaves its mapping is refused, the guest is told where and why" \
    edu refused <<'EOF'
0x00000002
0x12345678
0x00000002
0x00000002
0x00000002
page fault from EP 40 at 0xe0000 [R]
page fault from EP 40 at 0xe0000 [W]
page fault from EP 40 at 0xPAGE-AFTER [R]
page fault from EP 40 at 0xBYTES-BEFORE [W]
EOF
transcript "the device goes on working after the refusals" edu works <<'EOF'
selftest: 1 rounds ok
EOF
transcript "unloading the driver takes the mapping away" edu revoked <<'EOF'
0x00000002
page fault from EP 40 at 0xOLD-ADDRESS [W]
EOF
run_case "the host sees one mapping while the driver is loaded, none after 20 more rounds" \
    sed -n 's/.* edu: domain [0-9]*, //p;s/^ *mappings/total/p' "$W/edu/monitor.log"
expect_line "1 mappings"
expect_line "0 mappings"
expect_line "total 1, faults 0, not reported to the guest 0"
expect_line "total 0, faults 5, not reported to the guest 0"
end_case
finished edu

head1 "without translation"
transcript "in an identity domain the device can read all of the guest" identity identity <<'EOF'
identity
selftest: 1 rounds ok
RAM
0x00000000
0x20445352
EOF
run_case "the host sees the domain" grep "edu:" "$W/identity/monitor.log"
expect_re 'edu: domain [0-9]+, bypass$'
end_case
finished identity

head1 "devices with a scatter list and with rings"
transcript "AHCI: 8 MiB copied from one half of the disk to the other" disk disk <<EOF
DMA-FQ
0
$(head -c 8M "$W/disk.img" | sha256sum | cut -d' ' -f1)
EOF
run_case "the copy on the host's side is the same" \
    cmp -n 8388608 -i 0:8388608 "$W/disk.img" "$W/disk.img"
expect_rc 0
end_case
finished disk
if [ ! -f "$W/peer.txt" ]; then
    skip_case "e1000 behind the IOMMU" "no network namespace: $(tail -n 1 "$W/netns.out" 2>/dev/null)"
    return
fi
run_case "e1000: a download and an upload arrive intact" bash -c 'part "$1" net' - "$W/net"
expect_line "DMA-FQ"
expect_line "$(grep -o 'sha256=[0-9a-f]*' "$W/peer.txt" | sed -n 's/sha256=//;1p')"
expect_line "$(grep -o 'sha256=[0-9a-f]*' "$W/peer.txt" | sed -n 's/sha256=//;2p')"
expect_not "fault"
end_case
finished net
}

manual_guide() {
guide "look at the mappings of a running guest" \
    "tools/guest_run/guest_run.py --device virtio-iommu-pci --device edu -- sh, then 'info iommu' in its monitor" \
    "one line per PCI device with its domain"
}

[ "${1:-}" = --in-netns ] && { in_netns; exit; }
suite_main "$@"
