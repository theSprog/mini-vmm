#!/usr/bin/env bash
# tests/e2e/virtio-pci.sh — 里程碑 virtio-pci 的验收
#
#   没改过的 Linux 驱动绑上 virtio-rng-pci，从 /dev/hwrng 读数据：有 MSI-X 时
#     队列用自己的向量，pci=nomsi 时退回 INTx；重新绑定驱动后照常工作
#   裸 payload 扮演犯错的驱动（tools/payload/virtio/bad_driver.c）：每种错误
#     设备要么忽略、要么置 DEVICE_NEEDS_RESET，复位之后都恢复可用，VMM 的诊断
#     带着 queue、desc、flags、len、GPA
#   裸 payload 随机写寄存器和队列（tools/payload/virtio/fuzz.c），VMM 用
#     ASan/UBSan 构建，跑满规定时长没有报告
#
# 用法：
#   ./tests/e2e/virtio-pci.sh       全部
#   ./tests/e2e/virtio-pci.sh -a    只跑自动用例
#   ./tests/e2e/virtio-pci.sh -m    只看人工指引
#
# 环境变量：
#   VIRTIO_FUZZ_TIME=30   guest 侧 fuzz 的秒数
#   VIRTIO_FUZZ_SEED=N    fuzz 的种子，默认随机，用例名里会打出来
#
# 中断具体映射到哪一项、通知抑制、复位清掉什么由单元测试 virtio_pci_test
# 验证，环的格式由 virtqueue_test 验证。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
FUZZ_SECS="${VIRTIO_FUZZ_TIME:-30}"
FUZZ_SEED="${VIRTIO_FUZZ_SEED:-$RANDOM}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
# --mode linux 要求 --initrd，payload 不用它
echo unused > "$WORK/initrd"

BOOT_OUT=""
BOOT_RC=0

check_case() {
    CUR_NAME="$1"
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    CUR_OUT="$BOOT_OUT"
    CUR_RC=$BOOT_RC
}

# 从 /dev/hwrng 读 64 KiB，打印长度、不同字节值的个数、期间中断有没有涨。
# 随机的 64 KiB 必然 256 种字节值都出现；标记由 guest 的命令替换生成，回显的
# 命令行里只有 $(...)
read_round() {
    local p="$1"
    ARGS+=(--cmd "a=\$(awk '/virtio0/ {s += \$2} END {print s}' /proc/interrupts)")
    ARGS+=(--cmd "dd if=/dev/hwrng of=/tmp/r bs=4k count=16 iflag=fullblock 2>/dev/null; echo $p-LEN-\$(wc -c < /tmp/r)")
    ARGS+=(--cmd "echo $p-VALUES-\$(od -An -v -tx1 /tmp/r | tr -s ' ' '\n' | sort -u | grep -c .)")
    ARGS+=(--cmd "b=\$(awk '/virtio0/ {s += \$2} END {print s}' /proc/interrupts); echo $p-IRQ-\$([ \$b -gt \$a ] && echo grew || echo stuck)")
    ARGS+=(--cmd "echo $p-STATUS-\$(cat /sys/bus/virtio/devices/virtio0/status); grep -a virtio0 /proc/interrupts")
}

linux_boot() {
    BOOT_OUT="$(python3 "$GUEST_SHELL" --timeout 90 "${ARGS[@]}" --stop 'poweroff -f' \
        -- "$VMM" --mode linux --mem 512M --device virtio-rng-pci --initrd "$INITRD" "$@" "$VMLINUX" 2>&1)"
    BOOT_RC=$?
}

linux_tests() {
head1 "Linux 的 virtio-rng 驱动"

if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
    skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
    return
fi
initrd_ready "$INITRD" || {
    skip_case "initramfs" "tools/build_initramfs.sh failed"
    return
}

local drv=/sys/bus/virtio/drivers/virtio_rng

ARGS=(--cmd "echo CURRENT-\$(cat /sys/class/misc/hw_random/rng_current)"
      --cmd "echo FEAT-\$(cut -c29-41 /sys/bus/virtio/devices/virtio0/features)")
read_round A
ARGS+=(--cmd "echo virtio0 > $drv/unbind; echo UNBOUND-\$(cat /sys/bus/virtio/devices/virtio0/status)"
       --cmd "echo virtio0 > $drv/bind")
read_round B
linux_boot

check_case "驱动绑定：feature 协商、DRIVER_OK，/dev/hwrng 由 virtio_rng.0 提供"
expect_rc 0
expect_has "CURRENT-virtio_rng.0"
# 从 bit 28 起：INDIRECT_DESC、EVENT_IDX、VERSION_1（bit 32）
expect_has "FEAT-1100100000000"
expect_has "A-STATUS-0x0000000f"
expect_has "guest requested poweroff via ACPI S5"
expect_not "Kernel panic"
expect_not "needs reset"
end_case

check_case "有 MSI-X：配置变更和队列各一个向量，读 64 KiB 随机数，每次完成靠中断"
expect_re 'PCI-MSIX-0000:00:01.0 +0-edge +virtio0-config'
expect_re 'PCI-MSIX-0000:00:01.0 +1-edge +virtio0-input'
expect_has "A-LEN-65536"
expect_has "A-VALUES-256"
expect_has "A-IRQ-grew"
end_case

check_case "解绑驱动复位设备，重新绑定后照常工作"
expect_has "UNBOUND-0x00000001"
expect_has "B-STATUS-0x0000000f"
expect_has "B-LEN-65536"
expect_has "B-VALUES-256"
expect_has "B-IRQ-grew"
end_case

ARGS=()
read_round N
linux_boot --append "pci=nomsi"

check_case "没有 MSI-X（pci=nomsi）：退回 INTx，读数据照常"
expect_rc 0
expect_re 'IO-APIC +[0-9]+-fasteoi +virtio0'
expect_not "PCI-MSIX"
expect_has "N-LEN-65536"
expect_has "N-VALUES-256"
expect_has "N-IRQ-grew"
end_case
}

# 各用例的判断在 payload 里，这里核对每个用例都跑了，再核对 VMM 的诊断：
# payload 看不见它们。通知走 MMIO exit（ioeventfd=off）：ioeventfd 打开时
# KVM 直接写 eventfd，VMM 看不到这次写，“DRIVER_OK 之前通知”这类诊断只有
# 慢路径能给出
bad_driver_tests() {
head1 "犯错的驱动"

run_case "每种错误之后设备都恢复可用" \
    timeout 120 "$VMM" --mode linux --device virtio-rng-pci,ioeventfd=off --initrd "$WORK/initrd" \
    "$ROOT/build/virtio_bad_driver.elf"
expect_rc 0
expect_has "bad_driver: 24 cases, 0 failed"
expect_not "FAIL"
end_case

CUR_NAME="诊断带着 queue、desc、flags、len、GPA"
printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
CUR_BAD=0
expect_has "virtqueue 0: buffer is not guest RAM: head 0, direct desc 0 addr 0x8001000 len 64 flags 0x2 next 0"
expect_has "virtqueue 0: buffer is not guest RAM: head 0, direct desc 0 addr 0xfffffffffffffff0 len 64 flags 0x2 next 0"
expect_has "virtqueue 0: descriptor chain loops or is longer than its table: head 3, direct desc 3 addr 0x1100000 len 64 flags 0x3 next 3"
expect_has "virtqueue 0: chain has more segments than the device accepts: head 0, indirect desc 64"
expect_has "virtqueue 0: INDIRECT without VIRTIO_F_INDIRECT_DESC: head 0, direct desc 0 addr 0x1004000 len 16 flags 0x4"
expect_has "virtqueue 0: entropy request needs device-writable buffers only: head 0, 1 out + 0 in segments"
expect_has "virtqueue 0:   seg 0 out GPA 0x1100000 len 64"
expect_has "virtqueue 0: device-readable descriptor after a device-writable one: head 0, direct desc 1"
expect_has "virtqueue 0: avail idx 65 is 65 entries ahead of last_avail 0, more than queue size 64"
expect_has "virtqueue 0: used ring GPA [0x7fffff0, +0x206) is not guest RAM"
expect_has "queue 0: notification before DRIVER_OK (status 0x0b) ignored"
expect_has "FEATURES_OK refused: driver accepted features 0x1 that are not offered"
expect_has "queue 0: queue_size write while the queue is enabled ignored"
end_case

# RAM 之外的地址要跟着 --mem 走：写死的话，内存变大后它们成了合法地址，设备
# 正常处理，用例误报
run_case "换一个内存大小，结论不变" \
    timeout 120 "$VMM" --mode linux --mem 256M --device virtio-rng-pci \
    --initrd "$WORK/initrd" "$ROOT/build/virtio_bad_driver.elf"
expect_rc 0
expect_has "bad_driver: 24 cases, 0 failed"
expect_has "direct desc 0 addr 0x10001000 len 64"
end_case
}

fuzz_tests() {
head1 "guest 侧 fuzz（ASan + UBSan 的 VMM）"

# 超时只兜 VMM 或 payload 卡死：payload 按 RTC 自己结束
run_case "${FUZZ_SECS} 秒，seed $FUZZ_SEED：没有 sanitizer 报告，每轮复位后设备都恢复" \
    timeout "$((FUZZ_SECS + 60))" \
    "$ROOT/build/vmm-asan" --mode linux ${IRQCHIP:+--kernel-irqchip "$IRQCHIP"} \
    --device virtio-rng-pci --initrd "$WORK/initrd" \
    --append "seconds=$FUZZ_SECS seed=$FUZZ_SEED" "$ROOT/build/virtio_fuzz.elf"
expect_rc 0
# 还回的条目数证明 fuzz 走到了正常处理的路径，而不只是在启动阶段被拒绝
expect_re 'virtio_fuzz: [0-9]+ rounds, [0-9]{3,} used entries, queue broken [0-9]{2,} times, always recovered'
expect_not "AddressSanitizer"
expect_not "runtime error"
end_case
}

auto_tests() {
    linux_tests
    bad_driver_tests
    fuzz_tests
}

manual_guide() {
guide "长时间的 guest 侧 fuzz" \
"VIRTIO_FUZZ_TIME=3600 ./tests/e2e/virtio-pci.sh -a" \
"fuzz 用例 PASS；失败时输出里有 sanitizer 的报告或 'device did not recover'，用打印的 seed 重跑"
}

main() {
    local mode="${1:-all}"

    case "$mode" in
    -m|--manual) manual_guide; return 0 ;;
    -a|--auto)   ;;
    all|"")      ;;
    *) echo "用法: $0 [-a 只跑自动 | -m 只看人工指引]"; return 2 ;;
    esac

    need_kvm
    need_build
    # 带 sanitizer 的 VMM 只有这个 suite 用，编译又慢，所以不放进 make test 的
    # 前提，在这里构建
    make -s -C "$ROOT" build/virtio_bad_driver.elf build/virtio_fuzz.elf build/vmm-asan || exit 1
    auto_tests

    local rc=0
    summary || rc=1

    if [ "$mode" != "-a" ] && [ "$mode" != "--auto" ]; then
        manual_guide
    fi
    return $rc
}

main "$@"
