#!/usr/bin/env bash
# tests/e2e/legacy-devices.sh — 里程碑 legacy-devices 的验收：传统设备的驱动探测
#
#   - 四个传统设备都被探测出来，而且一次超时都没有；guest 自报的
#     串口型号与中断计数也对得上
#   - PIO trace 的结构：PIT 不落用户态、0x87 读回 0xFF、S5 分两次写
#   - 串口输入：远长于 FIFO 的命令完整到达 shell（FIFO 满时输入留在 chardev）
#   - 退出路径：reboot -f 走 i8042 的 0xFE 脉冲
#
# 这些断言都是“驱动探测走对了分支”的证据，配套 learning-note
# 《07. Linux 眼中的 PC 传统设备》。失败时先看 --trace-pio 的记录。
#
# 用法：
#   VMLINUX=/path/to/vmlinux ./tests/e2e/legacy-devices.sh        全部
#   VMLINUX=/path/to/vmlinux ./tests/e2e/legacy-devices.sh -a     只跑自动用例
#   ./tests/e2e/legacy-devices.sh -m                              只看人工指引
#
# 没设 VMLINUX 时全部 SKIP。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
VMLINUX="${VMLINUX:-}"
MEM=512M
# 串口输入用例的命令参数长度：远大于串口 FIFO，又在 guest 的单行上限之内
# （guest_shell.py 的 LINE_MAX_BYTES）
LONG_BYTES=900

TRACE=""
cleanup() { [ -n "$TRACE" ] && rm -f "$TRACE"; }
trap cleanup EXIT

# ------------------------------------------------------------------
auto_tests() {

if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "legacy-devices 全部用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}

head1 "设备探测的结论"

TRACE="$(mktemp -t mini-vmm-pio.XXXXXX)"

CUR_NAME="四个传统设备都被正确探测，且一次超时都没有"
printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
CUR_BAD=0
CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 90 \
    --cmd 'echo SER-$(sed -n "s/^0: uart:\([^ ]*\).*/\1/p" /proc/tty/driver/serial_8250)' \
    --cmd 'echo SER1-$(sed -n "s/^1: uart:\([^ ]*\).*/\1/p" /proc/tty/driver/serial_8250)' \
    --cmd 'echo SERIRQ-$(sed -n "s/^ *4: *\([0-9]*\).*/\1/p" /proc/interrupts)-END' \
    --cmd 'echo KBDIRQ-$(sed -n "s/^ *1: *\([0-9]*\).*/\1/p" /proc/interrupts)' \
    --cmd 'echo RTCIRQ-$(sed -n "s/^ *8: *\([0-9]*\).*/\1/p" /proc/interrupts)' \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem "$MEM" --trace-pio "$TRACE" \
          --initrd "$INITRD" "$VMLINUX" 2>&1)"
CUR_RC=$?
expect_rc 0

# 串口：ACPI 的 COM1 给出端口和 IRQ 4，autoconfig 认成 16550A。
# 行首是注册这个口的设备名（serial8250 平台设备或 ACPI 的 PNP0501 设备
# 00:00），取决于内核里两条探测路径谁先跑，不钉住。
expect_re "ttyS0 I/O:0x3f8 \(irq = 4, base_baud = 115200\) is a 16550A"
expect_has "SER-16550A"
# 另外三个 ISA 口没人应答，必须是 unknown 而不是被误认
expect_has "SER1-unknown"
expect_not "ttyS1 I/O:0x2f8"
# 8250 探测失败时的两条典型日志
expect_not "LSR safety check engaged"
expect_not "detected caps"

# i8042：KBD 口在，AUX 口不在，全程不超时
expect_has "serio: i8042 KBD port at 0x60,0x64 irq 1"
expect_has "AT Translated Set 2 keyboard"
expect_not "i8042 AUX port"
expect_not "Can't read CTR"
expect_not "Unable to get stable CTR read"
expect_not "No controller found"

# RTC：探测通过并把系统时间设上；y3k 说明 FADT 的世纪寄存器索引对上了
expect_has "rtc_cmos rtc_cmos: registered as rtc0"
expect_has "rtc_cmos rtc_cmos: setting system clock to "
expect_has "alarms up to one day, y3k, 114 bytes nvram"
expect_not "Unable to read current time from RTC"
expect_not "broken or not accessible"
expect_not "only 24-hr supported"
expect_not "Reading current time from RTC took around"

# PIT / TSC：合法结局随内核配置变（有 kvmclock 时根本不做 PIT 校准），
# 判据见 lib.sh 的 expect_tsc_calibrated
expect_tsc_calibrated


# 中断确实在走：串口和键盘都有计数，RTC 我们不产生中断
expect_not "SERIRQ-0-END"
expect_not "SERIRQ--END"
# 键盘每个应答字节产生一次边沿，所以计数 = guest 读到的应答字节数，取决于
# atkbd 发了哪些命令。钉住的内核在读计数之前发的是 F2（GETID，应答 FA AB 83）
# 和 F5、ED 00、F3 00、F4、ED 00、F3 00（各应答一个 FA）：3 + 10 = 13。
# 换内核后计数变了，用 --trace-pio 数 i8042-data 0060 的 W1/R1 序列重新核对，
# 不要直接改成新的数
expect_has "KBDIRQ-13"
expect_has "RTCIRQ-0"

expect_has "guest requested poweroff via ACPI S5"
expect_not "Kernel panic"
expect_not "stopped with error"
end_case

head1 "PIO trace 的结构"

CUR_NAME="trace 里 PIT 端口的归属、0x87 读回 0xFF、S5 分两次写"
printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
CUR_BAD=0
# 上一条用例已经把 trace 写出来了，这里只做静态检查。
# 标记串由本地命令替换生成，不会和 trace 内容混淆。
CUR_OUT="$(
    printf 'TRACE-LINES-%s\n' "$(wc -l < "$TRACE")"
    # kernel irqchip：0x40-0x43 和 0x61 由 KVM 内核态 PIT 接管
    # （KVM_PIT_SPEAKER_DUMMY），一条都不该落到用户态；split irqchip：PIT 在
    # 用户态，guest 编程 PIT（至少有 clockevent 的设置和关闭）必然出现在 trace 里
    printf 'PIT-USERSPACE-%s\n' \
        "$(grep -cE ' 004[0-3] | 0061 ' "$TRACE" || true)"
    # 0x87 = DMA_PAGE_0，i8237A_init_ops() 靠读回 0xFF 判定没有 8237
    printf 'DMA0-%s\n' \
        "$(awk '$3 == "0087" { print $4 "-" $5 }' "$TRACE" | tr '\n' ' ')"
    # ACPI S5：先写 SLP_TYP，再写 SLP_TYP|SLP_EN（hwsleep.c 的两次写）
    printf 'S5-%s\n' \
        "$(awk '$3 == "0604" && $4 == "W2" { print $5 }' "$TRACE" \
           | tail -2 | tr '\n' '-')"
)"
CUR_RC=0
expect_rc 0
expect_not "TRACE-LINES-0"
if [ "${IRQCHIP:-on}" = split ]; then
    expect_not "PIT-USERSPACE-0"
else
    expect_has "PIT-USERSPACE-0"
fi
expect_has "DMA0-R1-ff"
expect_has "S5-1401-3401-"
end_case

head1 "串口输入"

# 一条命令一次写进 VMM 的 stdin，guest 来不及读时，放不进串口 FIFO 的部分
# 留在 chardev 的暂存里等 guest 读走（反压），而不是丢掉。命令比 FIFO
# （SERIAL_RX_BUF）长得多，丢了任何一个字节 wc 的结果都对不上
CUR_NAME="比串口 FIFO 长得多的命令完整到达 shell（$LONG_BYTES 字节的参数）"
printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
CUR_BAD=0
CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 90 \
    --cmd "echo LONG-\$(echo $(printf 'x%.0s' $(seq "$LONG_BYTES")) | wc -c)" \
    --stop 'poweroff -f' \
    -- "$VMM" --mode linux --mem "$MEM" --initrd "$INITRD" "$VMLINUX" 2>&1)"
CUR_RC=$?
expect_rc 0
expect_has "LONG-$((LONG_BYTES + 1))"
end_case

head1 "两条退出路径"

CUR_NAME="reboot -f 走 i8042 的 0xFE 脉冲"
printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
CUR_BAD=0
CUR_OUT="$(python3 "$GUEST_SHELL" --timeout 90 --stop 'reboot -f' \
    -- "$VMM" --mode linux --no-reboot --mem "$MEM" --trace-pio "$TRACE" \
          --initrd "$INITRD" "$VMLINUX" 2>&1)"
CUR_RC=$?
# trace 的最后一行就是触发退出的那次写，见 io_bus.c 里 io_bus_dispatch_pio 记 trace 的位置
CUR_OUT="$CUR_OUT
LAST-$(awk '{ print $2 "-" $3 "-" $4 "-" $5 }' "$TRACE" | tail -1)"
expect_rc 0
expect_has "reboot: Restarting system"
expect_has "guest requested reset via i8042"
expect_has "LAST-i8042-cmd-0064-W1-fe"
expect_not "guest requested poweroff"
end_case

}

# ------------------------------------------------------------------
manual_guide() {

head1 "人工验收"

guide "把一次启动的寄存器序列录下来并逐段读" \
"./build/vmm --mode linux --mem 512M --trace-pio /tmp/pio.txt \\
    --initrd build/initramfs.cpio.gz \$VMLINUX
./tools/trace_decode.py /tmp/pio.txt --summary
./tools/trace_decode.py /tmp/pio.txt --console | less
./tools/trace_decode.py /tmp/pio.txt --dev unhandled --syms \$VMLINUX" \
"--summary: 串口占 98% 左右，没有 0x40-0x43 / 0x61
--console: 每行日志对应的 trace 行号区间，用来定位某条消息前后发生了什么
--dev unhandled --syms: 0x87 读一次，来自 i8237A_init_ops；0x2f8/0x3e8/0x2e8
  各 6 次，来自 io_serial_in/io_serial_out（8250 驱动探测 COM2-4，没有
  设备时读回 0xff）。0xcf8 归 pci-conf1-addr，不在这里；没有 0x80：KVM 在
  CPUID 里报 KVM_FEATURE_NOP_IO_DELAY，guest 的 paravirt_ops_setup() 据此
  把 pv_info.io_delay 置假，slow_down_io() 不再写 0x80"

guide "确认串口是中断驱动而不是轮询" \
"# guest 里：
cat /proc/interrupts | grep ttyS0
cat /proc/tty/driver/serial_8250" \
"IRQ 4 的计数随输出增长；serial 里是 uart:16550A ... RTS|CTS|DTR|DSR|CD
如果 IRQ 4 恒为 0，检查 MCR.OUT2 门控和 IIR 的 THRI 语义"

guide "不模拟 RTC 的代价（改代码后重编，仅供对照）" \
"# 把 src/machine.c 里的 rtc_attach(vm) 去掉再编译，然后：
./build/vmm --mode linux --mem 512M --trace-pio /tmp/pio-nortc.txt \\
    --initrd build/initramfs.cpio.gz \$VMLINUX" \
"多出约 8 万次 0x70/0x71 访问、启动慢约 2 秒
日志里出现 Unable to read current time from RTC
和 rtc_cmos rtc_cmos: broken or not accessible"

}

# ------------------------------------------------------------------
need_kvm
need_build

case "${1:-}" in
    -a) auto_tests ;;
    -m) manual_guide ;;
    *)  auto_tests; manual_guide ;;
esac

summary
