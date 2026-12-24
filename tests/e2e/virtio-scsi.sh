#!/usr/bin/env bash
# tests/e2e/virtio-scsi.sh — 里程碑 virtio-scsi 的验收
#
#   没改过的 Linux virtio_scsi 和 sd 驱动，一个控制器带多块磁盘：
#     扫描出的 target、LUN 与命令行一致，INQUIRY、容量、写缓存、序列号都由 guest 读回
#     读写由 host 核对镜像；FUA 写和 fsync 到达后端；磁盘出错时 guest 看到 sense 并继续
#     LOGICAL UNIT RESET 之后设备报告 unit attention，驱动照常使用
#     PCI 与 MMIO、多个控制器、从 /dev/sda 启动、整机复位
#
# 用法：
#   ./tests/e2e/virtio-scsi.sh       全部
#   ./tests/e2e/virtio-scsi.sh -a    只跑自动用例
#   ./tests/e2e/virtio-scsi.sh -m    只看人工指引
#
# 命令的每个字段、chain 的切分和 task management 的顺序由单元测试 scsi_test 和
# virtio_scsi_test 验证。
#
# sd 的编号按探测完成的先后分配，几块盘的 sd 名字没有固定的对应，所以用例按
# /sys/bus/scsi/devices/H:C:T:L 找盘，或者只接一块盘。

set -u
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"

INITRD="$ROOT/build/initramfs.cpio.gz"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

BOOT_OUT=""
BOOT_RC=0

boot() {
    BOOT_OUT="$(python3 "$GUEST_SHELL" --timeout 90 "$@" 2>&1)"
    BOOT_RC=$?
}

check_case() {
    CUR_NAME="$1"
    printf '%s->%s %s\n' "$C_CYA" "$C_RST" "$CUR_NAME"
    CUR_BAD=0
    CUR_OUT="$BOOT_OUT"
    CUR_RC=$BOOT_RC
}

sha_of() { sha256sum < "$1" | cut -d' ' -f1; }

# guest 的 shell 函数：$1 是 H:C:T:L，打印它的 /dev/sdX
FIND='of() { echo /dev/$(ls /sys/bus/scsi/devices/$1/block); }'

# ------------------------------------------------------------------
cmdline_tests() {
head1 "命令行约束"

local CASE_TIMEOUT=30 spec
# 拿任意可读文件顶替内核：属性的检查发生在读内核之前
for spec in "scsi-hd" "virtio-scsi-pci,num-queues=0" "virtio-scsi-pci,num-queues=31" \
            "scsi-hd,drive=d0,lun=16384" "scsi-hd,drive=d0,scsi-id=256" "scsi-hd,drive=d0,bus=s0"; do
    run_case "--device $spec 在创建 VM 之前报错" \
        "$VMM" --mode linux --drive id=d0,file=x.img --device "$spec" \
        --initrd "$ROOT/Makefile" "$ROOT/Makefile"
    expect_rc 1
    case "$spec" in
    *num-queues*) expect_has "property 'num-queues' must be an integer in 1..30" ;;
    *lun=*)       expect_has "property 'lun' must be an integer in 0..16383" ;;
    *scsi-id=*)   expect_has "property 'scsi-id' must be an integer in 0..255" ;;
    *bus=*)       expect_has "bus=s0 must be the id of a controller followed by .0" ;;
    *)            expect_has "drive" ;;
    esac
    expect_not "KVM API"
    end_case
done

if ! guest_ready; then return; fi
truncate -s 1M "$WORK/a.img"
truncate -s 1M "$WORK/b.img"
truncate -s 100 "$WORK/tiny.img"
run_case "没有控制器、控制器不明确、LUN 重复、镜像不满一块时报错" bash -c '
    vmm=$1; w=$2; initrd=$3; kernel=$4; shift 4
    a="--drive id=a,file=$w/a.img"; b="--drive id=b,file=$w/b.img"; t="--drive id=t,file=$w/tiny.img"
    hba="--device virtio-scsi-pci"
    run() { "$vmm" --mode linux --mem 64M "$@" --initrd "$initrd" "$kernel"; echo "RC-$?"; }
    run $a --device scsi-hd,drive=a
    run $a $hba,id=s0 $hba,id=s1 --device scsi-hd,drive=a
    run $a $hba,id=s0 --device scsi-hd,drive=a,bus=s1.0
    run $a $b $hba --device scsi-hd,drive=a,lun=2 --device scsi-hd,drive=b,lun=2
    run $t $hba --device scsi-hd,drive=t' _ "$VMM" "$WORK" "$INITRD" "$VMLINUX"
expect_has "no SCSI controller before this disk"
expect_has "there are several SCSI controllers, bus= must name one"
expect_has "no SCSI controller with id 's1' (it must come before its disks)"
expect_has "target 0 has a disk at lun 2 already"
expect_has "drive t: 100 bytes is less than one block of 512"
expect_line "RC-1"
expect_not "RC-0"
expect_not "Linux version"
end_case
}

# ------------------------------------------------------------------
# 一个控制器带四块盘：LUN 0 和 1、大于 255 的 LUN、另一个 target；t2 只读。
# LUN 300 用 flat 写法是 412ch，Linux 把写法的两位也算进编号，所以显示成 16684
topology_tests() {
head1 "一个控制器，几个 target 和 LUN"

local d
for d in 0 1 2 3; do head -c "$((4 + d))M" /dev/urandom > "$WORK/t$d.img"; done
cp "$WORK/t1.img" "$WORK/t1.before"

boot --cmd "$FIND" \
     --cmd 'echo LUNS-$(ls /sys/bus/scsi/devices | grep ^0:0: | sort | tr "\n" " ")' \
     --cmd 'for a in 0:0:0:0 0:0:0:1 0:0:0:16684 0:0:5:0; do d=$(of $a); echo SHA-$a-$(sha256sum < $d | cut -c1-64)-$(cat /sys/block/${d#/dev/}/ro); done' \
     --cmd 'd=/sys/bus/scsi/devices/0:0:0:1; echo ID-$(cat $d/vendor)-$(cat $d/model | tr -s " ")-$(cat $d/type)' \
     --cmd 'echo SERIAL-$(tail -c +5 $d/vpd_pg80)-$(cat $d/wwid | tr -s " ")' \
     --cmd 'b=$d/block/*; echo CACHE-$(cat $b/queue/write_cache)-FUA-$(cat $b/queue/fua)-ROT-$(cat $b/queue/rotational)-SEG-$(cat $b/queue/max_segments)' \
     --cmd 'echo NQ-$(ls -d $b/mq/* | wc -l); grep -a virtio0 /proc/interrupts' \
     --cmd 'dd if=/dev/urandom of=/tmp/w bs=64k count=5 2>/dev/null; dd if=/tmp/w of=$(of 0:0:0:1) bs=64k seek=7 oflag=direct 2>/dev/null; echo WSHA-$(sha256sum < /tmp/w | cut -c1-64)' \
     --cmd 'dd if=/tmp/w of=$(of 0:0:0:16684) bs=64k oflag=direct 2>/dev/null; echo ROWRITE-$?' \
     --cmd 'scsicmd $(of 0:0:0:0) 64 a0 0 0 0 0 0 0 0 0 40 0 0' \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M --device virtio-scsi-pci,id=s0 \
        --drive id=t0,file="$WORK/t0.img" --device scsi-hd,drive=t0,bus=s0.0 \
        --drive id=t1,file="$WORK/t1.img" --device scsi-hd,drive=t1 \
        --drive id=t2,file="$WORK/t2.img",readonly=on --device scsi-hd,drive=t2,lun=300 \
        --drive id=t3,file="$WORK/t3.img" --device scsi-hd,drive=t3,scsi-id=5 \
        --initrd "$INITRD" "$VMLINUX"

check_case "guest 扫描出的地址与命令行一致，每个地址上是对应的镜像"
expect_rc 0
expect_line "LUNS-0:0:0:0 0:0:0:1 0:0:0:16684 0:0:5:0"
expect_line "SHA-0:0:0:0-$(sha_of "$WORK/t0.img")-0"
expect_line "SHA-0:0:0:1-$(sha_of "$WORK/t1.before")-0"
expect_line "SHA-0:0:0:16684-$(sha_of "$WORK/t2.img")-1"
expect_line "SHA-0:0:5:0-$(sha_of "$WORK/t3.img")-0"
end_case

check_case "设备信息：厂商、序列号、写缓存和 FUA、每个 vCPU 一个请求队列"
expect_line "ID-MINI-VMM-VIRTUAL DISK -0"
expect_line "SERIAL-t1-t10.MINI-VMMt1"
expect_line "CACHE-write back-FUA-1-ROT-0-SEG-254"
expect_line "NQ-2"
expect_re 'virtio0-control'
expect_re 'virtio0-request'
end_case

check_case "REPORT LUNS：小于 256 的 LUN 用 peripheral 写法，300 用 flat 写法"
expect_line "status 0 sense 0/00/00 len 32"
expect_re '^0000  00 00 00 18 00 00 00 00 00 00 00 00 00 00 00 00 '
expect_re '^0010  00 01 00 00 00 00 00 00 41 2c 00 00 00 00 00 00 '
end_case

check_case "写进一块盘的数据只到达它的镜像，只读盘不能写"
expect_line "WSHA-$(tail -c +$((7 * 65536 + 1)) "$WORK/t1.img" | head -c $((5 * 65536)) | sha256sum | cut -d' ' -f1)"
expect_line "ROWRITE-1"
cmp -s -n $((7 * 65536)) "$WORK/t1.img" "$WORK/t1.before" && \
    cmp -s -i $((12 * 65536)) "$WORK/t1.img" "$WORK/t1.before" || \
    { CUR_BAD=1; echo "   FAIL the image changed outside of the range written"; }
expect_re 'drive t0: read [1-9][0-9]* ops [0-9]+ bytes, write 0 ops'
expect_re 'drive t2: read [1-9][0-9]* ops [0-9]+ bytes, write 0 ops'
expect_not "needs reset"
end_case
}

# ------------------------------------------------------------------
# 两个控制器，一个在 PCI 一个在 MMIO。文件系统的内容由 host 核对。PCI 上的是 host 建好的
# ext4：它提交日志时最后一块用 FUA 写，命令从 guest 的 tracepoint 里看到
fs_tests() {
head1 "文件系统，PCI 与 MMIO"

truncate -s 32M "$WORK/p.img"
truncate -s 32M "$WORK/m.img"
mke2fs -q -F -t ext4 "$WORK/p.img"
boot --cmd "dmesg -n 1; $FIND" --cmd 'P=$(of $(ls /sys/bus/scsi/devices | grep :3:0$)); M=$(of $(ls /sys/bus/scsi/devices | grep :4:0$)); mkdir -p /p /m' \
     --cmd 'echo PATH-$(readlink -f /sys/block/${P#/dev/} | grep -c pci0000)-$(readlink -f /sys/block/${M#/dev/} | grep -c LNRO0005)' \
     --cmd 'mkfs.ext2 $M >/dev/null && mount -t ext2 $M /m && mount -t ext4 $P /p; echo MOUNT-$?' \
     --cmd 'for d in /p /m; do dd if=/dev/urandom of=$d/up bs=1M count=8 conv=fsync 2>/dev/null; echo UP-$d-$(sha256sum < $d/up | cut -c1-64); done' \
     --cmd 'umount /p /m; echo UMOUNT-$?; mount -t tracefs t /sys/kernel/tracing' \
     --cmd 'n=$(grep -a WRITE_10 /sys/kernel/tracing/trace | grep -c "raw=2a 08"); echo FUA-$([ $n -gt 0 ] && echo seen)' \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M \
        --device virtio-scsi-pci,id=a,num-queues=1 --device virtio-scsi-mmio,id=b \
        --drive id=p0,file="$WORK/p.img" --device scsi-hd,drive=p0,bus=a.0,scsi-id=3 \
        --drive id=m0,file="$WORK/m.img" --device scsi-hd,drive=m0,bus=b.0,scsi-id=4 \
        --append "trace_event=scsi:scsi_dispatch_cmd_start" --initrd "$INITRD" "$VMLINUX"

check_case "两个控制器各带一块盘，写入文件系统，FUA 写和 flush 到达设备"
expect_rc 0
expect_line "PATH-1-1"
expect_line "MOUNT-0"
expect_line "UMOUNT-0"
expect_line "FUA-seen"
expect_re 'drive p0: .* write [1-9][0-9]* ops [0-9]+ bytes, [1-9][0-9]* flushes, 0 errors'
expect_re 'drive m0: .* write [1-9][0-9]* ops [0-9]+ bytes, [1-9][0-9]* flushes, 0 errors'
expect_not "needs reset"
end_case
local d
for d in p m; do
    run_case "host 从 $d.img 取出的文件与 guest 写的一致，e2fsck 无错" \
        bash -c 'debugfs -R "dump /up $1" "$2" 2>/dev/null; echo "UP-/$3-$(sha256sum < "$1" | cut -c1-64)"; e2fsck -fn "$2" >/dev/null 2>&1; echo "fsck=$?"' \
        _ "$WORK/up.$d" "$WORK/$d.img" "$d"
    expect_line "$(printf '%s\n' "$BOOT_OUT" | tr -d '\r' | grep "^UP-/$d-" | head -1)"
    expect_has "UP-/$d-"
    expect_has "fsck=0"
    end_case
done
}

# ------------------------------------------------------------------
# 镜像中途被截短，读后半段时后端出错；对磁盘发复位；发不支持的命令和越界的读
error_tests() {
head1 "错误与复位"

truncate -s 64M "$WORK/e.img"
# 内核的报错不直接上控制台，否则会插进用例打印的行里
boot --cmd "dmesg -n 1; dd if=/dev/sda of=/dev/null bs=1M count=4 iflag=direct 2>/dev/null; echo PRE-\$?" \
     --host "truncate -s 32M '$WORK/e.img'" \
     --cmd "dd if=/dev/sda of=/dev/null bs=4k skip=12288 count=1 iflag=direct 2>/dev/null; echo RC-\$?; dmesg | tail -n 5" \
     --cmd "echo OK-\$(dd if=/dev/sda bs=4k count=1 iflag=direct 2>/dev/null | wc -c)" \
     --cmd "scsicmd /dev/sda 0 42 0 0 0 0 0 0 0 0 0 | sed s/^/UNMAP-/" \
     --cmd "scsicmd /dev/sda 512 28 0 0 2 0 0 0 0 1 0 | sed s/^/RANGE-/" \
     --cmd "scsicmd /dev/sda reset | sed s/^/RESET-/; scsicmd /dev/sda 0 0 0 0 0 0 0 | sed s/^/TUR1-/" \
     --cmd "scsicmd /dev/sda 0 0 0 0 0 0 0 | sed s/^/TUR2-/" \
     --cmd "scsicmd /dev/sda reset >/dev/null; echo AFTER-\$(dd if=/dev/sda bs=4k count=2 iflag=direct 2>/dev/null | wc -c)" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --mem 512M --device virtio-scsi-pci --drive id=e0,file="$WORK/e.img" \
        --device scsi-hd,drive=e0 --initrd "$INITRD" "$VMLINUX"

check_case "后端读出错：guest 收到 Medium Error，之后的读照常"
expect_rc 0
expect_line "PRE-0"
expect_re 'Sense Key : Medium Error'
expect_re 'Add. Sense: Unrecovered read error'
expect_re 'critical medium error, dev sda, sector 98304'
expect_line "RC-1"
expect_line "OK-4096"
end_case

check_case "不支持的命令和越界的地址以 sense 报告"
expect_line "UNMAP-status 2 sense 5/20/00 len 0"
expect_line "RANGE-status 2 sense 5/21/00 len 0"
end_case

check_case "LOGICAL UNIT RESET 到达设备，下一条命令得到 unit attention，再下一条成功"
expect_has "virtio-scsi-pci: task management function 5 for target 0 lun 0"
expect_line "RESET-reset done"
expect_line "TUR1-status 2 sense 6/29/03 len 0"
expect_line "TUR2-status 0 sense 0/00/00 len 0"
expect_line "AFTER-8192"
expect_not "needs reset"
end_case
}

# ------------------------------------------------------------------
# 做法与 virtio-blk suite 的同名用例相同：rdinit 指向不存在的路径，内核转去挂 root=
root_tests() {
head1 "从 /dev/sda 启动，整机复位"

local rootfs="$WORK/rootfs"
mkdir -p "$rootfs"
( cd "$rootfs" && zcat "$INITRD" | cpio -idm --quiet -f './dev/console' )
echo minivmm-scsi-root > "$rootfs/disk-root"
mke2fs -q -F -t ext2 -d "$rootfs" "$WORK/root.img" 64M

boot --cmd "echo ROOT-\$(cat /disk-root); echo first > /mark; sync" \
     --cmd 'reboot -f' \
     --cmd "echo AGAIN-\$(cat /mark)-\$(cat /disk-root)" \
     --cmd "grep -a ' / ' /proc/mounts" \
     --stop 'poweroff -f' \
     -- "$VMM" --mode linux --smp 2 --mem 512M --device virtio-scsi-pci \
        --drive id=r0,file="$WORK/root.img" --device scsi-hd,drive=r0 \
        --append "root=/dev/sda rootwait rdinit=/nonexistent init=/init" --initrd "$INITRD" "$VMLINUX"
check_case "root=/dev/sda：从 SCSI 盘挂根；reboot -f 之后重新探测，写过的内容还在"
expect_rc 0
expect_re 'VFS: Mounted root \(ext2 filesystem\) on device 8:0\.'
expect_line "ROOT-minivmm-scsi-root"
expect_line "AGAIN-first-minivmm-scsi-root"
expect_re '^/dev/root / ext2 rw'
expect_not "Kernel panic"
expect_not "needs reset"
end_case
}

guest_ready() {
    if [ -z "$VMLINUX" ] || [ ! -f "$VMLINUX" ]; then
        skip_case "guest 内核用例" "run tools/build_guest_kernel.sh or set VMLINUX=/path/to/vmlinux"
        return 1
    fi
    initrd_ready "$INITRD" || {
        skip_case "initramfs" "tools/build_initramfs.sh failed"
        return 1
    }
}

auto_tests() {
cmdline_tests
guest_ready || return
topology_tests
fs_tests
error_tests
root_tests
}

manual_guide() {
guide "看一次扫描发出的全部命令" \
"./build/vmm --mode linux --mem 512M --device virtio-scsi-pci --drive id=d0,file=disk.img --device scsi-hd,drive=d0 --append 'trace_event=scsi:scsi_dispatch_cmd_start' --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
    在 guest 里：mount -t tracefs t /sys/kernel/tracing; grep cmnd= /sys/kernel/tracing/trace" \
"对每个 target 一条 INQUIRY，只有 target 0 继续 REPORT LUNS、READ CAPACITY、MODE SENSE"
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
    auto_tests

    local rc=0
    summary || rc=1

    if [ "$mode" != "-a" ] && [ "$mode" != "--auto" ]; then
        manual_guide
    fi
    return $rc
}

main "$@"
