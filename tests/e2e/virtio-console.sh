#!/usr/bin/env bash
# tests/e2e/virtio-console.sh — virtio-serial 上的 virtconsole 和命名端口：hvc0 控制台与终端尺寸、unix socket 双向传输和断开、monitor 热插拔、Arch 的 getty 与 udev 链接
#
#   virtio-serial 设备（PCI 和 MMIO）上挂 virtconsole / virtserialport，
#   没改过的 Linux virtio_console 驱动：
#     console=hvc0 时 shell 跑在 virtconsole 上，交互经 stdio chardev
#     host 终端改尺寸，guest 的 stty size 跟着变：MULTIPORT 时经控制队列
#       的 RESIZE 消息，multiport=off 时经配置空间 + 配置变更中断
#     命名端口接 host 的 unix socket：两个方向传随机数据比对哈希；host 断开
#       后 guest 读到 EOF；host 重新连上照样收发
#     console 端口的对端连着却不读：输出丢掉，guest 不停下来等
#     monitor 的 chardev-add / device_add 运行时加端口，guest 出现新节点，
#       名字正确、数据能收；reboot -f 后重新握手，端口还在；device_del 后
#       节点消失，同一个端口号可以再加
#     Arch Linux（有镜像时）：getty 在 hvc0 上登录，udev 给命名端口建
#       /dev/virtio-ports/<名字>，热插拔时链接出现和消失
#
# 用法：
#   ./tests/e2e/virtio-console.sh       全部
#   ./tests/e2e/virtio-console.sh -a    只跑自动用例
#   ./tests/e2e/virtio-console.sh -m    只看人工指引
#
# 控制消息的顺序、合并与清除、控制 buffer 不够长、输入闸门、写一半的续写、
# 复位后重新通告由单元测试 virtio_serial_test 验证；socket 的暂停、断开时
# 先交完暂存再报 CLOSED、stdio 的 Ctrl-A x 由 chardev_test 验证。
#
# initramfs 里没有 udev，命名端口只能在 /sys/class/virtio-ports/*/name 看到；
# /dev/virtio-ports/<名字> 只在 Arch 用例里检查。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
BOOT_TIMEOUT=150

PEER="python3 $ROOT/tests/vport_peer.py --timeout 60"
CLIENT="python3 $ROOT/tests/monitor_client.py --timeout 10"
IMG="${ARCH_IMAGE:-$ROOT/arch-image}"
XFER=4194304
# 内核命令行：只要 hvc0 一个控制台，initramfs 的 shell 和内核日志都在它上面
HVC_CMDLINE="console=hvc0 reboot=k panic=-1"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# guest 输出里 TAG-<64 位十六进制> 的那个哈希；取不到时返回一个必然对不上的词
sha_tag() {
    local v
    v="$(printf '%s\n' "$CUR_OUT" | tr -d '\r' | sed -n "s/^$1-\([0-9a-f]\{64\}\).*/\1/p" | head -1)"
    echo "${v:-guest-reported-no-sha}"
}

# 列出 guest 看到的端口：PORT<$1>-<节点>-<名字>
ports_cmd() {
    echo "for p in /sys/class/virtio-ports/*; do echo PORT$1-\${p##*/}-\$(cat \$p/name); done"
}

# guest 里等端口号为 $1 的节点出现（$2=1）或消失（$2=0），再报结果。
# 设备发出 PORT_ADD/REMOVE 之后，驱动在工作队列里建删节点，没有能在
# shell 里等的事件；上限 10 秒只兜底消息丢失
wait_port_cmd() {
    local cond="-e"
    [ "$2" = 0 ] && cond="! -e"
    echo "for i in \$(seq 100); do set -- /sys/class/virtio-ports/vport*p$1; [ $cond \"\$1\" ] && break; sleep 0.1; done; set -- /sys/class/virtio-ports/vport*p$1; [ -e \"\$1\" ] && echo NODE$1-\$(cat \$1/name) || echo NODE$1-none"
}

# guest 里等端口 $1 的 host 一端连上：没连上时 Linux 的 read 直接返回 0
# （drivers/char/virtio_console.c 的 port_fops_read），先打开端口就读到 EOF。
# 驱动只在 debugfs 里报这个状态，没有能在 shell 里等的事件；上限 10 秒
# 只兜底 PORT_OPEN 消息丢失
host_conn_cmd() {
    echo "f=/sys/kernel/debug/virtio-ports/vport0p$1; for i in \$(seq 100); do grep -q 'host_connected: 1' \$f && break; sleep 0.1; done; echo P$1-\$(grep host_connected \$f | tr -d ' ')"
}

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

local K=(--initrd "$INITRD" "$VMLINUX")

run_case "socket chardev 必须显式写 server=on,wait=off" \
    "$VMM" --mode linux --chardev socket,id=a,path="$WORK/x.sock" "${K[@]}"
expect_rc 1
expect_has "server=on,wait=off must be given"
end_case

run_case "stdio chardev 只有一个" \
    "$VMM" --mode linux --chardev stdio,id=a --chardev stdio,id=b "${K[@]}"
expect_rc 1
expect_has "there is only one stdio chardev"
end_case

run_case "端口 0 留给 virtconsole，端口号小于 max_ports" \
    "$VMM" --mode linux --device virtio-serial-pci,max_ports=4 --device virtserialport,nr=0 "${K[@]}"
expect_rc 1
expect_has "port 0 is reserved for virtconsole"
end_case

run_case "max_ports 最多 15：virtio PCI 最多 32 个队列，每个端口占两个，控制队列占两个" \
    "$VMM" --mode linux --device virtio-serial-pci,max_ports=16 "${K[@]}"
expect_rc 1
expect_has "property 'max_ports' must be an integer in 1..15"
end_case

run_case "multiport=off 只有端口 0" \
    "$VMM" --mode linux --device virtio-serial-pci,multiport=off --device virtserialport "${K[@]}"
expect_rc 1
expect_has "multiport=off allows only port 0"
end_case

run_case "端口名不能重复、不能含 '/'（guest 用它当 /dev/virtio-ports 下的文件名）" \
    "$VMM" --mode linux --device virtio-serial-pci --device virtserialport,name=a --device virtserialport,name=a "${K[@]}"
expect_rc 1
expect_has "port name 'a' is already in use"
end_case

run_case "端口名不能含 '/'" \
    "$VMM" --mode linux --device virtio-serial-pci --device virtserialport,name=a/b "${K[@]}"
expect_rc 1
expect_has "name must be 1 to 255 bytes without '/'"
end_case

run_case "端口要有所属的 virtio-serial；有几个时 bus= 必须指明" \
    "$VMM" --mode linux --device virtio-serial-pci,id=a --device virtio-serial-pci,id=b --device virtserialport "${K[@]}"
expect_rc 1
expect_has "there are several virtio-serial devices, bus= must name one"
end_case

run_case "一个 chardev 只能接一个前端" \
    "$VMM" --mode linux --chardev stdio,id=c --device virtio-serial-pci \
        --device virtconsole,chardev=c --device virtconsole,chardev=c "${K[@]}"
expect_rc 1
expect_has "chardev 'c' is already used by --device virtconsole,chardev=c"
end_case

run_case "设备 id 全局唯一" \
    "$VMM" --mode linux --device virtio-serial-pci,id=x --device virtio-rng-pci,id=x "${K[@]}"
expect_rc 1
expect_has "duplicate id 'x'"
end_case
}

# ------------------------------------------------------------------
# $1 multiport=on|off。VMM 跑在 guest_shell 开的伪终端上，host 命令拿
# VMM_TTY 改它的尺寸，VMM 收到 SIGWINCH 后把新尺寸交给 guest
console_case() {
local mp="$1" how
how="控制队列的 RESIZE 消息"
[ "$mp" = off ] && how="配置空间和配置变更中断"
boot_case "console=hvc0（multiport=$mp）：shell 跑在 virtconsole 上，host 终端改尺寸经$how 到 guest" \
    --pty \
    --cmd "sed 's/^/CONS /' /proc/consoles; echo SIZE0-\$(stty size | tr ' ' x)" \
    --host 'stty -F "$VMM_TTY" rows 33 cols 101' \
    --cmd "for i in \$(seq 50); do [ \"\$(stty size)\" = '33 101' ] && break; sleep 0.1; done; echo SIZE1-\$(stty size | tr ' ' x)" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --chardev stdio,id=con \
       --device virtio-serial-pci,multiport="$mp" --device virtconsole,chardev=con \
       --cmdline "$HVC_CMDLINE" --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_re '^CONS hvc0 .*\(EC'
expect_not "CONS ttyS0"
# guest_shell 开伪终端时设的初始尺寸
expect_has "SIZE0-24x80"
expect_has "SIZE1-33x101"
expect_not "Kernel panic"
end_case
}

# ------------------------------------------------------------------
# $1 pci|mmio。端口 1 接 unix socket、名为 data；端口 2 没有 chardev，只看名字。
# 对端在后台连上就开始发，guest 等到看见 host 连上之后再打开端口；对端收满
# guest 发的数据后打印结果、断开，guest 的 cat 随之读到 EOF
data_case() {
local t="$1" sock="$WORK/data-$1.sock" up_sha
head -c "$XFER" /dev/urandom > "$WORK/down"
echo "again-$t" > "$WORK/again"
rm -f "$WORK/up"
boot_case "命名端口接 unix socket（virtio-serial-$t）：双向传输、host 断开时 guest 读到 EOF、重连" \
    --cmd "$(ports_cmd 1)" \
    --cmd "mount -t debugfs none /sys/kernel/debug; dd if=/dev/urandom of=/tmp/up bs=64k count=$((XFER / 65536)) 2>/dev/null; echo UPSRC-\$(sha256sum < /tmp/up | cut -c1-64)" \
    --host "$PEER $sock --send $WORK/down --recv $WORK/up --recv-bytes $XFER > $WORK/peer.log 2>&1 &" \
    --cmd "$(host_conn_cmd 1)" \
    --cmd "head -c $XFER /dev/vport0p1 > /tmp/down; cat /tmp/up > /dev/vport0p1; echo DOWN-\$(sha256sum < /tmp/down | cut -c1-64)" \
    --cmd "cat /dev/vport0p1; echo EOF-RC-\$?" \
    --host "cat $WORK/peer.log" \
    --host "$PEER $sock --send $WORK/again" \
    --cmd "$(host_conn_cmd 1)" \
    --cmd "cat /dev/vport0p1 | sed 's/^/READ /'; echo EOF2-RC-\$?" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M \
       --chardev socket,id=s1,path="$sock",server=on,wait=off \
       --device virtio-serial-"$t" --device virtserialport,chardev=s1,name=data \
       --device virtserialport,name=nohost --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "PORT1-vport0p1-data"
expect_has "PORT1-vport0p2-nohost"
expect_has "P1-host_connected:1"
expect_has "PEER-SENT $XFER"
expect_has "PEER-RECV $XFER"
check "host -> guest: the guest read what the host sent" \
    test "$(sha_tag DOWN)" = "$(sha_of "$WORK/down")"
up_sha="$(sha_of "$WORK/up" 2>/dev/null)"
check "guest -> host: the host received what the guest wrote" \
    test "$(sha_tag UPSRC)" = "${up_sha:-none}"
expect_has "EOF-RC-0"
expect_has "READ again-$t"
expect_has "EOF2-RC-0"
expect_not "Kernel panic"
end_case
}

# ------------------------------------------------------------------
# hvc 驱动送出输出时拿着自旋锁忙等 buffer 被用掉，设备如果等对端来读，这个
# vCPU 就再也不往下走，后面的 echo 不会出现
stalled_console_case() {
local sock="$WORK/stall.sock" mon="$WORK/stall-mon.sock"
boot_case "console 端口的对端连着却不读：发送缓冲满了之后输出丢掉，guest 继续运行" \
    --cmd "mount -t debugfs none /sys/kernel/debug" \
    --host "$PEER --timeout $BOOT_TIMEOUT $sock --stall > /dev/null 2>&1 &" \
    --cmd "$(host_conn_cmd 0)" \
    --cmd "head -c 262144 /dev/zero > /dev/hvc0; echo WROTE-RC-\$?" \
    --host "$CLIENT $mon 'info virtio-serial'" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --monitor "$mon" \
       --chardev socket,id=s0,path="$sock",server=on,wait=off \
       --device virtio-serial-pci --device virtconsole,chardev=s0 \
       --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "P0-host_connected:1"
expect_has "WROTE-RC-0"
expect_re "port 0 console .* tx [1-9][0-9]* tx-dropped [1-9]"
expect_not "Kernel panic"
end_case
}

# ------------------------------------------------------------------
hotplug_case() {
local mon="$WORK/mon.sock" hs="$WORK/h3.sock"
echo "hot-data" > "$WORK/hot"
boot_case "monitor 运行时加删端口：guest 节点出现和消失，reboot -f 后重新通告，端口号可以复用" \
    --cmd "$(ports_cmd 1)" \
    --host "$CLIENT $mon 'chardev-add socket,id=h3,path=$hs,server=on,wait=off' 'device_add virtserialport,id=p3,bus=vs0.0,nr=3,name=hot3,chardev=h3' 'device_add virtserialport,id=p3x,nr=3' 'device_add e1000,id=n9' 'chardev-remove h3' 'device_del vs0' 'chardev-add socket,id=bad,path=$WORK/bad.sock' 'info virtio-serial' 'info chardev'" \
    --cmd "$(wait_port_cmd 3 1)" \
    --host "$PEER $hs --send $WORK/hot" \
    --cmd "mount -t debugfs none /sys/kernel/debug; $(host_conn_cmd 3)" \
    --cmd "cat /dev/vport0p3 | sed 's/^/HOTREAD /'" \
    --cmd 'reboot -f' \
    --cmd "$(ports_cmd 2)" \
    --host "$CLIENT $mon 'device_del p3' 'device_del p3' 'chardev-remove h3' 'info chardev'" \
    --cmd "$(wait_port_cmd 3 0)" \
    --host "$CLIENT $mon 'device_add virtserialport,id=p3b,nr=3,name=again3'" \
    --cmd "$(wait_port_cmd 3 1)" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem 256M --monitor "$mon" \
       --device virtio-serial-pci,id=vs0 --device virtserialport,name=boot1 \
       --initrd "$INITRD" "$VMLINUX"
expect_rc 0
expect_has "PORT1-vport0p1-boot1"
expect_has "NODE3-hot3"
expect_has "HOTREAD hot-data"
# 重启后设备重新通告所有端口，包括运行时加的
expect_has "PORT2-vport0p1-boot1"
expect_has "PORT2-vport0p3-hot3"
expect_has "NODE3-none"
expect_has "NODE3-again3"
expect_has "ERR virtio-serial-pci: port nr=3 is already in use"
expect_has "ERR device_add e1000,id=n9: 'e1000' does not support hotplug"
expect_has "is busy (used by"
# 解析失败的具体原因进了 ERR 回复，不只在 VMM 的日志里
expect_re "^ERR chardev-add socket,id=bad,.*server=on,wait=off must be given"
expect_has "does not support hot-unplug"
expect_has "ERR device 'p3' not found"
expect_not "Kernel panic"
end_case
}

# ------------------------------------------------------------------
# guest 里等 /dev/virtio-ports/$1 出现（$2=1）或消失（$2=0）：名字随
# PORT_NAME 到达，udev 收到 change 事件才建链接。udevadm settle 不够：
# device_add 返回时内核可能还没收到 PORT_ADD，队列里还没有事件可等
wait_link_cmd() {
    local cond="-e"
    [ "$2" = 0 ] && cond="! -e"
    echo "l=/dev/virtio-ports/$1; for i in \$(seq 100); do [ $cond \$l ] && break; sleep 0.1; done; [ -e \$l ] && echo LINK-$1-\$(readlink \$l) || echo LINK-$1-none"
}

arch_case() {
local f disk uuid mon hs
for f in disk.img vmlinuz-linux initramfs-linux.img; do
    if [ ! -f "$IMG/$f" ]; then
        skip_case "Arch Linux：getty 在 hvc0 上、udev 建 /dev/virtio-ports 链接" \
            "$IMG/$f missing: run tools/build_arch_image.sh (needs network) or set ARCH_IMAGE=/path"
        return
    fi
done
# 副本放 build/ 而不是 /tmp：常见发行版的 /tmp 是 tmpfs，盘会吃掉内存
mkdir -p "$ROOT/build"
disk="$(mktemp -d "$ROOT/build/virtio-console.XXXXXX")"
# 双引号：trap 设置时就展开，EXIT 时 disk 这个局部变量已经不在作用域里
trap "rm -rf '$WORK' '$disk'" EXIT
mon="$disk/mon.sock"
hs="$disk/h2.sock"
cp --sparse=always "$IMG/disk.img" "$disk/disk.img"
uuid="$(blkid -p -o value -s UUID "$disk/disk.img")"
echo "hello-arch" > "$WORK/hello"
boot_case "Arch Linux：getty 在 hvc0 上登录，udev 按端口名建 /dev/virtio-ports 链接，热插拔时链接出现和消失" \
    --login root \
    --cmd "sed 's/^/CONS /' /proc/consoles; echo DEVLINKS; ls /dev/virtio-ports" \
    --host "$CLIENT $mon 'chardev-add socket,id=h2,path=$hs,server=on,wait=off' 'device_add virtserialport,id=p2,chardev=h2,name=org.test.hot'" \
    --cmd "$(wait_link_cmd org.test.hot 1)" \
    --host "$PEER $hs --send $WORK/hello" \
    --cmd "$(host_conn_cmd 2)" \
    --cmd "cat /dev/virtio-ports/org.test.hot | sed 's/^/HOTREAD /'" \
    --host "$CLIENT $mon 'device_del p2'" \
    --cmd "$(wait_link_cmd org.test.hot 0)" \
    --stop "exec systemctl poweroff" \
    -- "$VMM" --mode linux --smp 2 --mem 1G --monitor "$mon" \
       --device ahci,drive=d0 --drive id=d0,file="$disk/disk.img" \
       --chardev stdio,id=con --device virtio-serial-pci,id=vs0 \
       --device virtconsole,chardev=con --device virtserialport,name=org.test.boot \
       --initrd "$IMG/initramfs-linux.img" --cmdline "console=hvc0 root=UUID=$uuid rw" \
       "$IMG/vmlinuz-linux"
expect_rc 0
expect_re "^Arch Linux [^ ]+ \(hvc0\)"
expect_re '^CONS hvc0 .*\(EC'
expect_has "org.test.boot"
expect_has "LINK-org.test.hot-../vport0p2"
expect_has "HOTREAD hello-arch"
expect_has "LINK-org.test.hot-none"
end_case
rm -rf "$disk"
}

# ------------------------------------------------------------------
auto_tests() {
cmdline_tests

head1 "guest"
if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
if ! initrd_ready "$INITRD"; then
    skip_case "guest 用例" "cannot build the initramfs (tools/build_initramfs.sh)"
    return
fi

console_case on
console_case off
data_case pci
data_case mmio
stalled_console_case
hotplug_case

head1 "发行版"
arch_case
}

# ------------------------------------------------------------------
manual_guide() {
guide "在自己的终端里用 hvc0 当控制台，拖动窗口改尺寸" \
"build/vmm --mode linux --mem 256M --chardev stdio,id=con \\
  --device virtio-serial-pci --device virtconsole,chardev=con \\
  --cmdline 'console=hvc0' --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
# guest 里：
stty size; vi /etc/profile" \
"内核日志和 shell 都在 hvc0 上；拖动终端窗口之后 stty size 立刻是新的行列数，
vi 按新尺寸重画。Ctrl-A x 退出。"
}

suite_main "$@"
