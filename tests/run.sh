#!/usr/bin/env bash
# tests/run.sh — 验收总入口，被 `make test [suite...]` 调用
#
# 一个 suite 一个脚本，自成一体，也可以单独跑。这里只负责三件事：
# 选 suite、按顺序跑、把各自的结果汇总成一张表和一个退出码。
#
# 用法：
#   ./tests/run.sh                 默认集合（offline 里除 fuzz 外的全部 + 所有 e2e）
#   ./tests/run.sh unit io         只跑指定 suite
#   ./tests/run.sh all             默认集合 + fuzz
#   ./tests/run.sh --list          列出所有 suite
#   ./tests/run.sh --manual linux-boot  只打印某个 suite 的人工验收指引
#
# 环境变量：
#   VMLINUX=  BZIMAGE=   guest 内核，缺省取 guest-kernel/ 下 tools/build_guest_kernel.sh 的产物，
#                        那里也没有时相关用例自行 SKIP
#   FUZZ_TIME=300        fuzz suite 每个 target 的秒数
#   IRQCHIP=split        Linux 模式的 e2e 全部跑在 --kernel-irqchip split 上（缺省 on），
#                        见 tests/vmm_irqchip.sh
#
# 退出码：0 全过，1 有 suite 失败，2 用法错误。
#
# 为什么 fuzz 不在默认集合里：它按墙钟时间计费（默认每 target 5 分钟），
# 而 make test 应该是随手就能跑的。要跑就显式写出来：make test fuzz。

set -u

TESTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$TESTS_DIR")"

if [ -t 1 ]; then
    C_RED=$'\e[31m'; C_GRN=$'\e[32m'; C_YEL=$'\e[33m'
    C_BLD=$'\e[1m';  C_RST=$'\e[0m'
else
    C_RED=''; C_GRN=''; C_YEL=''; C_BLD=''; C_RST=''
fi

# suite 名 -> 脚本路径 -> 是否需要 /dev/kvm
suite_script() {
    case "$1" in
    unit)   echo "offline/unit.sh" ;;
    negctl) echo "offline/negctl.sh" ;;
    tables) echo "offline/boot_tables.sh" ;;
    fuzz)   echo "offline/fuzz.sh" ;;
    gshell) echo "offline/guest_shell.sh" ;;
    milestones) echo "offline/milestones.sh" ;;
    kbump)  echo "offline/kernel_bump.sh" ;;
    kvm-basics|linux-boot|smp|legacy-devices|guest-memory|event-loop|exit-stats|pci-bus|emu-net|emu-blk|pci-msi|gdbstub|system-reset|arch-distro|monitor|split-irqchip|acpi-events|pvpanic|edu-dev|pci-msix|virtio-pci|virtio-blk|virtio-net|virtio-net-mq|ioeventfd-irqfd|mem-backend|vhost-vdpa|vhost-net|vhost-vsock|vhost-user-blk|virtio-fs|virtio-fs-server|virtio-9p|virtio-scsi|virtio-pmem|virtio-balloon|virtio-mem|virtio-vsock|virtio-mmio|virtqueue-packed|virtio-console|iothread-mq) echo "e2e/$1.sh" ;;
    *)      echo "" ;;
    esac
}

suite_needs_kvm() {
    case "$1" in
    kvm-basics|linux-boot|smp|legacy-devices|guest-memory|event-loop|exit-stats|pci-bus|emu-net|emu-blk|pci-msi|gdbstub|system-reset|arch-distro|monitor|split-irqchip|acpi-events|pvpanic|edu-dev|pci-msix|virtio-pci|virtio-blk|virtio-net|virtio-net-mq|ioeventfd-irqfd|mem-backend|vhost-vdpa|vhost-net|vhost-vsock|vhost-user-blk|virtio-fs|virtio-fs-server|virtio-9p|virtio-scsi|virtio-pmem|virtio-balloon|virtio-mem|virtio-vsock|virtio-mmio|virtqueue-packed|virtio-console|iothread-mq) return 0 ;;
    *) return 1 ;;
    esac
}

suite_desc() {
    case "$1" in
    unit)   echo "C 单元测试：内存模型、IO 总线、固件表字段、事件循环、网络后端（ASan+UBSan）" ;;
    negctl) echo "negative control：接口层和源码层（tests/mutate.py）的每个 mutant 都必须让单元测试变红" ;;
    tables) echo "ACPI 表交给 iasl 反汇编（外部 oracle）" ;;
    fuzz)   echo "内核加载器与 virtqueue 的 libFuzzer 跑批（按时间计费）" ;;
    gshell) echo "e2e 驱动脚本 guest_shell.py 自测（假 guest）" ;;
    milestones) echo "MILESTONES.md 依赖关系与层级表一致" ;;
    kbump)  echo "换内核时核对文档引用的 tools/kernel_bump.py 自测（假内核树）" ;;
    kvm-basics)     echo "实模式、长模式页表、错误路径诊断" ;;
    linux-boot)     echo "8250 UART、vmlinux/bzImage 直启、initramfs shell" ;;
    smp)            echo "SMP：多 vCPU 启动、CPUID 拓扑、停机" ;;
    legacy-devices) echo "传统设备探测、PIO trace 结构、退出路径" ;;
    guest-memory)   echo "3GiB 以上 RAM：memslot 拆分、E820、MMIO hole" ;;
    event-loop)     echo "epoll I/O 线程：线程布局、串口输入、stdin EOF 与不可 poll" ;;
    exit-stats)     echo "按 exit_reason、按设备的 exit 计数，KVM 二进制统计" ;;
    pci-bus)        echo "conf1 配置空间、BAR 探测与路由、PCI0 窗口、INTx 路由" ;;
    emu-net)        echo "--netdev tap 后端的命令行约束（e1000 前端见里程碑 emu-net）" ;;
    emu-blk)        echo "--drive 磁盘后端，AHCI 控制器的探测与端口枚举" ;;
    pci-msi)        echo "AHCI 的 MSI：PCI-MSI、运行中回退 INTx、非法消息的诊断" ;;
    gdbstub)        echo "真实 gdb 调试 guest 内核：断点、单步、寄存器与内存、整机暂停" ;;
    system-reset)   echo "整机复位：连续 reboot、sysrq-b 时 AP 全部重新上线，设备回到上电值，--no-reboot" ;;
    monitor)        echo "unix socket 上的 HMP 风格命令：状态、vCPU、寄存器、实时 exit 统计、quit，错误输入不影响 guest" ;;
    split-irqchip)  echo "split irqchip：用户态 PIC/IOAPIC/PIT、level EOI 退出、XT-PIC、PIT 补发策略与内核态对照" ;;
    acpi-events)    echo "ACPI 固定电源按钮：monitor 按键 → SCI → KEY_POWER，W1C 后 SCI 只触发一次，logind 经 S5 关机" ;;
    pvpanic)        echo "pvpanic：DSDT 描述的 QEMU0001 被驱动绑定，guest panic 时 VMM 以退出码 3 退出，对照组走复位路径" ;;
    edu-dev)        echo "edu 教学设备：Arch guest 里编译自己的驱动，DMA 与 INTx/MSI 闭环，加载卸载 100 次资源配平（无镜像时 SKIP）" ;;
    pci-msix)       echo "MSI-X：edu 的 4 个向量各自计数，单项屏蔽、Function Mask 与 PBA 补发在真实 guest 驱动里可观察（无镜像时 SKIP）" ;;
    virtio-pci)     echo "virtio-pci 与 virtio-rng：Linux 经 MSI-X 或 INTx 读 /dev/hwrng，裸 payload 扮演犯错的驱动，ASan/UBSan 构建的 VMM 上跑 guest 侧 fuzz" ;;
    virtio-blk)     echo "virtio-blk：多队列各自中断，读写、fstrim、write zeroes 由 host 核对镜像，后端出错后恢复，从 /dev/vda 启动，整机复位" ;;
    virtio-net)     echo "virtio-net：协商、双向 ping 和 TCP（GSO、校验和）、接收过滤、改 MAC、环满暂停恢复、关 rx-gro-hw、整机复位" ;;
    virtio-net-mq)  echo "virtio-net 多队列：协商 MQ、绑定 CPU 的流回到同号接收队列、多条流分到各队列、改对数与设备复位时 TAP 队列挂上摘下、queues=1 设备不变" ;;
    ioeventfd-irqfd) echo "ioeventfd 与 irqfd：virtio 队列通知不进用户态、MSI-X 经 GSI 路由注入，改目标 CPU 时路由跟上，与关闭快路的对照组比较 exit" ;;
    mem-backend)    echo "guest RAM 承载内存：memfd 与 hugetlb memfd 由 host 进程共享、大页占用等于 RAM、大页不够时启动报错、预分配、锁定与 RLIMIT_MEMLOCK" ;;
    vhost-vdpa)     echo "vhost-vdpa 后端的 virtio-net/blk：feature 与配置取自 vDPA 设备、数据环回与读写校验、kick 与中断不经用户态、重启后重新协商" ;;
    vhost-net)      echo "vhost-net 后端的 virtio-net：feature 与用户态后端相同、每对队列一个内核线程、收发不唤醒 I/O 线程、控制命令改 TAP、收包时复位、MMIO transport" ;;
    vhost-vsock)    echo "收发队列交给 host 内核的 virtio-vsock：同样的 guest 命令、host 一侧换成 AF_VSOCK、传输不唤醒 I/O 线程、SEQPACKET 边界、CID 冲突、连着时复位后对端看到断开、MMIO transport" ;;
    virtio-fs) echo "virtiofsd 导出的 host 目录：创建、删除、重命名、权限、链接、mmap 在 guest 和 host 两侧一致，重启后重新挂载，virtiofsd 崩溃时指名报错" ;;
    virtio-scsi) echo "SCSI 控制器：多个 target 和 LUN 与命令行一致，读写由 host 核对，出错时 guest 收到 sense，复位后报告 unit attention，PCI 与 MMIO，从 /dev/sda 启动" ;;
    virtio-pmem) echo "持久内存：-o dax 下一次 store 直接到 host 的文件，virtio-blk 作对照，fsync 等 host 落盘并报告失败，别的设备对它做 DMA，PCI 与 MMIO，从 /dev/pmem0 启动" ;;
    virtio-balloon) echo "内存气球：monitor 降低目标后 guest 内存变小、host 的 RSS 下降，恢复后 guest 重新用满；guest 现报的统计；空闲页上报；guest 内存耗尽时放不放气；匿名内存与 memfd，PCI 与 MMIO，整机复位" ;;
    virtio-mem)     echo "内存热插拔：monitor 改目标后 guest 的 MemTotal 恰好跟着变，拔出的内存 host 收回；腾不出时只拔一部分；VMM 自己、vhost-user、vhost、vDPA 四种后端在插上、拔出、再插上之后都读写正确；匿名内存与 memfd，PCI 与 MMIO，整机复位" ;;
    virtio-vsock) echo "AF_VSOCK：guest 与 host 互相发起连接、双向传输，一个连接停住不影响别的，几百个连接、进程被杀、连着时复位之后不剩连接和 fd，PCI 与 MMIO" ;;
    virtio-9p) echo "9P2000.L 共享目录：与 virtio-fs 相同的一组文件操作两侧一致，多个实例各自导出，碰不到共享目录之外的东西，卸载或重启后不留下打开的 host 文件" ;;
    virtio-fs-server) echo "VMM 自己执行 guest 的文件请求：同一组文件操作不经 virtiofsd 也两侧一致，碰不到共享目录之外的东西，卸载或重启后不留下打开的 host 文件" ;;
    vhost-user-blk) echo "另一个进程提供的 virtio-blk：自己的后端、qemu-storage-daemon、QEMU 交叉对照，数据路径不经过 VMM，带着在途请求重启，后端崩溃时指名报错" ;;
    virtio-mmio)    echo "virtio-blk/net/rng 挂到 MMIO transport：经 DSDT 或内核命令行发现、读写校验、电平与边沿中断、ioeventfd、split irqchip、重启" ;;
    virtqueue-packed) echo "packed=on 的 virtio-blk/net/rng 在 PCI 和 MMIO 上协商 packed ring：读写校验、环绕、split irqchip、重启后重新协商、网卡双向传输" ;;
    virtio-console) echo "virtio-serial 上的 virtconsole 和命名端口：hvc0 控制台与终端尺寸、unix socket 双向传输和断开、monitor 热插拔、Arch 的 getty 与 udev 链接" ;;
    iothread-mq) echo "多个 I/O 线程：每个队列的读写出自分给它的线程（按线程统计的字节数），多个 CPU 同时写两块盘，共享目录、SCSI、持久内存整个搬到别的线程；都忙时整机复位、插拔内存、改变网卡队列对数" ;;
    arch-distro)    echo "Arch Linux：systemd running、本地仓库 pacman、reboot/poweroff 后文件系统干净（无镜像时 SKIP）" ;;
    esac
}

# e2e suite 以 MILESTONES.md 里的里程碑 ID 命名
E2E_SUITES="kvm-basics linux-boot smp legacy-devices guest-memory event-loop exit-stats pci-bus emu-net emu-blk pci-msi gdbstub system-reset monitor split-irqchip acpi-events pvpanic edu-dev pci-msix virtio-pci virtio-blk virtio-net virtio-net-mq ioeventfd-irqfd mem-backend vhost-vdpa vhost-net vhost-vsock vhost-user-blk virtio-fs virtio-fs-server virtio-9p virtio-scsi virtio-pmem virtio-balloon virtio-mem virtio-vsock virtio-mmio virtqueue-packed virtio-console iothread-mq arch-distro"
ALL_SUITES="unit negctl tables gshell milestones kbump fuzz $E2E_SUITES"
DEFAULT_SUITES="unit negctl tables gshell milestones kbump $E2E_SUITES"

usage() {
    echo "用法: $0 [--list|--manual] [suite...]"
    echo
    echo "suite:"
    local s
    for s in $ALL_SUITES; do
        printf '  %-15s %s\n' "$s" "$(suite_desc "$s")"
    done
    echo
    echo "  all      = $DEFAULT_SUITES fuzz"
    echo "  (默认)   = $DEFAULT_SUITES"
}

MODE="-a"
SELECTED=""

while [ $# -gt 0 ]; do
    case "$1" in
    --list|-l)   usage; exit 0 ;;
    # Makefile 用它认出 `make test X` 里哪些 goal 是 suite 名
    --names)     echo "all offline e2e $ALL_SUITES"; exit 0 ;;
    --manual|-m) MODE="-m" ;;
    --auto|-a)   MODE="-a" ;;
    -h|--help)   usage; exit 0 ;;
    all)         SELECTED="$SELECTED $ALL_SUITES" ;;
    offline)     SELECTED="$SELECTED unit negctl tables gshell milestones kbump fuzz" ;;
    e2e)         SELECTED="$SELECTED $E2E_SUITES" ;;
    -*)          echo "未知选项: $1" >&2; usage >&2; exit 2 ;;
    *)
        if [ -z "$(suite_script "$1")" ]; then
            echo "未知 suite: $1" >&2
            usage >&2
            exit 2
        fi
        SELECTED="$SELECTED $1"
        ;;
    esac
    shift
done

[ -n "${SELECTED// /}" ] || SELECTED="$DEFAULT_SUITES"

# 去重并保持 ALL_SUITES 的顺序
ORDERED=""
for s in $ALL_SUITES; do
    case " $SELECTED " in
    *" $s "*) ORDERED="$ORDERED $s" ;;
    esac
done

HAVE_KVM=0
[ -c /dev/kvm ] && [ -r /dev/kvm ] && [ -w /dev/kvm ] && HAVE_KVM=1

results=""
rc_all=0

for s in $ORDERED; do
    script="$TESTS_DIR/$(suite_script "$s")"

    printf '\n%s================================================================%s\n' \
        "$C_BLD" "$C_RST"
    printf '%s suite: %-15s %s%s\n' "$C_BLD" "$s" "$(suite_desc "$s")" "$C_RST"
    printf '%s================================================================%s\n' \
        "$C_BLD" "$C_RST"

    if suite_needs_kvm "$s" && [ "$HAVE_KVM" -eq 0 ]; then
        printf '%sSKIP%s /dev/kvm 不可读写，跳过（kvm_amd 没加载？当前用户不在 kvm 组？）\n' \
            "$C_YEL" "$C_RST"
        results="$results\n  $(printf '%-15s' "$s") ${C_YEL}SKIP${C_RST}  no /dev/kvm"
        continue
    fi

    start=$SECONDS
    bash "$script" "$MODE"
    rc=$?
    dur=$((SECONDS - start))

    if [ "$rc" -eq 0 ]; then
        results="$results\n  $(printf '%-15s' "$s") ${C_GRN}PASS${C_RST}  ${dur}s"
    else
        results="$results\n  $(printf '%-15s' "$s") ${C_RED}FAIL${C_RST}  ${dur}s (rc=$rc)"
        rc_all=1
    fi
done

printf '\n%s================================================================%s\n' \
    "$C_BLD" "$C_RST"
printf '%s 汇总%s' "$C_BLD" "$C_RST"
printf "$results\n"
printf '%s================================================================%s\n' \
    "$C_BLD" "$C_RST"

if [ "$rc_all" -eq 0 ]; then
    printf '%s全部 suite 通过%s\n' "$C_GRN" "$C_RST"
else
    printf '%s有 suite 失败%s\n' "$C_RED" "$C_RST"
fi
exit $rc_all
