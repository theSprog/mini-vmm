# mini-vmm 里程碑

<!-- MILESTONES.md -->

这份清单是项目的完整路线图，目标是一台覆盖 CPU、内存、中断、时钟、总线、全模拟设备、半虚拟化设备、内核加速、设备直通、热插拔、迁移和固件的完整 VMM。每个里程碑是一项能观察到的能力，下面的勾选项是证明这项能力成立的验收证据，不是操作步骤。所有勾选项都勾上，这个里程碑才算达成。

## 约定

- **ID 用语义名，不用序号。** 插入新里程碑或调整顺序时，已有 ID 不变。代码注释、测试 suite、笔记都用 ID 引用里程碑，e2e suite 以里程碑 ID 命名（`make test <id>`）。
- **文档顺序就是一个合法的拓扑序。** 每个里程碑只依赖排在它前面的里程碑。章节按主题分组，同一章里排在前面的不一定要先做，真正的先后约束只有 `依赖`，最早什么时候能开始见下面的「层级总览」。
- **arch-distro 是一道闸门。** 排在 arch-distro 之后的里程碑都隐含依赖它，不再逐个写出。这是路线安排而不是技术依赖：先让 VMM 能承载一个完整发行版，后面的验收统一在 Arch guest 里做，fio、iperf3、perf、gcc、`linux-headers` 都能直接装。
- **snapshot 之后新增的设备，验收隐含一项：** 设备状态能被 snapshot 保存和恢复。
- **一次只推进一个里程碑。** 完成标准、工作方式和长期 invariant 见 `AGENTS.md`。
- **`参考` 列出的是权威资料。** 协议常量、寄存器布局只能从这些资料推导，不能凭记忆填写。QEMU、kvmtool、SeaBIOS 源码只作实现参考。
- **标了 `前提` 的里程碑依赖特定的 host 能力**（硬件特性、内核模块）。开始前先确认环境满足。

## 层级总览

层级是“最早可以开始的位置”：一个里程碑的层级等于它所有依赖里最大的层级加一。同一层的里程碑互不依赖，可以任选顺序。

| 层级 | 里程碑 |
|---|---|
| 0 | kvm-basics ✓ |
| 1 | linux-boot ✓ |
| 2 | legacy-devices ✓ · smp ✓ · guest-memory ✓ · event-loop ✓ · exit-stats ✓ · gdbstub ✓ |
| 3 | pci-bus ✓ |
| 4 | emu-net ✓ · emu-blk ✓ |
| 5 | pci-msi ✓ |
| 6 | system-reset ✓ |
| 7 | arch-distro ✓ |
| 8 | monitor ✓ · pvpanic ✓ · edu-dev ✓ · pcie-ecam · watchdog · cpu-model · split-irqchip ✓ · cmos-rtc · acpi-pm-timer · hpet · mem-backend ✓ · virtqueue ✓ · usernet-link ✓ · fw-cfg-seabios · iommufd-selftest |
| 9 | vm-pause · acpi-events ✓ · pci-msix ✓ · pci-bridge · pv-features · vpmu · user-lapic · nested-virt · pv-channel · tsc · guest-memfd · numa · bochs-display · usernet-dhcp ✓ · vtd-emu · amd-vi-emu · ovmf-uefi |
| 10 | pci-hotplug · pcie-aer · hyperv-enlight · guest-pv-probe · cpu-hotplug · exit-cost · kvmclock · cxl-mem · dimm-hotplug · nvme · virtio-pci ✓ · usernet-udp ✓ · vfio-user · irq-remap · pasid-sva · sev-csv · tdx |
| 11 | rt-latency · ptp-kvm · virtio-blk ✓ · virtio-net ✓ · virtio-console ✓ · virtio-scsi ✓ · virtio-input · virtio-vsock ✓ · virtio-gpu · virtio-balloon ✓ · virtio-mem ✓ · virtio-pmem ✓ · custom-virtio ✓ · ioeventfd-irqfd ✓ · usernet-tcp ✓ · viommu ✓ · sev-snp |
| 12 | qcow2 · virtio-net-mq ✓ · virtio-net-uso · virtio-mmio ✓ · virtqueue-packed ✓ · virtio-gpu-3d · vhost-vdpa ✓ · vhost-vsock ✓ · vhost-user-blk ✓ · io-uring · shmem-channel · usernet-tcp-recovery ✓ · usernet-hostfwd ✓ · usernet-ipv6 ✓ · net-stream ✓ · usb-xhci · vfio-mdev · sriov-emu · libvirt-driver · tee-io |
| 13 | virtio-net-coal · virtio-gpu-venus · vduse ✓ · vhost-net ✓ · vhost-user-reconnect · spdk-blk · virtio-fs ✓ · iothread-mq ✓ · usernet-offload ✓ · vhost-user-net ✓ · sriov-pf-driver · virtio-admin-vq · igb-sriov · guest-vfio · snapshot |
| 14 | virtio-net-rss ✓ · virtio-fs-server ✓ · switchdev · vfio-pci · guest-agent · dirty-log · live-update |
| 15 | virtio-9p ✓ · af-xdp ✓ · virtio-net-ff · iommufd-nesting · live-migration |
| 16 | vhost-migration · migration-multifd · storage-migration · migration-lab · postcopy · vfio-migration · guest-runner ✓ |
| 17 | libvirt-migration · vf-migration · virtio-fault-inject ✓ |

层级表由 `tools/check_milestones.py --write` 生成，增删里程碑或改依赖后重新生成；`make test milestones` 会检查依赖有没有写错、表有没有过时。层级只说明“能不能开始”，不是推荐顺序。

## 接下来的顺序

做完一项就从这里删掉，改变主意时直接改这里。没有列出的里程碑还没有排。

1. 全系统体检：找出偶然复杂度，每一处写明证据、改了能省什么、风险多大，由用户圈定重构的范围
2. 存储路径：qcow2 → nvme → io-uring → spdk-blk。先弄清一块虚拟磁盘怎样映射到 host 的文件；之后固定磁盘和负载，分别换设备前端、提交方式和完成通知方式，区分并发、轮询和减少 VM exit 的收益。
3. 网络路径：virtio-net-coal、virtio-net-uso。先看通知和分段在 guest 与后端之间怎样分工，再用短请求与批量传输对照延迟和 CPU 开销。
4. 设备分配：pcie-ecam → sriov-emu，再分别做 virtio-admin-vq 和 guest-vfio。区分 PF 管理 VF 与 guest 进程直接驱动 VF 两条路径。
5. 图形与输入：bochs-display → virtio-input → virtio-gpu → virtio-gpu-3d → virtio-gpu-venus。

`workloads/` 里的项目独立排期，可以和 VMM 并行推进。具体实验需要的设备和内核能力由各项目在 `前提` 中声明。

---

## 执行基础

### kvm-basics — 裸 payload 在 KVM 中运行

依赖: 无 · 参考: `linux/kvm.h`、Intel SDM / AMD APM 系统编程卷

- [x] 实模式 16 位 payload 执行 `out`/`in`，VMM 解析出正确的 port、方向、宽度和数据，`hlt` 产生 `KVM_EXIT_HLT`
- [x] 4 级恒等映射页表加 GDT 进入 64 位长模式，payload 写入 GPA 0x500000 的魔数被 host 读回，2M 页和 4K 页两种页表都通过
- [x] 内存不足、payload 与页表区重叠、未知选项都给出可操作的报错

### linux-boot — Linux 直启到 BusyBox shell

依赖: kvm-basics · 参考: `Documentation/arch/x86/boot.rst`、`asm/bootparam.h`、ACPI spec、MP spec 1.4

- [x] vmlinux（ELF）和 bzImage（64 位启动协议、内核自解压、KASLR）两种格式都能直启
- [x] boot_params 和 E820 正确；MP table 与 ACPI（RSDP → XSDT → FADT/DSDT/MADT）同时提供，两份表里的 CPU 数、IOAPIC 和 IRQ 映射一致
- [x] 经 initramfs 进入 BusyBox shell，串口是中断驱动的双向控制台
- [x] `poweroff -f`（ACPI S5）、panic 后重启（i8042 reset）、`Ctrl-A x` 三条退出路径都能让 VMM 正常退出

### legacy-devices — PC 传统设备让驱动探测零超时

依赖: linux-boot · 参考: 16550A datasheet、8254 / MC146818 / 8042 datasheet、ACPI spec

- [x] 16550A、CMOS RTC、i8042、ACPI PM 都被驱动探测到，没有一次探测超时；8250 variants 探测下串口始终表现为 16550A
- [x] PIT 由 KVM 内核态处理，不落到用户态；未注册的端口读回 0xFF；S5 关机按 guest 的两次写入完成
- [x] `reboot -f` 经 i8042 的 0xFE 脉冲退出

### smp — 多 vCPU

依赖: linux-boot · 参考: `linux/kvm.h`、AMD APM CPUID 拓扑章节、ACPI MADT

- [x] `--smp N`（1 到 32）每个 vCPU 一个线程，AP 经 INIT/SIPI 启动，guest 报告的 CPU 数等于 N
- [x] CPUID 拓扑字段按 vCPU 改写，每个 vCPU 的 APIC ID 互不相同
- [x] 停机没有竞态：任何 vCPU 睡在 HLT 里时，退出请求都能让所有线程结束

---

## 通往发行版

### guest-memory — 多 slot 内存布局与带检查的访问 API

依赖: linux-boot · 参考: `linux/kvm.h`（`KVM_SET_USER_MEMORY_REGION`）、`asm/bootparam.h`（E820）

- [x] guest RAM 可以超过 3 GiB：4 GiB 以下留出 MMIO hole，超出部分放到 4 GiB 以上，分成多个 memslot，E820 与 memslot 一致
- [x] 所有 guest 地址访问都经过一个带长度的 GPA → HVA 接口，检查整数溢出、跨 slot、越界，返回错误而不是指针
- [x] 单元测试覆盖跨 slot 边界、溢出、零长度，并且每类错误都有一个故意写错的 mutant 能让测试变红
- [x] 原来直接调用 GPA → HVA 的地方全部换成新接口

### event-loop — 独立于 vCPU 的事件循环

依赖: linux-boot · 参考: `epoll(7)`、`eventfd(2)`

- [x] 一个基于 `epoll` 的 I/O 线程负责后端 fd（TAP、磁盘、socket），vCPU 线程不再阻塞在后端 I/O 上
- [x] 后端完成事件能安全地更新设备状态并注入中断，加锁顺序写进代码注释，和 `io_lock`、串口锁的已有顺序不冲突
- [x] 串口输入改由事件循环驱动后，现有 e2e 全部通过

### exit-stats — 按设备统计 VM exit

依赖: linux-boot

- [x] VMM 按设备、按 exit 类型（PIO / MMIO / HLT 等）统计次数，退出时输出，也可以写到指定文件
- [x] 统计本身对 guest 无副作用，打开和关闭统计时 guest 行为一致

后面全模拟设备、VirtIO、vhost 之间的性能对比都靠这个手段。

### gdbstub — 用 gdb 调试 guest 内核

依赖: linux-boot · 参考: GDB Remote Serial Protocol、`linux/kvm.h`（`KVM_SET_GUEST_DEBUG`、`KVM_TRANSLATE`）

- [x] gdb 经 TCP 连接 VMM，加载 vmlinux 符号后能在 `start_kernel` 停下
- [x] 软件断点、硬件断点、单步、继续都正确；停下时所有 vCPU 一起停
- [x] 读写寄存器和内存（GVA 经页表翻译到 GPA）正确，每个 vCPU 在 gdb 里是一个线程

放在 arch-distro 之前，是为了让后面排查发行版启动问题时有单步和断点可用。

### pci-bus — PCI host bridge、配置空间与 BAR

依赖: guest-memory · 参考: PCI Local Bus Spec 3.0、`linux/pci_regs.h`、ACPI spec（PNP0A03、`_CRS`、`_PRT`）

- [x] 通过 0xCF8/0xCFC 访问配置空间，guest `lspci` 看到 host bridge 和 VMM 注册的设备
- [x] BAR 大小探测（写全 1 读回）符合规范，VMM 按固件职责预分配的 BAR 地址落在 MMIO hole 里，访问能路由到对应设备，guest 改写 BAR 或关闭 decode 后路由跟着变
- [x] DSDT 描述 host bridge 的地址窗口，guest 不需要重新分配资源
- [x] `_PRT` 和 MP table 的 PCI 中断路由一致：ACPI 和 `acpi=off` 两种启动下 guest 给同一个设备分到同一个 IOAPIC GSI

### emu-net — e1000 网卡

依赖: pci-bus, event-loop · 参考: Intel 8254x Family of Gigabit Ethernet Controllers Software Developer's Manual（`ref/8254x_GBe_SDM.pdf`）、Linux `drivers/net/ethernet/intel/e1000/`；实现参考 QEMU `hw/net/e1000.c`

全模拟设备复刻 QEMU 的传统做法：VMM 逐个寄存器模拟一块真实存在的硬件，guest 用原厂驱动，完全不知道自己在虚拟机里。选 e1000 和 AHCI，是因为它们是 QEMU q35 的默认网卡和磁盘控制器，同一个 guest 可以放到 QEMU 里跑同样的负载作对照；两者的数据面都是描述符环加 DMA，正好和后面的 virtqueue 对比。

- [x] guest e1000 驱动完成探测：从 EEPROM 读出 VMM 配置的 MAC，链路状态为 up
- [x] TX 和 RX 描述符环经 DMA 读写 guest 内存，每个描述符的地址和长度都经 guest-memory 接口检查
- [x] 中断原因寄存器（ICR/IMS/IMC）语义正确，INTx 经 IOAPIC 送达，guest `/proc/interrupts` 计数和收发包数对得上
- [x] 网络后端是 TAP，后端接口和设备模型分离，后面的网卡设备直接复用
- [x] guest 与 host 能互相 ping 通并完成 TCP 传输

### emu-blk — AHCI 磁盘控制器

依赖: pci-bus · 参考: `ref/` 下的 Serial ATA AHCI 1.3.1、Serial ATA Revision 3.0（FIS 布局）、ATA8-ACS r4a，Linux `drivers/ata/ahci.c`、`libahci.c`、`libata-core.c`；实现参考 QEMU `hw/ide/ahci.c`

- [x] HBA 复位、端口枚举、IDENTIFY DEVICE 正确，guest 识别出磁盘型号和容量
- [x] 命令列表、FIS、PRDT 经 DMA 访问 guest 内存，PRDT 的每个分段都单独检查
- [x] 支持 READ/WRITE DMA EXT 和 FLUSH CACHE EXT；guest `mkfs` 加 `mount` 后写入的文件，host 侧读镜像校验一致
- [x] 磁盘后端是 raw 镜像文件，后端接口和设备模型分离，后面的块设备直接复用
- [x] guest 能从这块盘启动（`root=/dev/sda`）
- [x] NCQ：Linux 以深度 32 使用 READ/WRITE FPDMA QUEUED，出错时经日志 10h 定位出错的命令并恢复

### pci-msi — MSI 中断

依赖: emu-blk · 参考: PCI Local Bus Spec 3.0 MSI 章节、`linux/kvm.h`（`KVM_SIGNAL_MSI`）

- [x] PCI 层提供通用的 MSI capability，emu-blk 启用后 guest 切换到 MSI，`/proc/interrupts` 显示 PCI-MSI
- [x] guest 关闭 MSI 后回到 INTx，设备照常工作
- [x] MSI 地址和数据非法时有诊断输出，不会静默丢弃中断

### system-reset — 整机复位

依赖: smp, emu-net, emu-blk, pci-msi · 参考: `linux/kvm.h`（`KVM_GET/SET_REGS`、`SREGS`、`XSAVE`、`XCRS`、`MSRS`、`LAPIC`、`MP_STATE`、`VCPU_EVENTS`、`DEBUGREGS`、`IRQCHIP`、`PIT2`，`KVM_IRQ_LINE`）、host 内核 `arch/x86/kvm/ioapic.c` 与 `i8259.c`、8042 datasheet

guest 请求复位时，VMM 在同一个进程里把整机带回上电状态再启动 guest，相当于按下真机的 reset 键。要做到这一点，必须先说清"上电状态"由哪几部分组成：vCPU 和内核态中断控制器的状态、中断线电平、用户态设备的寄存器、装载进内存的启动镜像。snapshot 里程碑保存和恢复的也是这几部分，用的是同一组 ioctl。

- [x] guest 经 i8042 请求复位后，所有 vCPU、内核态 PIC/IOAPIC/PIT、中断线电平和用户态设备都回到上电状态，内核和 initrd 重新装载后 guest 再次启动；磁盘镜像和 TAP 在复位前后保持打开
- [x] BusyBox guest 在 `--smp 4` 下连续 `reboot -f` 多次，每次都重新进入 shell，所有 AP 都重新上线，每次启动的设备探测结果一致
- [x] `--no-reboot` 时复位请求让 VMM 退出，guest panic（`panic=-1`）不会无限重启
- [x] gdb 连接跨越复位保持，复位前设下的软件断点在下一次启动时仍然命中

### arch-distro — 启动完整的 Arch Linux

依赖: emu-net, pci-msi, smp, exit-stats, system-reset

VMM 要能像 QEMU 一样承载一个未经裁剪的发行版。Arch 官方内核是一份和 BusyBox 测试内核完全不同的配置，能顺带检验“VMM 不假设 guest 内核配置”这条原则。

- [x] 磁盘镜像由仓库脚本用 `pacstrap` 生成，同一份脚本重跑得到等价的镜像
- [x] 用 Arch 官方 `linux` 包的 vmlinuz 和 initramfs 直启，不经 bootloader，rootfs 在 emu-blk 的磁盘上
- [x] systemd 启动到串口 login 提示符，登录后 `systemctl is-system-running` 为 `running`；出现失败的 unit 时，每一个都要查明原因，属于 VMM 的问题就修掉
- [x] guest dmesg 里没有设备探测超时
- [x] 经 e1000 拿到网络配置，`pacman -Syu` 和安装软件包成功
- [x] 在 `--smp 4`、2 GiB 以上内存下稳定运行
- [x] `systemctl poweroff` 和 `systemctl reboot` 都正常完成；关机后再次启动，文件系统不需要 fsck 修复
- [x] 在 Arch guest 里用 fio 和 iperf3 跑固定负载，用 exit-stats 记录 emu-blk 每次 IO、emu-net 每个包的 exit 次数，作为后面 VirtIO、vhost 对比的基线

`pacman -Syu` 的自动验收用 host 上的本地仓库（同一快照的包和签名，guest 照样按 archlinux-keyring 校验），因为外网会断、上游版本每天在变，测试结果不能随它们变化。真实外网的安装放在 `ARCH_DISTRO_ONLINE=1` 开启的用例里，guest 经 pasta 接到 host 网络。

mkinitcpio 的 autodetect hook 按构建机（host）的 sysfs 挑选模块，在 host 上生成的 initramfs 装的是 host 的驱动，不一定有 guest 挂根要用的。当前 Arch 内核把 `ahci`、`sd_mod`、`ext4` 编进了内核，不受影响；`tools/build_arch_image.sh` 仍在 `MODULES` 里显式列出它们，防止 Arch 以后把它们改成模块。`e1000` 是模块，switch_root 之后由根文件系统里的 udev 加载，不需要进 initramfs。

---

## 控制面与平台设备

### monitor — 运行时控制接口

依赖: event-loop

- [x] VMM 在 unix socket 上提供按行的文本命令，能查询运行状态、vCPU 信息和 exit-stats，能让 VMM 退出
- [x] 未知命令和参数错误返回明确的错误信息，不影响 guest 运行
- [x] 命令注册接口和具体命令分离，后面的热插拔、迁移、balloon 等里程碑直接往上加命令

### vm-pause — 暂停与继续运行

依赖: monitor, smp · 参考: `linux/kvm.h`（`KVM_KVMCLOCK_CTRL`、`immediate_exit`）

保存状态、迁移、换掉 VMM 进程都要先让虚拟机停在一个确定的位置：没有 vCPU 在运行，也没有哪个 I/O 线程还在读写 guest 内存。只停 vCPU 不够，已经提交的磁盘请求仍会往 guest 内存里写。

- [ ] monitor 命令暂停 VM：所有 vCPU 停在 `KVM_RUN` 外，后端 I/O 全部排空，暂停期间 guest 内存的内容不再变化
- [ ] 恢复后 guest 继续运行，磁盘和网络读写中暂停也不丢数据，guest 不报 soft lockup
- [ ] 可以让 VM 启动后停在第一条指令之前，等 monitor 命令再运行；暂停期间 `info status` 等查询照常可用

### acpi-events — ACPI 事件通知

依赖: monitor · 参考: ACPI spec（SCI、PM1 事件寄存器、GPE、Notify）

- [x] SCI 中断接通，PM1 事件寄存器的状态位和使能位语义正确
- [x] monitor 发出关机请求后，VMM 置电源按钮事件，Arch guest 的 systemd-logind 走完正常关机流程

### pvpanic — guest panic 通知

依赖: legacy-devices · 参考: QEMU `docs/specs/pvpanic.rst`、Linux `drivers/misc/pvpanic/`

- [x] 提供 pvpanic 设备（ISA 端口加 ACPI 描述），guest pvpanic 驱动完成绑定
- [x] guest panic 时 VMM 记录 panic 事件，退出码能区分 panic 和正常重启

### edu-dev — 教学 PCI 设备与自己写的 guest 驱动

依赖: pci-msi · 参考: `linux/pci_regs.h`、Linux `Documentation/PCI/pci.rst`、`Documentation/core-api/dma-api.rst`；设计思路参考 QEMU `hw/misc/edu.c`

guest 侧内核模块这条线的起点。设备的寄存器规范由本项目自己定义并写进仓库，VMM 侧和 guest 侧的代码都在自己手里，任何一侧出问题都能直接加诊断。后面 MSI-X、IOMMU、SR-IOV 的验证都以它为试验台。

- [x] 设备规范文档写明寄存器布局、DMA 引擎和中断语义
- [x] guest 驱动模块在 Arch guest 里用 `linux-headers` 编译和加载，探测设备、映射 BAR、注册字符设备
- [x] DMA 引擎能在 guest 内存和设备内部缓冲区之间双向搬运数据，驱动用 DMA API 分配缓冲区，结果校验一致
- [x] INTx 和 MSI 两种中断都能完成一次“提交命令 → 设备完成 → 中断 → 驱动确认”的闭环
- [x] 模块卸载后没有资源泄漏，重复加载卸载 100 次行为一致

### pci-msix — MSI-X 中断

依赖: edu-dev · 参考: PCI Local Bus Spec 3.0 MSI-X 章节

- [x] PCI 层提供通用的 MSI-X capability，table 和 PBA 位于 BAR 中
- [x] edu-dev 驱动用 `pci_alloc_irq_vectors` 申请多个 vector，每个 vector 独立计数
- [x] 单个 vector 的 mask、function mask 和 pending 位语义正确：mask 期间到来的中断在 unmask 后补发

### pcie-ecam — PCIe 扩展配置空间

依赖: pci-bus · 参考: PCIe Base Spec（ECAM、Function Level Reset）、PCI Firmware Spec（MCFG）、Linux `drivers/pci/pci.c` 的 `pcie_reset_flr`

- [ ] 提供 MCFG 表和 ECAM MMIO 窗口，guest 能读写 0x100 以上的扩展配置空间
- [ ] guest `lspci -vvv` 能遍历扩展 capability 链
- [ ] virtio 设备带 PCIe capability 并支持 FLR：guest 往 sysfs 的 `reset` 写 1，驱动的 `reset_prepare`、`reset_done` 被调用，之后设备照常工作；这一步也是故障注入工具的一种管理操作

### pci-bridge — PCIe root port 与多级总线

依赖: pcie-ecam · 参考: PCI-to-PCI Bridge Architecture Spec 1.2、PCIe Base Spec（Root Port）

- [ ] root port 使用 type 1 配置头，guest 能分配次级总线号并枚举挂在它后面的设备，`lspci -t` 显示正确的树
- [ ] bridge 的 I/O、内存、预取内存窗口按 guest 的配置转发访问，窗口外的访问不会到达下游设备

### pci-hotplug — PCIe 原生热插拔

依赖: pci-bridge, pci-msix, monitor · 参考: PCIe Base Spec（Slot Capabilities、Hot-Plug）、Linux `drivers/pci/hotplug/pciehp*`

拔出要求设备挂上去的东西都能撤下来，而 VMM 的各类登记目前只有登记没有注销：I/O 总线的地址区间、整机复位回调、PCI 总线上的设备槽、GSI 路由表里的 MSI 路由、交给 KVM 的 ioeventfd 和 irqfd，设备对象本身也按进程生命周期分配、从不释放。这些注销接口跟着本里程碑一起设计，因为难点只有热拔出才有：撤下时 vCPU 线程可能正在这个区间里分发 exit，I/O 线程可能正在处理这个设备的 fd，KVM 可能正在用它的 eventfd 投递，注销必须等这些引用都放下之后才能释放对象。只在进程退出时调用的拆除路径碰不到这种并发，验证不了注销的正确性。

- [ ] monitor 命令在 root port 上插入设备，guest pciehp 识别、分配资源并加载驱动，设备可用
- [ ] monitor 命令请求拔出设备，guest 停用驱动并确认后 VMM 才释放设备
- [ ] 插拔 50 个来回后 guest 和 VMM 都没有资源泄漏

### pcie-aer — PCIe 错误上报与恢复

依赖: pci-bridge, monitor, edu-dev · 参考: PCIe Base Spec（Advanced Error Reporting、Downstream Port Containment）、Linux `Documentation/PCI/pcieaer-howto.rst`、`Documentation/PCI/pci-error-recovery.rst`

真实设备会出错：链路训练失败、TLP 校验错、设备自己报不可纠正错误。PCIe 用 AER 把错误报告给 root port，再由 root port 中断通知系统软件；DPC 在下游端口直接切断链路，防止坏数据继续扩散。直通设备出错时，VMM 要把这套报告转交给 guest，guest 的驱动才有机会恢复。

- [ ] root port 和 edu-dev 带 AER extended capability，monitor 命令能给指定设备注入可纠正和不可纠正错误，guest 的 AER 驱动按错误源寄存器找到设备并打印错误类型
- [ ] edu-dev 的 guest 驱动实现 `pci_error_handlers`，不可纠正错误之后走完 error_detected、slot_reset、resume，设备恢复工作
- [ ] root port 带 DPC capability，触发 containment 后链路断开、驱动收到通知，解除后设备重新枚举并工作

### watchdog — i6300esb 看门狗

依赖: pci-bus · 参考: Intel 6300ESB I/O Controller Hub datasheet（watchdog 章节）、Linux `drivers/watchdog/i6300esb.c`

- [ ] guest i6300esb 驱动绑定，systemd 能按配置喂狗
- [ ] guest 停止喂狗后，VMM 按配置执行复位、关机或只记录事件

---

## CPU 虚拟化

### cpu-model — CPUID 与 MSR 策略

依赖: smp · 参考: Intel SDM / AMD APM（CPUID、MSR）、`linux/kvm.h`（`KVM_SET_CPUID2`、`KVM_X86_SET_MSR_FILTER`、`KVM_CAP_X86_USER_SPACE_MSR`）

- [ ] 可以按配置屏蔽或保留 CPUID feature，guest `/proc/cpuinfo` 与配置一致，所有 vCPU 看到的 feature 相同
- [ ] 可以选一个固定的 CPU 型号，guest 看到的 CPUID 只由型号决定，不随 host 变化；host 缺少其中的 feature 时启动失败并列出缺哪些。能查询当前 host 支持哪些型号
- [ ] 指定的 MSR 经 MSR filter 交给用户态处理并有日志，guest 访问未知 MSR 时的行为（注入 #GP 或忽略）是配置决定的，不是偶然结果

### pv-features — KVM 半虚拟化特性

依赖: cpu-model · 参考: Linux `Documentation/virt/kvm/x86/cpuid.rst`、`msr.rst`

- [ ] kvmclock、steal time、PV EOI、PV TLB flush、PV sched yield 都可以单独开关，开启 `KVM_CAP_ENFORCE_PV_FEATURE_CPUID` 后，没有声明的特性 guest 用不了
- [ ] 每项开关前后，用 exit-stats 或 guest 统计（`/proc/stat` 的 steal 等）对比出可观察的差异，结论写进笔记

### hyperv-enlight — Hyper-V 半虚拟化接口

依赖: pv-features · 参考: Microsoft Hypervisor Top Level Functional Specification、Linux `Documentation/virt/kvm/api.rst`（`KVM_GET_SUPPORTED_HV_CPUID`、`KVM_CAP_HYPERV_SYNIC2`）、Linux `arch/x86/kvm/hyperv.c`、`arch/x86/hyperv/`

KVM 除了自己的 PV 接口，还实现了一套 Hyper-V 的接口：Windows guest 只认它，Linux guest 检测到它也会使用。它和 KVM PV 解决的是同一批问题（时钟、定时器、IPI、TLB flush），设计却不同，对照着看能看清每一项到底省掉了什么。

- [ ] 按 `KVM_GET_SUPPORTED_HV_CPUID` 暴露 Hyper-V 的 CPUID 叶子，Linux guest 报告检测到 Hyper-V，并使用 reference TSC page 作 clocksource、SynIC timer 作 clockevent
- [ ] PV IPI、PV TLB flush 两项可以单独开关，开关前后用 exit-stats 对比出差异，结论写进笔记
- [ ] 同一项功能和 KVM PV 接口（kvmclock、PV TLB flush）各开一次，对比 guest 选择了哪一个、为什么，写进笔记

### guest-pv-probe — guest 模块验证 PV 接口

依赖: pv-features, edu-dev

- [ ] guest 模块读取 steal time 结构，host 侧制造 CPU 争用时 steal 值随之增长
- [ ] 每个 PV 特性关闭时，模块能检测到它不可用

### vpmu — 虚拟 PMU

依赖: cpu-model · 参考: Intel SDM / AMD APM 性能监控章节、Linux `arch/x86/kvm/pmu.c`

- [ ] guest `perf stat` 能统计 cycles 和 instructions，数值量级合理
- [ ] 关闭 vPMU 时 guest 的 perf 报告硬件事件不可用，而不是给出错误数值
- [ ] host 加载 kvm_amd（或 kvm_intel）时打开 `enable_mediated_pmu`，对比 mediated vPMU（计数器在 guest 运行时直接交给它）和基于 host perf event 的模拟在 PMI、计数器读写上的 exit 和数值精度，结论写进笔记

### split-irqchip — 中断控制器搬到用户态

依赖: legacy-devices, exit-stats · 参考: `linux/kvm.h`（`KVM_CAP_SPLIT_IRQCHIP`、`KVM_EXIT_IOAPIC_EOI`）、82093AA IOAPIC datasheet、8259A datasheet、8254 datasheet、PIIX4 datasheet（ELCR 与端口 0x61），均在 `ref/`

现在 PIC、IOAPIC、PIT 都由 KVM 内核态模拟。split 模式下 LAPIC 留在内核，其余由 VMM 自己实现，这是亲手写一遍中断控制器的机会。

- [x] 启动参数可以在内核 irqchip 和 split irqchip 之间切换，两种模式下现有 e2e 全部通过
- [x] split 模式下 PIC、IOAPIC、PIT 都在用户态，电平触发中断的 EOI 经 `KVM_EXIT_IOAPIC_EOI` 正确处理
- [x] 两种模式下对比启动过程的用户态 exit 次数和 TSC 校准路径，结论写进笔记
- [x] guest 以 `noapictimer` 启动、由 PIT 承担 tick，host 过载时对比补发策略开关下的 guest tick 计数与时间漂移：内核 PIT 用 `KVM_REINJECT_CONTROL` 开关，用户态 PIT 自己实现同样的两种策略，结论写进笔记

### user-lapic — LAPIC 也搬到用户态

依赖: split-irqchip · 参考: Intel SDM Vol. 3A 第 11 章（APIC）、AMD APM Vol. 2 第 16 章（APIC）、`linux/kvm.h`（`KVM_INTERRUPT`、`KVM_EXIT_HLT`、`kvm_run` 的 `request_interrupt_window`/`ready_for_interrupt_injection`/`if_flag`/`cr8`/`apic_base`）、`Documentation/virt/kvm/api.rst`

对应 QEMU 的 `kernel-irqchip=off`：KVM 里不再有任何中断控制器，HLT 以 `KVM_EXIT_HLT` 退出到 VMM，中断经 `KVM_INTERRUPT` 注入，TPR 经 `kvm_run->cr8` 同步。split-irqchip 写好的 PIC、IOAPIC、PIT 原样复用，新增的只有 LAPIC。这种模式下 irqfd 不可用，只作为学习和对照用的模式，后面的 ioeventfd、vhost 里程碑仍在内核或 split 模式下运行。

- [ ] `--kernel-irqchip off` 下现有 e2e 全部通过，SMP 的 AP 由用户态 LAPIC 的 INIT/SIPI 唤醒，vCPU 在 HLT 时由 VMM 让线程睡眠、来中断时唤醒
- [ ] LAPIC 定时器的 periodic、one-shot、TSC-deadline 三种模式都能被 guest 使用，IPI 与 EOI 的语义正确
- [ ] 与内核 LAPIC 对比 EOI、IPI、定时器中断的用户态 exit 次数和延迟，说明 APICv/AVIC 省掉了哪些 exit，结论写进笔记

### cpu-hotplug — CPU 热插拔

依赖: acpi-events, smp · 参考: ACPI spec（Processor 设备、GPE、`_STA`、`_EJ0`）、QEMU `docs/specs/acpi_cpu_hotplug.rst`

- [ ] MADT 声明可能存在的最大 CPU 数，DSDT 里有对应的 Processor 设备和 GPE 处理方法
- [ ] monitor 命令加入 vCPU 后，guest 收到 ACPI 通知并能把新 CPU online
- [ ] guest offline 后 monitor 命令拔出 vCPU，VMM 回收线程和 KVM vCPU 状态

### nested-virt — 嵌套虚拟化

依赖: cpu-model · 参考: AMD APM SVM 章节、Linux `Documentation/virt/kvm/x86/nested-vmx.rst` 和 `arch/x86/kvm/svm/nested.c`

前提: host KVM 开启 nested（`kvm_amd nested=1` 或 `kvm_intel nested=1`）。

- [ ] cpu-model 向 guest 暴露 SVM（或 VMX），guest 里出现 `/dev/kvm`
- [ ] guest 里运行 minivmm，启动一个 BusyBox L2 guest 并通过 kvm-basics、linux-boot 的 e2e

### pv-channel — guest 与 VMM 之间的自定义通道

依赖: edu-dev, cpu-model · 参考: `linux/kvm.h`（`KVM_EXIT_HYPERCALL`、`KVM_CAP_EXIT_HYPERCALL`、MSR filter）、host 内核 `arch/x86/kvm/x86.c` 的 `kvm_emulate_hypercall()`

- [ ] guest 模块分别用 PIO、MMIO、自定义 MSR 三种方式向 VMM 发请求，VMM 收到并回复
- [ ] guest 模块执行 `vmmcall`（或 `vmcall`），依据 host 内核源码查明 KVM 在内核态处理了哪些 hypercall、`KVM_CAP_EXIT_HYPERCALL` 能把哪些交给用户态，结论写进笔记

### exit-cost — 测量每类 exit 的代价

依赖: pv-channel, exit-stats

exit-stats 回答“exit 了多少次”，这个里程碑回答“每次 exit 有多贵”。

- [ ] guest 模块关中断循环执行 `cpuid`、内核态处理的 PIO、用户态处理的 PIO、MMIO、MSR、hypercall，用 TSC 算出每类操作的平均周期数
- [ ] 结果表区分“在 KVM 内核态处理”和“返回 VMM 用户态处理”两条路径，写进笔记

### rt-latency — vCPU 的实时延迟

依赖: exit-cost, smp · 参考: rt-tests（cyclictest）、Linux `Documentation/virt/kvm/halt-polling.rst`、`Documentation/virt/guest-halt-polling.rst`、`Documentation/virt/kvm/api.rst`（`KVM_CAP_X86_DISABLE_EXITS`）

吞吐看平均值，实时负载看最坏的那一次。vCPU 线程被 host 调度走、HLT 之后唤醒太慢、一次长 exit，都会变成 guest 里一个延迟尖刺。这个里程碑把这些来源一项项拿掉，看尾延迟怎么变。

- [ ] vCPU 线程可以绑到指定的 host CPU，guest 里 cyclictest 的最大延迟在绑核前后可以对比
- [ ] 分别调整 host 的 halt-polling（`halt_poll_ns`）和 guest 的 cpuidle-haltpoll，对比延迟和 host CPU 占用
- [ ] 独占核场景下用 `KVM_CAP_X86_DISABLE_EXITS` 关掉 HLT、PAUSE 的 exit，对比延迟；结论写进笔记

---

## 时钟与定时器

guest 的时间由两类部件拼成：clocksource 回答“现在几点”，要求单调、精确、读起来便宜；clockevent 负责“到点叫醒我”，靠定时中断。这一章把 x86 上 guest 能用的每一种都做一遍：模拟的 RTC、ACPI PM timer、HPET 每读一次都要 exit，TSC 由硬件直接给出但需要 VMM 定好频率和偏移，kvmclock 是 KVM 为了让 TSC 在虚拟机里可靠而加的一层。PIT 和 LAPIC timer 由 KVM 内核态提供，PIT 的用户态实现在 split-irqchip 里做。

### cmos-rtc — RTC 中断与时间写回

依赖: legacy-devices · 参考: MC146818 datasheet、Linux `drivers/rtc/rtc-cmos.c`、ACPI spec（FADT 的 RTC 字段）

- [ ] periodic、alarm、update-ended 三种中断按寄存器 A/B 的配置经 IRQ8 送达，读寄存器 C 清除标志
- [ ] `rtcwake -m on -s 3` 在 3 秒后被 alarm 中断唤醒返回
- [ ] `hwclock --systohc` 写入的时间被 VMM 记成相对 host 时间的偏移，guest 重启后 `hwclock --show` 读回一致；更新周期中的 UIP 位语义正确

### acpi-pm-timer — ACPI PM timer

依赖: legacy-devices · 参考: ACPI spec（PM Timer、FADT `PM_TMR_BLK` 与 `TMR_VAL_EXT`）

- [ ] FADT 声明 `PM_TMR_BLK`，计数器按 3.579545 MHz 从 host 单调时钟换算，位宽与 `TMR_VAL_EXT` 一致，回绕正确
- [ ] guest 的可用 clocksource 里出现 `acpi_pm`，切换过去后 `sleep 60` 的耗时与 host 一致
- [ ] exit-stats 显示每次读取都是一次用户态 PIO exit；有无 PM timer 时 guest 的 TSC 校准路径不同，结论写进笔记

### hpet — 高精度事件定时器

依赖: legacy-devices · 参考: IA-PC HPET Specification 1.0a、ACPI HPET 表

- [ ] 提供 HPET 表和 MMIO 寄存器，guest 的可用 clocksource 里出现 hpet，切换过去后计时与 host 墙钟一致
- [ ] guest 把 HPET 用作 clockevent 时定时中断准确；legacy replacement 模式下通知 KVM 的 PIT 让出 IRQ0（`KVM_PIT_FLAGS_HPET_LEGACY`）

### tsc — TSC 虚拟化

依赖: cpu-model · 参考: AMD APM / Intel SDM（TSC、invariant TSC 的 CPUID 位、TSC ratio / TSC scaling、TSC-deadline）、`linux/kvm.h`（`KVM_SET_TSC_KHZ`、`KVM_GET_TSC_KHZ`、`KVM_CAP_TSC_CONTROL`）、Linux `Documentation/virt/kvm/x86/timekeeping.rst`

前提: 指定与 host 不同的 TSC 频率需要硬件 TSC scaling，开始前查 `KVM_CAP_TSC_CONTROL`。

- [ ] 命令行指定的 TSC 频率在 guest 里生效（`tsc: Detected ... MHz`），所有 vCPU 一致
- [ ] invariant TSC 的 CPUID 位打开和关闭时，guest 对 tsc clocksource 的稳定性判定和最终选用的 clocksource 不同，与内核源码里的判定条件对得上
- [ ] 多 vCPU 之间 TSC 单调：guest 里跨 CPU 迁移的线程连续读 TSC 不回退，dmesg 没有 TSC 不同步的警告
- [ ] TSC-deadline 的 CPUID 位打开和关闭时，guest 的 LAPIC clockevent 分别是 deadline 模式和 oneshot 模式

### kvmclock — KVM 半虚拟化时钟

依赖: vm-pause, pv-features, tsc, acpi-pm-timer, hpet · 参考: Linux `Documentation/virt/kvm/x86/msr.rst`、`timekeeping.rst`、`arch/x86/include/asm/pvclock-abi.h`、`linux/kvm.h`（`KVM_GET_CLOCK`、`KVM_SET_CLOCK`）

- [ ] guest 模块直接读取 pvclock 结构，算出的时间和 guest 时钟一致；master clock 生效时 `PVCLOCK_TSC_STABLE_BIT` 置位，失效的条件依据 host 内核源码写进笔记
- [ ] `KVM_GET_CLOCK` 读到的值和 guest 内读到的 kvmclock 一致
- [ ] monitor 暂停 VM 期间 guest 时间的走法（停住，或恢复后追上墙钟）由配置决定，两种都能观察到
- [ ] 用户态循环调用 `clock_gettime`，依次切换 `current_clocksource` 到 tsc、kvm-clock、hpet、acpi_pm，测出每次读取的成本并结合 vDSO 能否处理解释差异，结论写进笔记

### ptp-kvm — guest 与 host 精确对时

依赖: kvmclock · 参考: Linux `drivers/ptp/ptp_kvm_x86.c`、host 内核 `arch/x86/kvm/x86.c` 的 `KVM_HC_CLOCK_PAIRING` 处理

前提: `KVM_HC_CLOCK_PAIRING` 要求 host 的 clocksource 是 KVM 能配对的类型，开始前依据 host 内核源码确认并检查 host 的 `current_clocksource`。

- [ ] guest 加载 `ptp_kvm` 后出现 `/dev/ptp0`，`phc_ctl` 读到的时间和 host 墙钟一致
- [ ] guest 的 chrony 以 `/dev/ptp0` 为唯一时间源，稳定后 `chronyc tracking` 报告的偏差在微秒量级

---

## 内存虚拟化

### mem-backend — guest 内存后端

依赖: guest-memory · 参考: `memfd_create(2)`、`Documentation/admin-guide/mm/hugetlbpage.rst`、`mbind(2)`

- [x] guest RAM 可以选择匿名内存、memfd 或 hugetlb memfd 作为后端，两种 memfd 后端都可以把 fd 交给其他进程共享
- [x] 使用大页后端时 host `/proc/meminfo` 的大页用量与 guest RAM 对得上
- [x] 支持启动时预分配并锁定内存

### guest-memfd — 私有内存与共享/私有转换

依赖: mem-backend · 参考: Linux `Documentation/virt/kvm/api.rst`（`KVM_CREATE_GUEST_MEMFD`、`KVM_SET_USER_MEMORY_REGION2`、`KVM_SET_MEMORY_ATTRIBUTES`、`KVM_EXIT_MEMORY_FAULT`、`KVM_CAP_EXIT_HYPERCALL`）、`virt/kvm/guest_memfd.c`、`tools/testing/selftests/kvm/x86/private_mem_conversions_test.c`

前提: host 内核提供 `KVM_CAP_GUEST_MEMFD` 和 `KVM_CAP_MEMORY_ATTRIBUTES`，并且 `KVM_CAP_VM_TYPES` 包含 `KVM_X86_SW_PROTECTED_VM`（内核要开 `CONFIG_KVM_SW_PROTECTED_VM`，发行版内核一般不开）。开始前用 `KVM_CHECK_EXTENSION` 逐个查。

在这之前，guest 的每一页 VMM 都能 mmap 读写。机密虚拟机（SEV-SNP、TDX）要求一部分 guest 内存连 VMM 也碰不到，KVM 为此提供 guest_memfd：一个只交给 KVM 的 fd，默认不能被用户态映射。同一段 GPA 同时挂共享后端（普通 mmap 内存）和私有后端（guest_memfd），由这段 GPA 的内存属性决定 guest 访问哪一份。这个里程碑在 `KVM_X86_SW_PROTECTED_VM` 上做，不需要加密硬件：这种 VM 只隔离映射、不加密，正好把 memslot、属性和转换这套机制单独拿出来学。sev-csv 扩展到 SNP 时复用这里的实现。

- [ ] VMM 用 `KVM_SET_USER_MEMORY_REGION2` 给一段 GPA 同时挂共享内存和 guest_memfd，long64 payload 在这段内存上运行
- [ ] 同一个 GPA 在共享和私有之间切换时，guest 读到的是对应后端的内容：VMM 写进共享映射的数据只在共享状态下被 guest 看到，guest 在私有状态下写入的数据 VMM 从共享映射读不到
- [ ] guest 经 `KVM_HC_MAP_GPA_RANGE` 超级调用请求转换（`KVM_CAP_EXIT_HYPERCALL` 让它退出到用户态），VMM 用 `KVM_SET_MEMORY_ATTRIBUTES` 完成转换后 guest 继续运行
- [ ] 出现 `KVM_EXIT_MEMORY_FAULT` 时 VMM 打印 GPA、长度和 flags，不静默退出；触发它的条件依据 host 内核 `arch/x86/kvm/mmu/mmu.c` 确认后构造用例
- [ ] host 内核支持 `GUEST_MEMFD_FLAG_MMAP` 时（查 `KVM_CAP_GUEST_MEMFD_FLAGS`），guest RAM 可以只用一个可映射的 guest_memfd 作后端，Linux guest 启动到 shell

### numa — NUMA 拓扑

依赖: mem-backend, smp · 参考: ACPI spec（SRAT、SLIT）

- [ ] 提供 SRAT 和 SLIT，guest `numactl -H` 显示的节点、CPU 归属和距离与配置一致
- [ ] 每个 guest 节点的内存可以绑定到指定的 host 节点，vCPU 线程可以绑定到指定的 host CPU

### cxl-mem — CXL 内存扩展

依赖: numa, pci-bridge, mem-backend · 参考: CXL Specification（Type 3 设备、HDM decoder、mailbox、CDAT）、ACPI CEDT、Linux `Documentation/driver-api/cxl/`、`drivers/cxl/`、ndctl 的 `cxl` 工具

前提: guest 内核开启 `CONFIG_CXL_ACPI`、`CONFIG_CXL_PCI`、`CONFIG_CXL_MEM`、`CONFIG_DEV_DAX_KMEM`。

CXL 把内存挂到 PCIe 物理层上：一块 Type 3 设备就是一段可以被 CPU 直接 load/store 的内存，只是更远、更慢，是内存分层（tiering）和内存池化的基础。软件看到的是 PCIe 设备加一套 ACPI 描述：CEDT 告诉 OS 哪段物理地址窗口归 CXL 管，HDM decoder 决定窗口里的地址落到哪块设备的哪个偏移。

- [ ] 提供 CXL host bridge（ACPI0016）和 CEDT（CHBS、CFMWS），root port 下挂一块 Type 3 设备，component 寄存器、mailbox、DOE 上的 CDAT 都能被 guest 驱动读到，`cxl list` 列出 memdev
- [ ] guest 用 `cxl create-region` 建 region，HDM decoder 按编程的结果把窗口里的访问落到设备内存，内存经 dax kmem 上线为一个新的 NUMA 节点
- [ ] guest 写进 CXL 内存的数据出现在 host 的后端文件里，越出 decoder 编程范围的访问不落到设备内存

### dimm-hotplug — ACPI 内存热插拔

依赖: acpi-events, guest-memory · 参考: ACPI spec（Memory Device PNP0C80）、QEMU `docs/specs/acpi_mem_hotplug.rst`

- [ ] SRAT 预留可热插拔的地址范围，monitor 命令插入内存后 guest 收到通知并能 online 新的内存块
- [ ] guest offline 内存块后 monitor 命令拔出，VMM 删除 memslot 并释放 host 内存
- [ ] 内存插入和拔出时，已经交给内核后端的 guest RAM 映射（vhost 的内存表、vDPA 设备的 IOTLB 这类按 GPA 建的映射）跟着更新：插入的内存后端设备能访问，拔出的内存先撤销映射再释放，否则后端会读写已经还给 host 的页

---

## 更多全模拟设备

### nvme — NVMe 控制器

依赖: pci-msix, emu-blk · 参考: NVM Express Base Specification、Linux `drivers/nvme/host/pci.c`；实现参考 QEMU `hw/nvme/`

- [ ] admin queue 上的 Identify Controller / Namespace、Create I/O SQ/CQ 正确，guest `nvme list` 看到盘
- [ ] 多个 I/O 队列各有独立的 MSI-X vector，READ、WRITE、FLUSH 正确，复用 emu-blk 的磁盘后端
- [ ] 同一 fio 负载下和 emu-blk 对比每次 IO 的 exit 次数和吞吐，结论写进笔记

### bochs-display — 全模拟显示设备

依赖: pci-bus, monitor · 参考: Bochs VBE（DISPI）接口说明、Linux `drivers/gpu/drm/tiny/bochs.c`、RFC 6143（RFB 协议）

画面经 VNC（RFB 协议）输出，VMM 是 RFB 服务器，RFB socket 挂在 event-loop 上。选 VNC 而不是 host 本地窗口有两个理由：WSL2 上的本地窗口要经过 WSLg 的 weston compositor，weston 卡死后只有重启 WSL 才能恢复，guest 也随之丢失；测试可以用自带的 RFB 客户端读取画面、发送输入，本地窗口做不到自动化验证。

- [ ] framebuffer 位于 BAR，DISPI 寄存器可经 MMIO 访问，guest bochs DRM 驱动绑定并设置分辨率
- [ ] 显示输出后端和设备模型分离：标准 VNC 客户端（例如 TigerVNC）能连上并看到 guest 画面，monitor 命令能截图成图像文件
- [ ] guest fbcon 的画面、截图和测试用 RFB 客户端收到的画面三者一致

---

## VirtIO

### virtqueue — Split virtqueue 核心

依赖: guest-memory · 参考: OASIS VirtIO Spec（Basic Facilities、Split Virtqueues）、`linux/virtio_ring.h`

- [x] 解析 descriptor chain，支持 indirect descriptor，生成 used ring 条目，处理 idx 回绕，支持 event idx 通知抑制
- [x] 越界地址、成环的 chain、超长 chain、读写方向不符都会被拒绝并输出诊断（queue index、desc index、flags、len、GPA）
- [x] 不依赖任何 transport，用合成的内存镜像做单元测试和 fuzz；每类拒绝都有 mutant 能让测试变红

### virtio-pci — Modern VirtIO-PCI transport

依赖: virtqueue, pci-msix · 参考: OASIS VirtIO Spec（PCI transport、Entropy Device）、`linux/virtio_pci.h`

- [x] common / notify / ISR / device cfg 四个 capability 正确，设备状态机按 spec 走完 ACKNOWLEDGE → DRIVER → FEATURES_OK → DRIVER_OK
- [x] feature 协商只接受双方都支持的位，guest 写入 0 状态时设备完整复位
- [x] 每个 virtqueue 有独立的 MSI-X vector，也支持没有 MSI-X 时退回 INTx
- [x] 第一个设备是 virtio-rng（只有一个队列、设备到驱动单向），guest 从 `/dev/hwrng` 读到数据
- [x] 裸 payload 扮演不守约定的驱动：描述符指向越界 GPA、chain 成环或超长、读写方向标反、avail idx 一次跳过整个队列、`DRIVER_OK` 之前发通知、写入设备没提供的 feature、队列启用后改队列大小、请求处理到一半时复位设备。每一种 VMM 都不崩溃，拒绝时输出诊断（queue、desc、flags、len、GPA），guest 写 0 复位后设备恢复可用
- [x] guest 侧 fuzz payload 随机写 transport 寄存器和描述符，VMM 用 ASan/UBSan 构建跑满规定时长没有报告

### virtio-blk — 半虚拟化磁盘

依赖: virtio-pci, emu-blk · 参考: OASIS VirtIO Spec（Block Device）、`linux/virtio_blk.h`

- [x] 复用 emu-blk 的磁盘后端，读、写、flush、discard 正确，guest 能从 `/dev/vda` 启动
- [x] 支持多队列，队列数与 vCPU 数对应
- [x] 同一镜像、同一 fio 负载下，和 emu-blk 对比每次 IO 的 exit 次数和吞吐，结论写进笔记

### qcow2 — 只保存写过的部分

依赖: virtio-blk · 参考: QEMU `docs/interop/qcow2.rst`；实现参考 QEMU `block/qcow2*.c`；只作对照的其他做法：VHDX 格式规范、`ioctl_ficlonerange(2)`、Linux `Documentation/admin-guide/device-mapper/thin-provisioning.rst`

raw 镜像里第 N 个字节就是磁盘的第 N 个字节，所以给十台虚拟机各一份系统盘就要复制十次，改坏了也退不回去。qcow2 在中间加了一层映射：虚拟磁盘按簇划分，经过两级表找到它在文件里的位置，和 CPU 页表是同一个思路。没写过的簇不占空间，也可以指向另一个只读的镜像。难点在于一次写变成了好几次写（数据、引用计数、映射表），进程随时可能在中间被杀。

- [ ] `--drive format=qcow2` 读写 `qemu-img` 创建的镜像，所有磁盘控制器都能用；guest 随机读写后 `qemu-img compare` 与按同样次序写的 raw 镜像一致，`qemu-img check` 没有错误
- [ ] 两台虚拟机各用一个以同一只读镜像为底的镜像，互相看不到对方的写，底镜像一个字节都没有变；新镜像的大小只随改过的簇增长
- [ ] 创建、退回、删除内部快照，与 `qemu-img snapshot` 互相认识；删除后不再被引用的簇能重新使用
- [ ] 在随机位置杀掉 VMM，再打开时镜像可用，已经 flush 的写都在，`qemu-img check` 最多报告泄漏的簇；故意颠倒两次元数据写的次序时，同一个测试必须失败
- [ ] 镜像来自别人：表项越界、表互相重叠、底镜像成环时打开失败或请求报错，不越界读写
- [ ] 对比同一件事的几种做法，结论写进笔记：映射表放在镜像文件里（qcow2、VHDX）、交给文件系统（btrfs、xfs 的 reflink）、交给块设备（dm-thin），说明分配单位、崩溃时靠什么保证一致、快照多了之后读写各付出什么

### virtio-net — 半虚拟化网卡

依赖: virtio-pci, emu-net · 参考: OASIS VirtIO Spec（Network Device）、`linux/virtio_net.h`

- [x] 复用 emu-net 的 TAP 后端，一对 RX/TX 队列和控制队列工作正常，guest 与 host 互通
- [x] 支持 checksum offload 和 TSO，guest 和 TAP 两侧的 offload 设置一致
- [x] 同一负载下和 emu-net 对比每包的 exit 次数和吞吐，结论写进笔记

### virtio-net-mq — 网卡多队列

依赖: virtio-net · 参考: OASIS VirtIO Spec（Network Device 的 Virtqueues、Automatic receive steering in multiqueue mode）、`linux/virtio_net.h`、`linux/if_tun.h`、Linux `drivers/net/tun.c`

块设备的请求都由 guest 发起，从哪个队列来就回哪个队列，多队列只是多开几个队列。网卡的接收是外面主动送来的，设备得自己决定一个包进哪个接收队列，所以网卡的多队列带着自己的规则：队列按收发对组织，guest 用控制命令决定用几对，同一条流的收发要落在同号的一对上。分流由多队列 TAP 在 host 内核里完成，设备只要让 TAP 队列和 virtqueue 一一对应。

- [x] `--netdev tap,queues=N` 以多队列模式打开 TAP，virtio-net 提供 `VIRTIO_NET_F_MQ`，`max_virtqueue_pairs` 为 N；N=1 时 guest 看到的设备不变
- [x] 控制队列的位置跟随协商结果（协商了 MQ 在 2N，没协商在 2）；复位后只用第一对队列，`VQ_PAIRS_SET` 改变对数时 TAP 队列跟着挂上或摘下
- [x] guest 在某个发送队列上发出一条流之后，这条流的回包进入同号的接收队列；多条流同时传输时各队列都有中断

### virtio-net-coal — 中断合并

依赖: virtio-net-mq · 参考: OASIS VirtIO Spec（Network Device 的 Notifications Coalescing，`VIRTIO_NET_F_NOTF_COAL`、`VIRTIO_NET_F_VQ_NOTF_COAL`）、Linux `Documentation/networking/net_dim.rst`、`drivers/net/virtio_net.c`

每来一帧就发一次中断，CPU 全花在进出中断上；攒太久才发，延迟又变高。网卡的办法是两个条件先到先算：攒够若干帧，或者第一帧等满若干微秒。event index 由驱动说“处理到第几个再叫我”，这里由设备按时间和数量决定，两者同时存在时要都满足规范。

- [ ] guest 用 `ethtool -C` 设定帧数和时间，设备按两个条件里先到的一个发中断；只来了一帧时，它也在时限内送达，不会因为凑不够数而留在设备里
- [ ] 每个队列可以单独设定；驱动的自适应模式（DIM）打开后，参数随负载变化，设备在流量不停的时候接受新的参数
- [ ] 改参数、复位、解绑和计时器到期同时发生时，不丢中断，也不在队列停止之后再发
- [ ] 对比几组参数下的中断次数、吞吐和往返时延，结论写进笔记

### virtio-net-uso — UDP 和隧道的分段卸载

依赖: virtio-net · 参考: OASIS VirtIO Spec（`VIRTIO_NET_F_HOST_USO`、`VIRTIO_NET_F_GUEST_USO4`/`USO6`、`VIRTIO_NET_F_HOST_UDP_TUNNEL_GSO`、`VIRTIO_NET_F_GUEST_UDP_TUNNEL_GSO`）、`linux/if_tun.h`（`TUN_F_USO4`、`TUN_F_UDP_TUNNEL_GSO`）、Linux `Documentation/networking/segmentation-offloads.rst`、RFC 7348

TSO 只管 TCP。QUIC 在 UDP 上自己做可靠传输，虚拟网络把整个以太网帧装进 UDP（VXLAN），两者都不能用它，大包只好由 guest 自己切开。UDP 没有序号，切开之后每一段是一个独立的数据报；隧道的包有里外两层报头，网络头要说清两层各从哪里开始、哪一层的校验和还没有算。

- [ ] guest 用 `UDP_SEGMENT` 发送的大包整个到达 TAP，对面收到的数据报的边界和内容正确；接收方向的 USO 同样
- [ ] guest 里 VXLAN 设备上的 TCP 流不在 guest 里切段，外层和内层的校验和在线上都正确
- [ ] TAP 不支持其中一种时不向 guest 提供，guest 自己切开之后结果相同；不能用这些卸载的后端照常工作
- [ ] 对比打开和关闭时的吞吐和 CPU 时间，结论写进笔记

### virtio-mmio — 第二种 transport

依赖: virtio-blk · 参考: OASIS VirtIO Spec（MMIO transport）、`linux/virtio_mmio.h`

- [x] 同一个 virtio-blk 设备挂到 MMIO transport 上，设备代码一行不改
- [x] guest 通过内核命令行或 ACPI 发现设备并正常读写

这个里程碑证明 transport 和设备的分层是真的，而不是只在 PCI 上碰巧成立。

### virtqueue-packed — Packed virtqueue

依赖: virtio-blk · 参考: OASIS VirtIO Spec（Packed Virtqueues）

- [x] 实现 packed ring：descriptor ring 上的 avail/used 标志位与 wrap counter、driver/device event suppression
- [x] 协商 `VIRTIO_F_RING_PACKED` 后 virtio-blk 正常工作，设备代码不感知 ring 格式
- [x] 越界、环绕、wrap counter 不一致的输入都被拒绝，单元测试和 fuzz 覆盖
- [x] 同一负载下和 split ring 对比 guest 与 VMM 之间的缓存行访问模式和吞吐，结论写进笔记

### virtio-console — 多端口控制台

依赖: virtio-pci · 参考: OASIS VirtIO Spec（Console Device）、`linux/virtio_console.h`

- [x] guest 能以 `console=hvc0` 把控制台放到 virtio-console 上，登录和交互正常
- [x] 协商 `VIRTIO_CONSOLE_F_MULTIPORT` 后经 control queue 完成端口的添加、命名和打开状态通知，带名字的端口在 host 侧对应 unix socket，guest 内 `/dev/virtio-ports/<name>` 与 host 双向通信
- [x] monitor 命令在运行时增删端口，guest 里的设备节点随之出现和消失；host 端 socket 断开时 guest 侧读到端口关闭
- [x] 协商 `VIRTIO_CONSOLE_F_SIZE` 后，host 终端改变窗口大小，guest 里 `stty size` 随之改变

### virtio-scsi — SCSI 控制器

依赖: virtio-pci, emu-blk · 参考: OASIS VirtIO Spec（SCSI Host Device）、SPC-4、SBC-3

- [x] 实现独立的 SCSI 磁盘模拟层：INQUIRY、READ CAPACITY(16)、READ/WRITE(10/16)、SYNCHRONIZE CACHE、REPORT LUNS、MODE SENSE、TEST UNIT READY，出错时返回规范的 sense 数据
- [x] 一个控制器下挂多个 LUN，guest 看到多个 `/dev/sdX`，复用 emu-blk 的磁盘后端
- [x] SCSI 磁盘模拟层和 virtio transport 分离，usb-xhci 的 U 盘直接复用

### virtio-input — 输入设备

依赖: virtio-pci, monitor, bochs-display · 参考: OASIS VirtIO Spec（Input Device）、`linux/virtio_input.h`、`linux/input-event-codes.h`、RFC 6143（KeyEvent、PointerEvent）、RFB 协议社区版文档（QEMU Extended Key Event）、`linux/input.h`（EVIOCGRAB）、Linux `Documentation/input/uinput.rst`

指点设备做成绝对坐标设备（tablet），因为 VNC 客户端发来的就是画面上的绝对坐标；相对移动的鼠标要求客户端把光标锁在窗口里，guest 光标和客户端光标还会错位。标准 RFB 的 KeyEvent 携带的是 X keysym，表示字符而不是物理键位，换算成 evdev 键码依赖键盘布局；QEMU Extended Key Event 直接携带扫描码，没有这个问题，所以两条路径都要支持。

- [ ] 提供键盘和 tablet 两个设备，guest `evtest` 能看到正确的设备能力描述
- [ ] VNC 客户端的按键、指针移动和点击送达 guest：客户端支持 QEMU Extended Key Event 时按扫描码转换，否则按 keysym 转换，两条路径都有测试
- [ ] monitor 命令注入的按键和指针事件送达 guest
- [ ] 把 host 的一个输入设备直通给 guest：VMM 读取它的 evdev 节点并用 `EVIOCGRAB` 独占，约定的组合键在 host 和 guest 之间切换归属，VMM 退出后设备归还 host。切换时仍按着的键不会在任何一侧停留在按下状态。测试用 uinput 创建的虚拟键盘，不碰真实的输入设备

### virtio-vsock — guest 与 host 的 socket 通信

依赖: virtio-pci, event-loop · 参考: OASIS VirtIO Spec（Socket Device）、`linux/virtio_vsock.h`

- [x] guest 和 host 双向建立连接、传输数据、关闭连接，credit 流控正确
- [x] 连接断开和设备复位时不泄漏资源

### virtio-gpu — 2D 显示

依赖: virtio-pci, bochs-display · 参考: OASIS VirtIO Spec（GPU Device）、`linux/virtio_gpu.h`

- [ ] 支持 2D 资源创建、attach backing、transfer、flush，guest 的 framebuffer console 能显示
- [ ] 复用 bochs-display 的显示输出后端，VNC 和截图都与 guest 画面一致；VNC 只发送 `RESOURCE_FLUSH` 给出的变化区域

### virtio-gpu-3d — virgl 3D 加速

依赖: virtio-gpu · 参考: OASIS VirtIO Spec（GPU Device：3D 命令、capset、fence）、`linux/virtio_gpu.h`、virglrenderer 的 `virglrenderer.h`

2D 模式下 guest 自己渲染，VMM 只搬像素；3D 模式下 guest 的 Mesa 把 GL 调用编码成 virgl 命令流，经 virtqueue 交给 VMM，由 host 的 virglrenderer 翻译成 host 的 GL 调用。要学的是图形命令怎样跨越虚拟机边界：context 和资源的生命周期、命令提交和 fence 同步。命令流本身的翻译交给 virglrenderer，不自己实现，因为那是图形 API 的工作，不涉及虚拟化机制。virglrenderer 用 EGL 的 surfaceless 平台创建 GL context，不依赖窗口系统和 DRM render node，所以在只有 `/dev/dxg` 的 WSL2 上也能经 Mesa 的 D3D12 驱动使用 host GPU；画好的帧从 GPU 读回内存后交给 VNC 和截图。host 装了 `nvidia-utils` 时有个坑：libglvnd 按 `egl_vendor.d` 下的文件名顺序先加载 NVIDIA 的 EGL（`10_nvidia.json`），WSL2 里没有 NVIDIA 内核驱动，`eglInitialize` 会卡住，要用 `__EGL_VENDOR_LIBRARY_FILENAMES` 指定只加载 Mesa 的 `50_mesa.json`。

- [ ] 声明 `VIRTIO_GPU_F_VIRGL`，capset 查询返回 virglrenderer 提供的内容，guest `eglinfo` 的 renderer 为 `virgl (<host 渲染器>)`
- [ ] context 创建与销毁、资源与 context 的绑定、`SUBMIT_3D` 命令流交给 virglrenderer，fence 完成后才回写 used ring
- [ ] guest 用 GL 渲染的画面经 scanout 显示，VNC 和 monitor 截图与之一致；测试在没有窗口系统（不设 `DISPLAY` 和 `WAYLAND_DISPLAY`）时运行，host 没有可用的 GL 时报 SKIP 并说明缺什么

### virtio-gpu-venus — Vulkan 计算与 guest 内的 LLM 推理

依赖: virtio-gpu-3d · 参考: OASIS VirtIO Spec（GPU Device：blob resource、context init、shared memory region；Virtio Over PCI Bus：shared memory capability）、`linux/virtio_gpu.h`、`linux/virtio_pci.h`、`linux/kvm.h`（`KVM_SET_USER_MEMORY_REGION`）、virglrenderer 的 `virglrenderer.h`

前提: host 的 virglrenderer 编译时开启了 Venus（带 `virgl_render_server`），并装有 lavapipe（Arch 的 `vulkan-swrast`）。

virgl 转发的是 GL 命令流，数据靠 transfer 命令在 guest 内存和 host 资源之间来回拷贝；Venus 转发 Vulkan 命令流，guest 驱动要直接 `vkMapMemory` 访问 host 分配的内存，拷贝走不通。所以这个里程碑要学的新机制是 blob 资源：host 把一块 Vulkan 内存导出成 fd 交给 VMM，VMM 在运行中把它 mmap 进一个新的 memslot，放在设备 BAR 里 shared memory region 的某个偏移上，guest 驱动再把那段 GPA 映射给用户态；context init 让每个 context 选定 capset 并拥有多条带独立 fence 的 ring。LLM 推理只是承载这些机制的负载，选它是因为它的计算量足够大，能看出命令提交和内存映射的开销。验收以 lavapipe 为基准：它导出的 host-visible 内存是 memfd，能被 mmap，结果确定且不依赖 GPU 驱动。WSL2 上 Mesa 的 dzn（D3D12 上的 Vulkan）不能作为 Venus 的 host 驱动：它没有 dma_buf 导出，带 opaque fd 导出的 host-visible 分配返回 `VK_ERROR_OUT_OF_DEVICE_MEMORY`，virglrenderer 的 udmabuf 退路又要求驱动支持 `VK_EXT_external_memory_dma_buf`，于是 guest 能枚举出 GPU，但第一次 `vkMapMemory` 就失败（`RESOURCE_CREATE_BLOB` 回 `ERR_UNSPEC`）。这个结论依赖 virglrenderer 1.3 和 Mesa dzn 的扩展列表，换版本后用 host 的 `vulkaninfo` 查 dzn 是否出现 `VK_EXT_external_memory_dma_buf` 来重新判断。lavapipe 的设备类型是 CPU，Venus 原样透传，llama.cpp 的 Vulkan 后端默认只选 discrete/integrated GPU，要用 `GGML_VK_VISIBLE_DEVICES` 显式指定。

- [ ] 声明 `VIRTIO_GPU_F_RESOURCE_BLOB` 和 `VIRTIO_GPU_F_CONTEXT_INIT`，capset 列表含 Venus，guest `vulkaninfo` 的 deviceName 为 `Virtio-GPU Venus (<host 设备>)`
- [ ] host-visible blob 经 shared memory region 映射给 guest：`RESOURCE_MAP_BLOB` 时运行中加入 memslot，`RESOURCE_UNMAP_BLOB` 和资源销毁时移除；越界、与已有映射重叠、未对齐和引用不存在资源的请求被拒绝，诊断里带 resource id、offset 和 size
- [ ] 每条 ring 有独立的 fence 时间线（`VIRTIO_GPU_FLAG_INFO_RING_IDX`），一条 ring 上未完成的 fence 不挡住其他 ring 的完成通知
- [ ] llama.cpp 的 `test-backend-ops` 在 Venus 设备上相对 CPU 后端通过，不支持的算子逐个列出原因
- [ ] Qwen2.5-Coder-0.5B Q4_K_M 全部层 offload 到 Venus，贪心生成的 C hello world 在 guest 内编译运行、输出正确；同一 prompt 用 guest 的 CPU 后端作对照组，记录两边的 token/s 和 VMM 统计的 `SUBMIT_3D`、blob 创建与映射次数。判据不比速度：lavapipe 的计算本来就在 host CPU 上，每次跨越虚拟机边界的往返开销会让 Venus 慢于 guest CPU，这正是要观察的现象。也不要求两边文本逐字节相同：两个后端的浮点运算顺序不同，贪心解码在后段可能选出不同的 token
- [ ] host 缺少带 Venus 的 virglrenderer、lavapipe 或模型文件时报 SKIP 并说明缺什么、怎么获取；host 驱动能导出可映射内存时（例如原生 Linux 上的 Mesa GPU 驱动）对真 GPU 再跑一遍推理验收，否则这一项报 SKIP 并给出原因

### virtio-balloon — 内存气球

依赖: virtio-pci, monitor · 参考: OASIS VirtIO Spec（Traditional Memory Balloon Device）

- [x] monitor 命令设定目标大小，guest 膨胀后 VMM 把对应页还给 host，host 侧进程 RSS 下降；收缩后 guest 可用内存恢复
- [x] 统计队列上报 guest 内存使用情况，monitor 能查询
- [x] 支持 free page reporting，guest 空闲页被持续还给 host

### virtio-mem — 半虚拟化内存热插拔

依赖: virtio-pci, guest-memory, monitor · 参考: OASIS VirtIO Spec（Memory Device）、Linux `drivers/virtio/virtio_mem.c`

- [x] monitor 命令调整设备的请求大小，guest 按块 plug 或 unplug 内存，`free` 显示的总内存随之变化
- [x] unplug 的块在 host 侧被释放
- [x] 内存插入和拔出时，已经交给内核后端的 guest RAM 映射（vhost 的内存表、vDPA 设备的 IOTLB 这类按 GPA 建的映射）跟着更新：插入的内存后端设备能访问，拔出的内存先撤销映射再释放，否则后端会读写已经还给 host 的页

### virtio-pmem — 持久内存与 DAX

依赖: virtio-pci, mem-backend · 参考: OASIS VirtIO Spec（PMEM Device）、Linux `drivers/nvdimm/virtio_pmem.c`、`Documentation/filesystems/dax.rst`

块设备的每次读写都经过 guest 页缓存和一次 virtqueue 往返；virtio-pmem 把 host 文件直接映射成 guest 的一段物理内存，guest 的文件系统用 DAX 直接 load/store，没有页缓存，也没有请求。数据什么时候算持久，靠一个 flush 请求让 host `fsync`。

- [x] guest 出现 `/dev/pmem0`，`mount -o dax` 之后 mmap 写入的数据直接出现在 host 文件里
- [x] guest 发出的 flush 请求让 host 对后端文件 `fsync`，完成之前不报告
- [x] 同一负载下和 virtio-blk 对比 exit 次数、吞吐和 guest 页缓存占用，结论写进笔记

### custom-virtio — 自定义 virtio 设备与 guest 驱动

依赖: virtio-pci, edu-dev · 参考: OASIS VirtIO Spec、Linux `include/linux/virtio.h`、`Documentation/driver-api/virtio/writing_virtio_drivers.rst`

- [x] 自己定义一个 virtio 设备类型（device ID、feature 位、配置空间、队列语义），规范写进仓库
- [x] guest 驱动模块用 virtio core API（`virtio_find_vqs`、`virtqueue_add_sgs` 等）完成 feature 协商和请求收发
- [x] 设备复位、模块卸载重载后状态正确

---

## 事件加速与 vhost

### ioeventfd-irqfd — 通知与中断绕过用户态

依赖: virtio-pci, event-loop · 参考: `linux/kvm.h`（`KVM_IOEVENTFD`、`KVM_IRQFD`、`KVM_SET_GSI_ROUTING`）

- [x] virtqueue notify 走 ioeventfd，不再产生 MMIO exit 到用户态
- [x] MSI-X 中断经 GSI routing 加 irqfd 注入，vector mask 变化时 routing 同步更新
- [x] virtio-blk 和 virtio-net 在同一负载下对比开启前后的用户态 exit 次数和吞吐，同一个二进制用参数切换，结论写进笔记

### vhost-vdpa — 数据面交给 vDPA 设备

依赖: ioeventfd-irqfd, virtio-net, virtio-blk · 参考: `linux/vhost.h`（vhost-vdpa 的 ioctl、`VHOST_IOTLB_MSG_V2`）、`drivers/vhost/vdpa.c`、`drivers/vdpa/vdpa_sim/`

前提: host 内核开启 `CONFIG_VHOST_VDPA`、`CONFIG_VDPA_SIM_NET`、`CONFIG_VDPA_SIM_BLOCK`，用 `vdpa dev add` 建出模拟设备。

vDPA 设备的数据面直接说 virtio 的环格式，控制面由厂商自己定义，内核用 vDPA 总线把它们统一成 vhost 接口。对 VMM 来说它就是一个 vhost 后端：guest 看到的仍是标准的 virtio-net、virtio-blk，环由“硬件”直接处理，VMM 只做配置。vdpa_sim 在内核里模拟这样一块硬件，不需要真实网卡。vhost 协议的前端（内存表、vring 地址、kick/call fd）和 vhost-net 共用一份实现，两者先做哪个，就在哪个里面写出这份实现。

- [x] `--device virtio-net-pci,vdpa=/dev/vhost-vdpa-N` 和 virtio-blk 的同样形式可用，feature、配置空间从 vDPA 设备读取，guest 侧和用户态后端完全一样
- [x] guest RAM 经 `VHOST_IOTLB_UPDATE` 交给 vDPA 设备；vring 地址、kick fd（交给 ioeventfd）、call fd（交给 irqfd）都直接连到 KVM，数据面上没有用户态 exit
- [x] 设备状态（`VHOST_VDPA_GET_STATUS`/`SET_STATUS`）和 guest 的复位、feature 协商一致，guest 复位后能重新协商
- [x] 同一负载下对比用户态后端和 vhost-vdpa 的 exit 和吞吐，结论写进笔记

### vduse — 用户态进程扮演 vDPA 设备

依赖: vhost-vdpa · 参考: Linux `Documentation/userspace-api/vduse.rst`、`linux/vduse.h`、`drivers/vdpa/vdpa_user/`

前提: host 内核开启 `CONFIG_VDPA_USER`、`CONFIG_VIRTIO_VDPA`。

VDUSE 把方向反过来：一个用户态进程实现 virtio 设备的数据面，内核把它注册成 vDPA 设备。同一个设备既可以被 host 内核自己用（经 virtio-vdpa 变成 host 上的 `/dev/vdX`），也可以经 vhost-vdpa 交给某个 VMM。容器存储用的就是这条路。

- [x] minivmm 的块后端可以单独以 VDUSE 设备运行，host 绑定 virtio-vdpa 后出现 `/dev/vdX`，读写落到镜像文件
- [x] 同一个 VDUSE 设备改绑 vhost-vdpa，被另一个 minivmm 实例当作 vhost-vdpa 后端，guest 读写正确
- [x] VDUSE 进程被杀之后设备留在总线上，请求等着而不报错，重启的进程接管设备、做完等着的请求；没有新进程时控制消息超时，内核放弃这个设备，从总线上取下后能重新建立

### vhost-net — 网络数据面进内核

依赖: ioeventfd-irqfd, virtio-net-mq · 参考: `linux/vhost.h`、Linux `drivers/vhost/net.c`

- [x] 启动参数可以在用户态后端和 vhost-net 之间切换，guest 侧完全一样
- [x] 每对队列交给一个 vhost-net 实例，各自一个内核线程；用户态后端只有一个 I/O 线程，多队列在那里带不来并行，收益要到这里才量得出来
- [x] 内存表、vring 地址、kick/call fd 正确交给 vhost；控制队列仍由用户态处理
- [x] 同一负载下对比用户态后端和 vhost-net 的吞吐，结论写进笔记

### virtio-net-rss — 接收侧扩展与 eBPF 分流

依赖: vhost-net · 参考: OASIS VirtIO Spec（`VIRTIO_NET_F_RSS`、`VIRTIO_NET_F_HASH_REPORT`、Microsoft RSS 的 Toeplitz 哈希定义）、`linux/if_tun.h`（`TUNSETSTEERINGEBPF`）、Linux `drivers/net/tun.c`（`tun_ebpf_select_queue`）

多队列只解决“有几条路”，RSS 决定“一个包走哪条路”：按五元组算哈希、查间接表选队列，同一条流总在同一个 CPU 上处理。数据面在 vhost 里时，VMM 看不到每个包，分流只能交给 TAP：用一个固定的 eBPF 程序挂到 TAP 上，guest 配置的 RSS 规则放在它读的 map 里。

- [x] 协商 `VIRTIO_NET_F_RSS`，guest 经控制队列设置的哈希 key 和间接表被转换成 TAP 的 eBPF steering 程序，同一条流的包总落在同一对队列上
- [x] 协商 `VIRTIO_NET_F_HASH_REPORT` 时网络头里带上哈希值和类型，guest 的 skb hash 与它一致
- [x] guest 用 `ethtool -X` 改间接表后分流随之改变，多流负载下各队列的分布怎样变化、怎样测量吞吐写进笔记

### vhost-vsock — vsock 数据面进内核

依赖: ioeventfd-irqfd, virtio-vsock · 参考: `linux/vhost.h`、Linux `drivers/vhost/vsock.c`

- [x] 可以在用户态后端和 vhost-vsock 之间切换，guest 侧完全一样，host 侧用普通 `AF_VSOCK` socket 通信

### vhost-user-blk — 数据面放到另一个用户态进程

依赖: ioeventfd-irqfd, virtio-blk, mem-backend · 参考: QEMU `docs/interop/vhost-user.rst`

- [x] 经 unix socket 把 memfd 内存表、vring 和 kick/call fd 交给外部后端进程，guest 读写正确
- [x] vhost-user 前端协议实现和具体设备分离，virtio-fs 直接复用
- [x] 后端进程崩溃时 VMM 能检测到并给出明确报错
- [x] 自己的后端进程复用 virtio-blk 的设备代码，能被本 VMM 和 QEMU 使用，读写正确

### vhost-user-reconnect — 后端重启之后接着做

依赖: vhost-user-blk · 参考: QEMU `docs/interop/vhost-user.rst`（Inflight I/O tracking）、`hw/block/vhost-user-blk.c`、`subprojects/libvhost-user`

后端死掉时，队列和 buffer 都还在 guest 内存里，丢掉的是“取走了哪几个请求、还没有归还”。磁盘请求不按次序完成，只看归还了几个推不出是哪几个，所以后端要把它记在一块共享内存里，由 VMM 保管，交给下一个后端。还没有归还的请求重做一遍没有害处，因为 guest 还在等它，buffer 没有变；已经归还的不能重做，它的 buffer 可能已经用来做别的事。

- [ ] 后端支持 in-flight 记录时，断开之后按 `reconnect-ms` 重新连接，把内存表、队列、eventfd 和记录重新交接；后端不支持记录时只报告错误，不重新连接
- [ ] 后端不在的时候 guest 照常运行，这期间提交的请求在重新连接之后被处理；guest 在这期间复位设备也能完成，之后不使用复位之前的记录
- [ ] `build/vhost-user-blk` 维护记录，启动时只补做没有归还的请求；记录来自另一个进程，内容不合法时报错，不越界
- [ ] guest 不停读写时反复杀掉并重新启动后端：每个请求都得到结果，已经归还的请求不再执行，最后数据全部正确
- [ ] VMM 与 QEMU 的 `contrib/vhost-user-blk`、`build/vhost-user-blk` 与 QEMU，两种组合都能恢复

### spdk-blk — 一直轮询的磁盘后端

依赖: vhost-user-blk · 参考: SPDK 文档（vhost Target、Block Device）；QEMU `docs/interop/vhost-user.rst`

现有的磁盘后端都等通知：guest 每提交一批请求就要写一次 doorbell，把后端叫醒。SPDK 用一个核不停地看队列，省下通知和唤醒，代价是没有 I/O 时这个核也占满。

- [ ] `vhost-user=` 接上没有改过的 SPDK vhost target，guest 读写正确，重启之后重新协商、数据还在
- [ ] 轮询时 guest 提交请求不产生 exit，用 exit 统计确认
- [ ] 与 `build/vhost-user-blk` 和 VMM 自己的 virtio-blk 对比不同队列深度下的时延、IOPS 和 CPU 时间，说明轮询在什么负载下合算

### virtio-fs — 共享 host 目录

依赖: vhost-user-blk · 参考: OASIS VirtIO Spec（File System Device）、virtiofsd 文档

- [x] 接入外部 virtiofsd，guest `mount -t virtiofs` 后能读写 host 目录
- [x] 文件的创建、删除、重命名、权限、mmap 在 host 和 guest 两侧看到的结果一致

### virtio-fs-server — VMM 自己执行文件请求

依赖: virtio-fs, event-loop · 参考: `linux/fuse.h` 与 `Documentation/filesystems/fuse/`、`openat2(2)`、`proc(5)`、virtiofsd 源码（只作实现参考）

外部的 virtiofsd 把最难的部分藏了起来：guest 的文件操作怎样变成 host 上的系统调用，又怎样保证它们碰不到共享目录之外的东西。这里在 VMM 里实现同一个服务端，也就有了“进程内”和“进程外”两种后端的对照。

- [x] `shared-dir=PATH` 不需要 virtiofsd，也不需要共享的 guest 内存；同一组文件操作的验收在内置后端和 virtiofsd 上都通过
- [x] 名字、符号链接、`..` 和伪造的节点编号都不能让 guest 碰到共享目录之外的东西
- [x] guest 归还引用、关闭文件、卸载或复位之后，后端持有的 fd 回到最初的数量
- [x] 访问 host 目录的代码和 FUSE 协议分开，别的文件共享协议可以直接复用

### virtio-9p — 共享 host 目录

依赖: virtio-fs-server · 参考: `include/uapi/linux/virtio_9p.h`、`include/uapi/linux/virtio_ids.h`（`VIRTIO_ID_9P`）、Linux `net/9p/trans_virtio.c`、`net/9p/protocol.c`、`include/net/9p/9p.h`、`Documentation/filesystems/9p.rst`；实现参考 QEMU `hw/9pfs/`

9p 是 QEMU 和 Linux 定义的设备（`VIRTIO_ID_9P`），不在 OASIS VirtIO 规范里；协议是 9P2000.L。设备只有一个 request virtqueue，每条消息是 7 字节头加 9P body，config 空间给出挂载 tag。后端把 9P 操作映射到 host 目录上的文件操作，guest 用 `mount -t 9p -o trans=virtio,version=9p2000.L <tag>` 挂载。和 virtio-fs 相比，9p 每个文件操作一次 virtqueue 往返，实现简单，作为共享文件系统的对照。

- [x] `--device virtio-9p-pci,...` 提供 `VIRTIO_ID_9P` 设备，`VIRTIO_9P_MOUNT_TAG` 的 config 空间给出 tag，guest 能通过 `/sys/bus/virtio/drivers/9pnet_virtio/virtioN/mount_tag` 读到
- [x] guest 挂载后，读、写、创建、删除、重命名、mkdir、目录遍历、stat、truncate、chmod、symlink 的结果和错误码（ENOENT、EEXIST、EACCES 等）与 host 一致，host 侧看到同样的目录内容
- [x] 支持多个 9p 设备实例，每个实例导出自己的 host 目录和 tag
- [x] guest 提供的路径（含 `..`、绝对路径和指向共享目录外的 symlink）无法访问共享目录之外，拒绝时输出诊断；fid、offset、count、length 的溢出和越界在解引用前拒绝
- [x] 请求在 I/O 线程处理，不阻塞 vCPU；队列满、guest 复位、卸载和断开时，fid、打开的 fd 和未完成的请求都被清理，没有泄漏
- [x] 同一负载下和 virtio-fs 对比每次文件操作的 exit 次数、延迟和吞吐，结论写进笔记

### iothread-mq — 多个 I/O 线程并行处理队列

依赖: event-loop, virtio-blk, virtio-net-mq · 参考: `epoll(7)`、QEMU `docs/devel/multiple-iothreads.rst`（只作实现参考）

guest 开了多少个队列，用户态后端都只有一个 I/O 线程在处理，而且所有设备都在同一把 `io_lock` 下工作，即使多开线程也会被这把锁串成一条。要让多个队列真正并行，先要把大锁拆开，再把队列分给不同的线程。

- [x] `io_lock` 拆成按设备的锁（需要时细到队列），锁的层次写在代码里，测试能检查加锁顺序
- [x] 可以开多个 I/O 线程，virtio-blk、virtio-net 的队列按参数分配到线程上，同一设备的不同队列能在不同线程上同时处理
- [x] 同一负载下对比单 I/O 线程和多 I/O 线程的吞吐与 host CPU 占用，结论写进笔记

### io-uring — 完成模型的 I/O 提交

依赖: virtio-blk, virtio-net, nvme, event-loop · 参考: `io_uring(7)`、`epoll(7)`

epoll 是就绪模型：内核告诉线程哪个 fd 可以读写，读写本身仍是线程发起的同步调用。普通文件对 epoll 永远就绪，所以磁盘 I/O 只能同步执行，一个线程同时只有一个请求在路上。io_uring 是完成模型：一次提交多个读写，内核异步完成后交回结果，一个线程就能让很多请求同时在路上。

- [ ] 磁盘后端可以在同步 `preadv/pwritev` 和 io_uring 之间切换，所有块设备都能用
- [ ] TAP 后端可以在 epoll 加 `read/write` 和 io_uring 之间切换
- [ ] 高队列深度的磁盘负载和同一网络负载下分别对比两种方式，结论写进笔记，用就绪模型和完成模型的差别解释两类后端收益的不同
- [ ] 同一镜像、同一 fio 负载下对比 emu-blk、nvme、virtio-blk 三种前端每次 IO 的 exit 次数和吞吐，结论写进笔记

### shmem-channel — 共享内存设备

依赖: pci-msix, mem-backend, ioeventfd-irqfd · 参考: QEMU `docs/specs/ivshmem-spec.rst`

- [ ] 设备的一个 BAR 映射 host 共享内存，另一个 BAR 提供 doorbell，中断经 MSI-X 和 irqfd 送达
- [ ] guest 驱动模块和 host 进程经共享内存零拷贝交换数据
- [ ] 两个 minivmm 实例经同一块共享内存和 doorbell 互相通信

---

## 用户态网络协议栈

TAP 后端把以太网帧交给 host 内核，ARP、路由、TCP 都由内核处理，还要 root 预先建好网卡和 NAT 规则。用户态网络换一种办法：guest 的网卡后面是 VMM 自己写的一套协议栈，它扮演网关、DHCP 服务器和远端主机，把 guest 发起的连接变成 VMM 进程的普通 socket，因此不需要任何特权。QEMU 的 `-netdev user` 就是这样，用的库是 libslirp。

这一组从以太网帧开始把协议栈重写一遍，目的是带读者学完整个 TCP/IP 协议栈，实现只是其中一半。所以它自成一个系列，每个里程碑对应一篇 blog，标题按 P1、P2……依次编号。每篇的次序相同：先说这一层要解决什么问题，从零讲清协议（报文格式、状态机、为什么这样规定），再讲本项目怎样实现，最后抓包观察，和 guest 内核自己的 TCP/IP 对照。没有写出能让初学者读懂的那一篇，里程碑就不算完成。

这个目的也决定了取舍和别的后端不同：

- **可读性、可理解性、可维护性优先于性能。** 每个协议一个模块，状态机的写法和 RFC 的状态图、小节对得上；两种写法都正确时选容易讲清楚的那种。
- **TCP 在 VMM 里完整终结。** guest 到协议栈是一条 TCP 连接，协议栈到外面的主机是 host socket 的另一条连接，中间转交字节流。重传、窗口、拥塞控制因此都要自己实现。passt 走的是另一条路：把 host 内核的 TCP 状态映射给 guest，省掉重传和缓冲，效率更高，但是最值得学的部分就看不到了。
- **协议栈不认识网卡和 virtio。** 它的下边界是“收到一帧、发出一帧”，上边界是 socket 和定时器，两边都能在单元测试里换成替身。时间由外面传入，重传和超时因此能在测试里精确重现，不用真的等待。
- **对照组是现成实现：** guest 内核的 TCP/IP 是每条连接的另一端；libslirp、passt 和 TAP 用来对比行为和性能。只作参考，不复制代码。

### usernet-link — 网线另一端的虚拟网关

依赖: emu-net, event-loop · 参考: RFC 826（ARP）、RFC 791（IPv4）、RFC 792（ICMP）、RFC 1071（校验和）、RFC 1122（主机要求）；行为参考 QEMU `docs/system/devices/net.rst` 与 libslirp

- [x] `--netdev user,id=...` 和 `tap` 用同一个前端接口，e1000 与 virtio-net 都能挂，不需要 root 也不需要预先建网卡
- [x] guest 手工配好地址后能 ping 通虚拟网关：ARP 应答、IPv4 首部与 ICMP echo 都由协议栈产生，guest 的错误计数为 0
- [x] 长度、首部长度、校验和、目的地址不对的帧在各自那一层丢弃并计数，任意输入的 fuzz 不越界
- [x] 任何一种 netdev 都能把收发的帧存成 pcap 文件，Wireshark 或 tcpdump 能打开，后面各里程碑的排错和笔记都用它

### usernet-dhcp — 自动得到地址

依赖: usernet-link · 参考: RFC 768（UDP）、RFC 2131、RFC 2132（DHCP）、RFC 1122

- [x] UDP 的收发、伪首部校验和，端口没有人监听时回 ICMP port unreachable
- [x] DHCP 服务端完成 DISCOVER/OFFER/REQUEST/ACK，给出地址、网关、DNS 和租期；续租、请求别人的地址（NAK）、释放都按规范处理
- [x] 两个独立的客户端（BusyBox `udhcpc` 和发行版自带的）都能零配置得到地址

### usernet-udp — UDP、ICMP 转发与 DNS

依赖: usernet-dhcp · 参考: RFC 4787（UDP NAT 行为）、RFC 5508（ICMP NAT 行为）、RFC 815（重组）、RFC 1035（DNS）、RFC 1191（路径 MTU）；`udp(7)`、`icmp(7)`

- [x] guest 的每条 UDP 流对应一个 host socket，回包送回原来的地址和端口；空闲的流按时限回收，流的数量有上限
- [x] 虚拟 DNS 地址把查询转给 host 当前使用的解析器，guest 能解析域名
- [x] guest 能 ping 外面的主机（非特权 ICMP socket）；host 报告的不可达、超过 MTU 等错误变成对应的 ICMP 消息送给 guest，`traceroute` 能看到结果
- [x] IPv4 分片能重组和产生；重组有时限和内存上限，重叠、缺片、超长的分片都不能越界或耗尽内存

### usernet-tcp — TCP 连接的一生

依赖: usernet-udp · 参考: RFC 9293（TCP）、RFC 1122、RFC 5382（TCP NAT 行为）

不丢包的链路上，TCP 剩下的是状态机、序号和流量控制。先把这些单独做对，再加重传。

- [x] 三次握手、数据、四次挥手、同时关闭、半关闭和 RST 按 RFC 9293 的状态图转移，每个转移都有单元测试
- [x] 外面的主机拒绝连接或不可达时，guest 的 `connect` 得到和直接连接相同的错误；连接成功之前不替外面的主机答应
- [x] 序号、确认号跨越 2^32 时正确；MSS 与窗口扩大选项协商正确
- [x] 两个方向的流量控制都是端到端的：一端停止读取，压力经过窗口传到另一端，协议栈里的缓冲有固定上限
- [x] guest 能用 `curl`、`git`、包管理器访问外网，几十条连接并发传输的内容校验和一致，连接关闭后 socket、内存和定时器全部归还

### usernet-tcp-recovery — 丢包、乱序与拥塞

依赖: usernet-tcp · 参考: RFC 6298（重传定时器）、RFC 5681（拥塞控制）、RFC 2018 与 RFC 6675（SACK）、RFC 7323（时间戳）、RFC 9438（CUBIC）；Linux `net/ipv4/tcp_input.c`

VMM 和 guest 之间几乎不丢包，所以要自己制造一条坏链路，才能看到这些机制工作。

- [x] 链路可以按给定的随机种子丢包、乱序、重复、延迟、损坏和限速，同一个种子得到同一个结果
- [x] 超时重传按 RFC 6298 估计 RTT 并退避，快速重传、SACK 恢复、乱序重组、零窗口探测都有各自的测试；在上面的坏链路上传输的内容始终正确
- [x] 拥塞控制算法是可替换的模块，至少有 Reno 和 CUBIC；cwnd、ssthresh、RTT 随时间的变化能导出并画成图，和 guest 内核 `ss -ti` 看到的另一端对照
- [x] 同一条坏链路上和 Linux 自己的 TCP 对比吞吐，差距的来源写进笔记

### usernet-hostfwd — 从外面连进 guest

依赖: usernet-tcp · 参考: RFC 9293（主动打开）、RFC 4787、RFC 5382

- [x] `hostfwd=tcp:127.0.0.1:2222-:22` 把 host 的端口转给 guest，host 能 `ssh` 进 guest；UDP 也能转发
- [x] guest 没有监听时，外面的连接被关闭而不是一直挂着；guest 重启之后转发继续可用
- [x] monitor 命令能在运行中增删转发，并列出当前的流、状态、窗口和计数
- [x] 默认只监听回环地址，guest 能否访问 host 的回环服务由选项决定，理由写进文档

### usernet-ipv6 — 同一套协议栈的第二种网络层

依赖: usernet-tcp · 参考: RFC 8200（IPv6）、RFC 4443（ICMPv6）、RFC 4861（邻居发现）、RFC 4862（无状态地址配置）、RFC 8201（路径 MTU）

- [x] TCP 和 UDP 的代码不因为 IPv6 复制一份，网络层和传输层之间的接口经得起第二种实现
- [x] 邻居发现代替 ARP，路由通告让 guest 不经 DHCP 得到地址和默认路由，重复地址检测通过
- [x] guest 经 IPv6 完成 ping、UDP、DNS 和 TCP；host 没有 IPv6 时 guest 很快得到明确的错误并退回 IPv4

### usernet-offload — 校验和、分段卸载与性能对照

依赖: usernet-tcp-recovery, virtio-net · 参考: OASIS VirtIO Spec（Network Device）、`linux/virtio_net.h`、RFC 9293；对照 libslirp、passt、TAP

- [x] virtio-net 前端上支持 checksum offload、TSO 和接收方向的大段，e1000 前端不受影响
- [x] 同一负载下对比关闭与打开 offload、本实现、libslirp、passt 和 TAP 的吞吐、每字节 CPU 开销和 exit 次数，差距由哪一层造成写进笔记
- [x] 优化不能让协议代码变得难读：做不到两全的优化只在笔记里说明，不合入

---

## 更多网络后端

TAP 把帧交给 host 内核，`user` 把它们交给进程里的协议栈。这一组把帧交给第三种对方：另一个进程，或者一块网卡的队列。三种做法离 guest 的内存一步比一步近：socket 上每一帧都要复制和写系统调用；vhost-user 让对方直接读写 guest 的环；AF_XDP 让网卡把包直接放进约定好的内存。它们接到的对方不同，所以不是互相取代的关系。

QEMU 还有几种后端不在这一组里，因为它们不带来新的机制：`l2tpv3`、`vde` 只是换一种封装或换一个交换机程序，`socket` 已经由 `stream`、`dgram` 代替，`passt` 类型只是代替用户启动 passt，`netmap`、`vmnet` 属于别的操作系统。

### net-stream — 帧经 socket 交给另一个进程

依赖: event-loop, emu-net, virtio-net, usernet-link · 参考: QEMU `qapi/net.json`（`NetdevStreamOptions`、`NetdevDgramOptions`）、`net/stream.c`、`net/dgram.c`；`passt(1)`；`unix(7)`、`tcp(7)`

QEMU、passt 和很多虚拟交换机都会说同一种很小的协议：一条字节流，每一帧前面是 4 字节大端的长度。会说它，两台虚拟机就能直接相连，也能把网络交给 passt 这样的独立进程。字节流不保留帧的边界，对方随时会走、会重新来，这两件事是这里要解决的。协议里没有地方放校验和与分段的说明，所以没有 offload，要快就得靠大的 MTU。

- [x] `--netdev stream` 能连接也能监听，unix socket 和 TCP 都行，命令行写法和 QEMU 相同；帧在任何位置被切断都能拼回来，长度不合理时断开并说明原因
- [x] guest 经 passt 上网：DHCP 得到地址和 MTU，DNS、TCP 和 UDP 都通，全程不需要特权
- [x] 两台虚拟机直接相连，对面换成 QEMU 也一样；`--netdev dgram` 用 unix 或 UDP 的数据报做同样的事，一个数据报一帧
- [x] 对方还没有启动、中途退出、重新启动时 guest 都照常运行，按 `reconnect-ms` 重新连上之后网络恢复
- [x] 对方来不及收时发送的一方慢下来，字节流上的帧不丢；和 `user`、TAP、QEMU 加 passt 对比吞吐和 CPU，差距由哪一层造成写进笔记

### vhost-user-net — 网络数据面放到另一个用户态进程

依赖: net-stream, vhost-user-blk, virtio-net-mq · 参考: QEMU `docs/interop/vhost-user.rst`；`passt(1)`（`--vhost-user`）；Linux `drivers/vhost/net.c`（只作对照）

- [x] `--netdev vhost-user` 把 virtio-net 的收发队列交给 passt，控制队列仍由 VMM 处理，复用已有的 vhost-user 前端协议；校验和与分段的 offload 随网络头直接到达对方
- [x] 对方支持多个队列时按 guest 用的对数启停，每对各自工作；用 DPDK 的 `testpmd`（`net_vhost`）当对方验证
- [x] 对方进程崩溃时 VMM 给出明确的报错，guest 继续运行
- [x] 和 `stream` 接同一个 passt、vhost-net、QEMU 加 passt 对比吞吐、CPU 和 exit 次数，结论写进笔记

### af-xdp — 绕过内核协议栈收发

依赖: virtio-net-rss, vhost-user-net · 参考: Linux `Documentation/networking/af_xdp.rst`、`linux/if_xdp.h`；实现参考 QEMU `net/af-xdp.c`

前提: host 内核开启 `CONFIG_XDP_SOCKETS`。把 XDP 程序挂到网卡上要 CAP_NET_ADMIN 和 CAP_BPF，由有权限的一方代办。没有支持零拷贝的网卡时用 veth 和复制模式验证，机制相同，快多少另当别论。

- [x] `--netdev af-xdp` 用四个环和一块 UMEM 在一个网卡队列上收发，guest 能和网线另一端通信
- [x] VMM 自己不需要特权：程序由别的进程装好，把 fd 或 map 交过来
- [x] 环满、没有空闲的 UMEM 帧、网卡被删掉时行为有界并有诊断；UMEM 的每一块在任何时刻只属于一方
- [x] 和 TAP 对比每个包经过的系统调用和复制的次数，结论写进笔记

---

## USB

### usb-xhci — xHCI 控制器与 USB 设备

依赖: pci-msix, virtio-scsi · 参考: xHCI Specification 1.2、USB 2.0 / 3.x Specification、USB HID 1.11、USB Mass Storage Bulk-Only Transport

- [ ] xHCI 的命令环、事件环、传输环正确，guest `lsusb` 看到挂在根集线器上的设备
- [ ] USB HID 键盘的按键送达 guest
- [ ] USB 存储设备复用 virtio-scsi 的 SCSI 磁盘模拟层，guest 能挂载并读写

---

## 设备直通与 IOMMU

### vfio-user — 接入外部进程模拟的 PCI 设备

依赖: pci-msix, mem-backend · 参考: QEMU `docs/interop/vfio-user.rst`、libvfio-user

- [ ] minivmm 作为 vfio-user client 连接外部设备进程，guest 看到该设备的配置空间和 BAR
- [ ] BAR 访问、DMA（设备进程经共享内存读写 guest 内存）、中断三条路径都通

这条路径完全在用户态，不需要 `/dev/vfio` 和 IOMMU。

### vfio-mdev — 经 VFIO 内核接口使用 mdev 设备

依赖: ioeventfd-irqfd · 参考: `linux/vfio.h`、Linux `samples/vfio-mdev/mtty.c`

前提: host 内核能加载 `mtty` 模块。mdev 不需要硬件 IOMMU。

- [ ] host 创建 mtty 的 mdev 实例，minivmm 经 VFIO 打开它
- [ ] 枚举 region 和 IRQ 信息，配置空间、BAR 访问、中断（eventfd）都转发正确，guest 能用这个串口收发

### viommu — 给 guest 一个 IOMMU

依赖: virtio-pci, edu-dev · 参考: OASIS VirtIO Spec（IOMMU Device）、ACPI VIOT

- [x] 提供 virtio-iommu 和 VIOT 表，guest 识别出 IOMMU 和 IOMMU group
- [x] edu-dev 的 DMA 按 guest 建立的映射翻译，驱动拿到的是 IOVA 而不是 GPA
- [x] 访问未映射的 IOVA 时 DMA 被拒绝，fault 事件报告给 guest

### vtd-emu — 模拟 Intel VT-d

依赖: pcie-ecam, edu-dev · 参考: Intel Virtualization Technology for Directed I/O Architecture Specification（DMAR 表、root/context table、第二级翻译、invalidation queue、fault reporting）、Linux `drivers/iommu/intel/`

virtio-iommu 是为虚拟机设计的 IOMMU，guest 和 VMM 之间说的是请求和回复；真实服务器上的 IOMMU 是 VT-d 或 AMD-Vi，驱动直接写页表、写命令队列。模拟 VT-d 要按硬件的方式工作：设备每次 DMA，VMM 自己按 guest 写在内存里的页表走一遍。中断重映射、PASID、嵌套翻译、IOMMU 脏页跟踪都建在它上面。guest 的 VT-d 驱动不检查 CPU 厂商，AMD host 上也能用。

- [ ] 提供 DMAR 表和 VT-d 寄存器，guest 加 `intel_iommu=on` 后原厂驱动初始化成功，设备分进 IOMMU group
- [ ] edu-dev 的 DMA 按 root table、context table、第二级页表翻译，guest 解除映射并完成 IOTLB invalidation 之后，旧 IOVA 不再可用
- [ ] invalidation queue 的 wait descriptor 按规范完成，未映射或无权限的 DMA 被拒绝，fault 记录和中断交给 guest，guest 打印出设备、地址和原因
- [ ] 第二级页表的 Access/Dirty 位按规范置位，guest 的 `intel_iommu_set_dirty_tracking` 能开启脏页跟踪

### irq-remap — 中断重映射

依赖: vtd-emu, smp · 参考: VT-d 规范（Interrupt Remapping 章节）、Linux `drivers/iommu/intel/irq_remapping.c`、`Documentation/virt/kvm/x86/cpuid.rst`（`KVM_FEATURE_MSI_EXT_DEST_ID`）

没有中断重映射时，设备写的 MSI 地址里直接编着目的 APIC ID，只有 8 位，超过 255 个 CPU 就寻址不到；设备也能伪造任意中断。重映射之后，MSI 只携带一个下标，真正的目的地和向量查的是 IOMMU 里由 OS 控制的中断重映射表（IRTE）。

- [ ] guest 开启中断重映射，MSI/MSI-X 经 IRTE 翻译后送达，IRTE 没有允许的中断被拦下并报 fault
- [ ] guest 以 x2APIC 模式运行超过 255 个 vCPU，APIC ID 大于 255 的 CPU 能收到设备中断
- [ ] 和 KVM 的扩展目的 ID（`KVM_FEATURE_MSI_EXT_DEST_ID`，不需要 IOMMU）对比两条路径的设计和 exit，结论写进笔记

### pasid-sva — PASID 与共享虚拟地址

依赖: vtd-emu · 参考: VT-d 规范（Scalable Mode、第一级翻译、Page Request）、PCIe Base Spec（PASID、ATS、PRI 三个 capability）、Linux `drivers/iommu/iommu-sva.c`、`drivers/dma/idxd/`（使用 SVA 的真实驱动）

传统 DMA 映射是“设备一套地址空间”；PASID 让一个设备同时拥有多套，每个 DMA 请求带一个 PASID 选择用哪一套。配上第一级翻译，设备可以直接用某个进程的虚拟地址做 DMA，缺页时经 PRI 请 OS 补页。Intel DSA、GPU、SmartNIC 的共享虚拟内存都是这个模型。

- [ ] vtd-emu 支持 scalable mode 和第一级翻译，edu-dev 增加 PASID、ATS、PRI capability，DMA 请求可以带 PASID
- [ ] guest 驱动用 `iommu_sva_bind_device` 把一个用户进程绑到设备上，设备直接用这个进程的虚拟地址读写它的内存
- [ ] 设备访问到没有分配物理页的虚拟地址时发出 page request，guest 补页后回复，DMA 继续完成；进程退出后它的 PASID 失效
- [ ] ATS 翻译请求和 invalidation 按规范往返，guest 解除映射后设备缓存的翻译失效

### amd-vi-emu — 模拟 AMD-Vi（可选）

依赖: pcie-ecam, edu-dev · 参考: AMD I/O Virtualization Technology (IOMMU) Specification、ACPI IVRS、Linux `drivers/iommu/amd/`

给 guest 一个 AMD 设计的硬件 IOMMU：IVRS 表、device table、command buffer、event log。它和 Intel VT-d 解决同一个问题，取舍不同，两者对照着学。

- [ ] 提供 IVRS 表和 AMD-Vi 寄存器，guest 的 amd_iommu 驱动初始化成功，edu-dev 的 DMA 按 device table 和页表翻译
- [ ] command buffer 的 INVALIDATE、COMPLETION_WAIT 按规范完成，非法 DMA 写入 event log 并通知 guest
- [ ] 与 vtd-emu 对比页表格式、失效机制、错误上报的差异，结论写进笔记

### sriov-emu — 模拟带 SR-IOV 的 PF

依赖: pcie-ecam, virtio-net, pci-msix · 参考: PCIe Base Spec（SR-IOV 章节）、OASIS VirtIO Spec（`VIRTIO_F_SR_IOV`）、Linux `drivers/pci/iov.c`；实现参考 QEMU 的 virtio-net-pci SR-IOV 组合

- [ ] PF 带 SR-IOV 扩展 capability，guest `echo N > sriov_numvfs` 后 VF 出现在 `lspci` 中，VF 的 BDF 符合 VF Offset/Stride
- [ ] 每个 VF 有独立的配置空间和 BAR，能作为独立的 virtio-net 设备收发数据
- [ ] `echo 0 > sriov_numvfs` 后 VF 消失，资源完整回收

### sriov-pf-driver — 自己写 SR-IOV PF 驱动

依赖: sriov-emu, edu-dev · 参考: Linux `Documentation/PCI/pci-iov-howto.rst`

- [ ] edu-dev 增加 SR-IOV capability，guest 驱动模块实现 `sriov_configure`，调用 `pci_enable_sriov` 创建 VF
- [ ] VF 由同一个模块以 VF 身份驱动，PF 能给每个 VF 分配资源（例如 DMA 缓冲区配额），VF 之间互不越界

### virtio-admin-vq — PF 管理 VF 的 admin virtqueue

依赖: sriov-emu · 参考: OASIS VirtIO 1.3（Admin Virtqueues、Device groups、SR-IOV group type）、`linux/virtio_pci.h`（`VIRTIO_ADMIN_CMD_*`）、Linux `drivers/vfio/pci/virtio/`、`drivers/virtio/virtio_pci_modern.c`

SR-IOV 之后，PF 的驱动要能管它的 VF：查询能力、代 VF 访问 legacy 寄存器、把 VF 停下来、取出和写回 VF 的内部状态。VirtIO 1.3 把这些命令定义成 PF 上一条专门的 admin virtqueue。Linux 的 `virtio_vfio_pci` 驱动用它把 virtio-net VF 交给 VFIO，并支持 VF 的热迁移。

- [ ] PF 提供 admin virtqueue，`LIST_QUERY`/`LIST_USE` 协商命令集，命令出错时返回规范定义的状态码
- [ ] legacy 访问命令（`LEGACY_COMMON_CFG_*`、`LEGACY_DEV_CFG_*`、`LEGACY_NOTIFY_INFO`）可用，guest 把 VF 绑到 `virtio_vfio_pci` 后，VF 能以 legacy virtio 设备的身份交给下一层
- [ ] `DEV_MODE_SET` 能停住 VF，`DEV_PARTS_METADATA_GET`、`DEV_PARTS_GET`、`DEV_PARTS_SET` 取出和写回 VF 的状态，写回到另一个 VF 之后它从停下的位置继续收发

### virtio-net-ff — 网卡里的流过滤规则

依赖: virtio-admin-vq, virtio-net-rss · 参考: OASIS VirtIO 1.4（Network Device 的 Flow filter、Basic Facilities 的 Device and driver capabilities 与 Device resource objects）

前提: guest 内核的 `virtio_net` 驱动支持 flow filter，用 `grep VIRTIO_NET_FF include/uapi/linux/ -r` 检查。没有时等它合入，不为此自己写一份驱动。

RSS 按哈希把流摊开，说不出“这个地址来的 TCP 进队列 3，那个端口的包丢掉”。流过滤把这样的规则交给网卡：驱动先查询设备支持匹配哪些字段，再经 admin 命令创建匹配模板和规则，规则按优先级逐条比较。

- [ ] guest 用 `ethtool -N` 增加规则后，命中的流进指定的队列或被丢弃，没有命中的仍按 RSS 分流
- [ ] 按优先级决定先后；重叠的规则、超出设备能力的规则、删除正在使用的模板都得到规范定义的错误
- [ ] 流量不停的时候增删规则，不影响没有匹配到的流

### switchdev — 网卡内置交换机

依赖: sriov-pf-driver · 参考: Linux `Documentation/networking/switchdev.rst`、`Documentation/networking/representors.rst`、`Documentation/networking/devlink/devlink-eswitch-attr.rst`；实现参考 `drivers/net/netdevsim/`

一块网卡分出很多 VF 之后，VF 之间、VF 与外面之间的转发发生在网卡里，host 的网桥看不见。智能网卡的做法是给每个 VF 在 host 上配一个代表它的网络接口（representor）：第一个包没有规则可用，从这个接口交给 host 的交换软件；软件算出去向，再把规则下发给网卡，后面的包就不经过 CPU 了。Open vSwitch 的硬件卸载就是这样。这里用自己的教学设备和自己的 PF 驱动把它走一遍。

- [ ] `devlink dev eswitch set ... mode switchdev` 之后，每个 VF 有一个 representor；VF 发出的、网卡没有规则处理的包从对应的 representor 出来，写进 representor 的包到达这个 VF
- [ ] representor 加进 guest 内核的网桥，或者用 `tc flower` 下发规则之后，匹配的流由设备直接转发，representor 上的包数不再增加，内容仍然正确
- [ ] 规则过期、MAC 换到别的端口、VF 被删除时，设备里的表项随之撤掉，不会把包送错地方

### igb-sriov — 带 SR-IOV 的真实网卡模型（可选）

依赖: sriov-emu, emu-net · 参考: Intel 82576 Gigabit Ethernet Controller Datasheet、Linux `drivers/net/ethernet/intel/igb/`、`igbvf/`、`tools/testing/selftests/vfio/lib/drivers/igb`

sriov-emu 的 VF 是 virtio 设备，PF 和 VF 之间的资源划分由 virtio 规范定义；真实网卡的 SR-IOV 由硬件自己划分队列、mailbox 和交换。模拟 82576 可以让原厂 igb/igbvf 驱动和内核 VFIO selftests 里的 igb 驱动直接运行。

- [ ] igb 驱动加载并创建 VF，igbvf 驱动在 VF 上收发，PF 和 VF 之间的 mailbox 消息按 datasheet 往返
- [ ] VF 之间、VF 与 PF 之间按内部交换转发，MAC/VLAN 过滤生效
- [ ] guest 把 VF 绑到 vfio-pci，内核 VFIO selftests 的 igb 驱动用例通过

### guest-vfio — guest 内的 VFIO

依赖: viommu, sriov-emu

- [ ] guest 把 sriov-emu 的 VF 绑定到 `vfio-pci`，guest 内一个用户态程序映射 BAR 并完成 DMA 收发
- [ ] VF 的 DMA 只能访问这个程序映射过的 IOVA

### vfio-pci — PCI 设备直通

依赖: vfio-mdev, guest-vfio, nested-virt · 参考: `linux/vfio.h`、`linux/iommufd.h`

前提: 一个有 IOMMU 并能把 PCI 设备交给 `vfio-pci` 的环境。在家没有合适硬件时，用 minivmm 自己搭：外层 minivmm 提供 viommu 和 sriov-emu 的 VF，guest 里开 nested-virt，再运行一个 minivmm 把 VF 直通给最内层 guest。

- [ ] 经传统的 VFIO group 和 container 打开设备，把 guest RAM 全部 DMA map 进 IOMMU 地址空间，内存布局变化时同步更新
- [ ] 同样的事经 iommufd 完成：打开 `/dev/vfio/devices/vfioN`，绑定 iommufd，在 IOAS 里映射 guest RAM 并把设备 attach 上去；启动参数可以在两条路径之间切换
- [ ] 配置空间转发，BAR 直接 mmap 进 guest，MSI/MSI-X 经 irqfd 送达
- [ ] 最内层 guest 用原厂驱动正常使用直通进来的设备
- [ ] 失败时输出 region/IRQ 元数据和 ioctl 的 errno
- [ ] （前提: 有硬件 IOMMU 和 APICv/AVIC 的 host）直通设备的 MSI 经 KVM 的 irqbypass 走 posted interrupt 直接送达运行中的 vCPU，对比关闭时的 exit，结论写进笔记

### iommufd-nesting — 嵌套 IOMMU 翻译

依赖: vfio-pci, pasid-sva · 参考: Linux `Documentation/userspace-api/iommufd.rst`、`linux/iommufd.h`（`IOMMU_HWPT_ALLOC_NEST_PARENT`、`IOMMU_HWPT_DATA_VTD_S1`、`IOMMU_HWPT_INVALIDATE`、`IOMMU_FAULT_QUEUE_ALLOC`）、Linux `drivers/iommu/intel/nested.c`

vfio-pci 让 VMM 用 IOMMU 的一套页表把 GPA 翻译成 HPA，guest 想要自己的 IOMMU 时，VMM 只能把 guest 的每次映射转成一次 host 映射，guest 改页表就要 exit。嵌套翻译把两级都交给硬件：guest 的第一级页表（IOVA → GPA）原样交给 IOMMU，VMM 只管第二级（GPA → HPA）。环境同样用 minivmm 自己搭：外层 minivmm 提供 vtd-emu（带 scalable mode 和嵌套翻译）和 sriov-emu 的 VF，guest 里开 nested-virt，再运行一个 minivmm 把 VF 直通给 L2。

- [ ] L1 的 minivmm 用 `IOMMU_HWPT_ALLOC_NEST_PARENT` 建第二级 HWPT，再按 L2 guest 的 VT-d 上下文建 `IOMMU_HWPT_DATA_VTD_S1` 的嵌套 HWPT，L2 的第一级页表不经 VMM 翻译直接生效
- [ ] L2 guest 的 IOTLB invalidation 经 `IOMMU_HWPT_INVALIDATE` 交给 L1 内核，解除映射之后旧 IOVA 不可用
- [ ] L2 设备的 DMA 缺页或越权经 `IOMMU_FAULT_QUEUE_ALLOC` 建的 fault 队列回到 L1 的 minivmm，再作为 VT-d fault 注入 L2
- [ ] 同一负载下对比 L2 guest 频繁映射和解除映射时，嵌套翻译与“guest 每次映射都 exit”两种做法的 exit 次数，结论写进笔记

---

## 接入管理工具

### libvirt-driver — 用 virsh 管理虚拟机

依赖: vm-pause, acpi-events, pvpanic, virtio-blk, virtio-net, virtio-console · 参考: libvirt 文档 `docs/daemons.rst`、`docs/formatdomain.rst`，源码 `src/driver-hypervisor.h`；Cloud Hypervisor 驱动 `src/ch/` 作实现参考

前提: libvirt 源码树和它的编译依赖。开始前先核对 libvirt 能不能加载树外编译的驱动：不能时驱动只能放在 libvirt 源码树的分支里，本仓库只放 VMM 一侧的改动和测试。

VMM 只管一台正在运行的虚拟机，libvirt 管一台机器上所有的虚拟机：配置写成 XML 保存下来，启动时准备好资源再拉起 VMM 进程，之后经控制接口查询和操作它。为 mini-vmm 写一个驱动，要学的是这两层怎样分工：谁保存配置，谁创建 TAP，谁知道虚拟机还活着，管理进程重启之后凭什么找回它。

不伪装成 QEMU（把 `<emulator>` 指向 mini-vmm），因为那样要模仿 QEMU 的命令行、QMP 和能力探测，它们随 QEMU 版本变化，学到的是 QEMU 的历史而不是管理层的设计。驱动直接用 monitor 的文本协议，不需要 JSON 接口。

- [ ] `virsh -c minivmm:///session` 能定义、启动、列出虚拟机，正常关机（ACPI 电源按钮）和强制停止都生效，不需要特权
- [ ] XML 里的 vCPU 数、内存、磁盘和网卡在 guest 里看得到；XML 里有 mini-vmm 不支持的设备或属性时，定义或启动失败并指出是哪一个，不会悄悄忽略
- [ ] TAP 由管理虚拟机的守护进程创建，把 fd 传给 VMM，VMM 自己不需要创建网卡的权限
- [ ] `virsh suspend` 和 `virsh resume` 生效
- [ ] `virsh console` 能登录 guest，断开后可以再次连接
- [ ] 虚拟机自己关机、VMM 被杀死、guest panic 之后，`virsh list --all` 的状态和 `virsh domstate --reason` 的原因正确
- [ ] 管理虚拟机的守护进程重启时，运行中的虚拟机不受影响，重启后能重新接管并正常关机

## 状态保存与迁移

### snapshot — 暂停、保存与恢复

依赖: vm-pause, kvmclock, qcow2 · 参考: `linux/kvm.h`（vCPU、irqchip、PIT、clock 状态相关 ioctl，`KVM_VCPU_TSC_CTRL`、`KVM_CLOCK_REALTIME`）

前提: 恢复 TSC offset 和墙钟需要 host 内核提供 `KVM_VCPU_TSC_CTRL` 和 `KVM_CLOCK_REALTIME`，开始前查 host 的 `linux/kvm.h`。

- [ ] vCPU 寄存器、LAPIC/IOAPIC/PIT、kvmclock、TSC offset、所有已实现设备的状态都能序列化，格式带版本号
- [ ] 保存后在新进程里恢复，guest 继续运行，网络和磁盘 I/O 正常
- [ ] 磁盘和内存停在同一时刻：保存后 guest 继续写盘，再恢复到保存点，磁盘内容也回到那一刻，文件系统不需要修复。只恢复内存会让 guest 缓存的文件系统状态和磁盘对不上
- [ ] 恢复后 guest 的 TSC 和 kvmclock 不回退，`CLOCK_REALTIME` 按 kvmclock 里程碑定下的暂停语义衔接

### guest-agent — 请 guest 配合的操作

依赖: snapshot, virtio-console · 参考: QEMU `docs/interop/qemu-ga.rst`、`qga/qapi-schema.json`

前面的机制都是 VMM 拦截 guest 的操作，有些事只靠拦截做不到，例如让 guest 把文件系统缓存刷到盘上再冻结。guest agent 是 guest 里的一个守护进程，经 virtio-console 的命名端口接收 VMM 的请求。guest 侧直接用 Arch 的 `qemu-guest-agent` 包，它的 JSON 协议是 guest 侧协议，VMM 在 monitor 里只实现发请求的最小客户端，和 `AGENTS.md` 排除的 JSON 管理 API 不是一回事。

- [ ] monitor 命令经 agent 完成 `guest-sync` 和 `guest-ping`，`guest-get-time` 返回的时间和 host 一致
- [ ] snapshot 前经 `guest-fsfreeze-freeze` 冻结文件系统、保存后 thaw，guest 写盘负载下恢复的镜像不需要 fsck 修复
- [ ] guest 里没有运行 agent 时，请求在超时后报错，VMM 和 guest 都不受影响

### dirty-log — 脏页跟踪

依赖: snapshot · 参考: `linux/kvm.h`（`KVM_GET_DIRTY_LOG`、dirty ring）

- [ ] 开启脏页跟踪后，guest 写内存的页被准确记录，设备 DMA 写入的页由 VMM 自己补记
- [ ] 增量保存只写脏页，恢复结果与全量保存一致

### live-migration — 预拷贝热迁移

依赖: dirty-log · 参考: QEMU `docs/devel/migration/`（只看机制，格式自己定）

guest 运行的同时把内存传过去，传输期间被写过的页再传一遍，剩下的够少时停机传完最后一批。难点不在传输：guest 写得比网络快时永远传不完，途中任何一步都可能失败，而目标端收到的每个字节都来自网络，不能相信。

- [ ] 本机两个进程之间，预拷贝迭代传输脏页，停机阶段传送剩余页和设备状态，目标进程接着运行 guest
- [ ] 迁移期间 guest 内的网络连接不断，迁移后磁盘内容一致，停机时间可以测量
- [ ] 虚拟机换了位置之后，交换机还按旧的端口转发：目标进程经 `VIRTIO_NET_F_GUEST_ANNOUNCE` 请 guest 发出免费 ARP 和主动的邻居通告，外面主动发来的包不用等地址表过期就能送到新的位置
- [ ] 迁移后 guest 的 TSC 不回退，墙钟和 host 的偏差不超过停机时间
- [ ] 可以设停机时间和带宽的上限，预计剩余的停机时间不超过上限才切换；monitor 能查到已传、剩余和脏页产生的速度；全零页不传内容
- [ ] guest 持续写内存、一直达不到停机时间上限时，VMM 逐步降低 vCPU 的速度让传输收敛，迁移结束后速度恢复
- [ ] 切换之前随时可以取消；目标端被杀死、连接断开或加载失败时，源端继续运行，之后还能再迁移一次
- [ ] 两端的配置（内存大小、设备、feature）或状态格式的版本号不一致时，在传内存之前就拒绝并指出哪一项不同
- [ ] 有状态留在 host 上、带不走的设备（文件共享、用户态网络协议栈、没有迁移支持的 vhost 后端）时，开始迁移就报错并指出是哪个设备
- [ ] 目标端先启动等待，切换时才取得磁盘的锁：源端停止写盘、刷盘并放开锁之后目标端才打开，任何时刻只有一端能写
- [ ] 把迁移数据截断或随机改动后交给目标端，它只会报错退出，不会越界访问或卡住
- [ ] 源端和目标端各有自己的网络，经 TCP 传输，磁盘在共享存储上：迁移后磁盘内容一致，第三方到 guest 的连接不断

### vhost-migration — vhost 后端的脏页与队列位置

依赖: live-migration, vhost-net, vhost-user-blk, vhost-vsock · 参考: `linux/vhost.h`、`linux/vhost_types.h`（`VHOST_F_LOG_ALL`、`VHOST_SET_LOG_BASE`、`VHOST_VRING_F_LOG`、`VHOST_GET_VRING_BASE`）、Linux `drivers/vhost/vhost.c`（`vhost_log_write`）、QEMU `docs/interop/vhost-user.rst`（Migration、Inflight I/O tracking）、OASIS VirtIO Spec（Socket Device 的 transport reset 事件）

队列交给 vhost 之后，往 guest 内存写数据的是 host 内核线程或另一个进程。它们不经过 guest 的页表，KVM 的脏页跟踪看不到；也不经过 VMM，VMM 没法补记。漏掉这些页不会报错，只会让迁移后的 guest 内存悄悄损坏，所以由处理队列的一方自己记录写过哪些页。

- [ ] vhost-net 收包过程中迁移：vhost 把写过的 buffer 和 used ring 记进 VMM 给的位图，VMM 合并进脏页集合，迁移后 TCP 连接不断，下载内容的校验和正确
- [ ] 不打开 vhost 的脏页记录重做一次，能看到迁移后的 guest 内存与源端不一致，说明这一项是必要的
- [ ] 切换时先停下 vhost，取回队列位置，再在目标端从同一位置接着处理，没有丢失或重复处理的描述符
- [ ] `build/vhost-user-blk` 经共享内存记录脏页，读写负载下迁移后磁盘和 guest 内存一致，已提交未完成的请求不丢
- [ ] vhost-vsock 迁移后 guest 收到 transport reset，已有连接明确断开，新连接正常建立

### migration-multifd — 多条连接并行传输

依赖: live-migration

一条 TCP 连接的发送和接收各在一个线程里，网络够快时先占满的是 CPU。多条连接能并行，但页之间没有了先后次序：同一页的旧内容可能比新内容晚到。

- [ ] 用 N 条连接传输内存，每条连接在两端各有自己的线程；同一次运行里比较不同的 N，能指出瓶颈在 CPU 还是在网络
- [ ] guest 持续写内存时，迁移后的内存与源端一致，同一页的旧内容不会盖掉新内容
- [ ] 其中一条连接断开时整个迁移失败，源端继续运行，两端的线程和连接都被清理

### storage-migration — 不用共享存储的迁移

依赖: live-migration, virtio-blk

磁盘在本机时要连磁盘一起搬。磁盘比内存大得多、写得慢得多，所以先复制磁盘，两边追平以后，guest 的每次写同时写两边，再开始迁移内存。

- [ ] 两个 VMM 进程各用自己的磁盘文件，guest 写盘负载下迁移，切换后两边的磁盘内容一致，guest 里的文件系统不需要 fsck 修复
- [ ] 复制途中 guest 的写不丢：同一扇区正在复制时被 guest 改写，目标端最后是新内容
- [ ] 取消或目标端断开后，源端的磁盘照常读写，没有残留的双写

### live-update — 换掉运行中的 VMM 进程

依赖: snapshot, mem-backend, virtio-net · 参考: QEMU `docs/devel/migration/CPR.rst`、`unix(7)`（`SCM_RIGHTS`）

给 VMM 换新的程序时不需要搬内存：guest 内存是一个 memfd，把它和 TAP 的 fd 经 unix socket 交给新进程，新进程映射同一块内存，恢复 vCPU 和设备状态后接着运行。KVM 的 fd 不能这样交，因为内核只允许创建它的地址空间使用，所以虚拟机要在新进程里重新建立。

- [ ] 新进程接手运行中的 guest，guest 里的进程和 TCP 连接都在，内存没有被复制，停机时间与内存大小无关
- [ ] 新进程启动或恢复失败时，旧进程继续运行 guest
- [ ] 交接的任何时刻都只有一个进程在运行 vCPU 和读写磁盘

### migration-lab — 两台 host 的实验环境

依赖: live-migration, cpu-model

前提: host 支持嵌套虚拟化。

同一台机器上的两个进程共用内核、时钟、CPU 和文件缓存，很多迁移问题在那里不会出现。这里用两台小虚拟机充当 host，各有自己的内核，里面运行 minivmm；中间是一个网桥，磁盘在 NFS 上，网桥上再接一个客户端，从外面观察 guest。`tools/nested_kvm.sh` 已经能在虚拟机里运行 minivmm，在它的基础上做。

- [ ] 一条命令启动两台 host、NFS 服务和客户端，结束后全部清理；内存占用在普通开发机上放得下，也不需要改动开发机的网络配置
- [ ] 能用命令断开和恢复任意一条连接，能给两台 host 不同的 CPU feature 和有偏差的时钟
- [ ] 在两台 host 之间完成一次 live-migration：客户端到 guest 的连接不断，guest 的墙钟偏差不超过停机时间，磁盘内容一致
- [ ] guest 使用目标 host 没有的 CPU feature 时，迁移被拒绝；换成两边都支持的固定型号后能迁移

### libvirt-migration — 用 virsh 热迁移

依赖: libvirt-driver, migration-lab, cpu-model · 参考: libvirt 文档 `docs/migration.rst`，源码 `src/libvirt-domain.c`（迁移的各个阶段）、`src/driver-hypervisor.h`；QEMU 驱动 `src/qemu/qemu_migration.c` 作实现参考

VMM 只会把一台虚拟机的状态传给另一个 VMM 进程，不知道目标机器合不合适，也不知道传完以后谁该活着。这些由管理层决定：先在目标端检查并准备好虚拟机，再让两边的 VMM 传输，最后确认只留下一个。要学的是这个分布式的切换过程：两边各自可能在任何一步失败，而两边同时运行会写坏共享的磁盘。

- [ ] `virsh migrate --live` 把运行中的虚拟机迁到另一个 libvirt 实例，guest 里的网络连接不断，迁移后源端不再有这台虚拟机
- [ ] 目标端缺少磁盘，或者 CPU 特性不满足时，在传输开始之前就拒绝并指出原因，源端不受影响
- [ ] 传输中途目标端的 VMM 被杀死或者迁移被取消，源端的虚拟机继续运行，目标端不留下残余的进程和配置
- [ ] `virsh domjobinfo` 显示进度，`virsh domjobabort` 取消迁移，`virsh migrate-setmaxdowntime` 设置停机时间上限
- [ ] 在迁移的每个阶段分别让一方失败，都没有出现两边的 vCPU 同时运行的时刻
- [ ] 在 migration-lab 的两台 host 之间完成一次 `virsh migrate --live`，磁盘在 NFS 上，第三台机器到 guest 的连接不断
- [ ] 传输途中和最后切换时分别断开两台 host 之间的网络，guest 最多只在一边运行，并且断网之后有确定的恢复办法：切换的瞬间源端无法知道目标端是否已经开始运行，这时两边都停好过两边都跑

### postcopy — 后拷贝热迁移

依赖: live-migration, mem-backend · 参考: `userfaultfd(2)`、`Documentation/admin-guide/mm/userfaultfd.rst`

前提: guest 内存的缺页会发生在 KVM 里，所以 userfaultfd 要能处理内核态的缺页：需要读写 `/dev/userfaultfd` 的权限，或者打开 `vm.unprivileged_userfaultfd`。

- [ ] 目标端先运行 guest，缺页经 userfaultfd 按需向源端拉取，后台同时推送剩余页
- [ ] 高写入负载下预拷贝无法收敛时，切换到后拷贝能完成迁移
- [ ] 后拷贝途中断开网络：最新的内存分散在两端，任何一端都不能单独继续，guest 暂停而不是退出；重新连接后接着传完，guest 继续运行

### vfio-migration — 带直通设备热迁移

依赖: vfio-mdev, live-migration · 参考: `linux/vfio.h`（`VFIO_DEVICE_FEATURE_MIG_DEVICE_STATE`、`VFIO_DEVICE_FEATURE_MIG_DATA_SIZE`、`vfio_precopy_info`）、Linux `samples/vfio-mdev/mtty.c` 的迁移实现、`Documentation/driver-api/vfio.rst`

直通设备的状态在硬件里，VMM 看不到也拷不走。VFIO 迁移 v2 给设备定义了一个状态机（RUNNING、PRE_COPY、STOP、STOP_COPY、RESUMING……），每次状态转换可能返回一个 fd，从里面读出或写进设备状态的字节流，格式由设备驱动自己决定。mtty 实现了这个接口，不需要硬件。

- [ ] 迁移时 minivmm 按 v2 状态机驱动 mtty：源端经 PRE_COPY、STOP_COPY 读出设备状态，目的端经 RESUMING 写回，guest 的串口会话迁移后继续，迁移过程中收发的字符不丢不重
- [ ] 状态转换的弧按 `vfio.h` 里的规则走，不支持的转换按规则拆成多步；设备状态大小经 `MIG_DATA_SIZE` 报告进迁移进度
- [ ] 迁移失败（目的端写回出错、中途取消）时源端设备回到 RUNNING，guest 继续运行

### vf-migration — 热迁移直通的 virtio-net VF

依赖: vfio-migration, virtio-admin-vq, iommufd-nesting · 参考: Linux `drivers/vfio/pci/virtio/migrate.c`、`linux/iommufd.h`（`IOMMU_HWPT_SET_DIRTY_TRACKING`、`IOMMU_HWPT_GET_DIRTY_BITMAP`）

SR-IOV、VFIO 迁移、admin virtqueue 三条线在这里汇合。环境用 minivmm 自己搭：外层 minivmm 提供 vtd-emu（带嵌套翻译和 Dirty 位）和带 admin virtqueue 的 sriov-emu，guest 里开 nested-virt，L1 把 VF 绑到 `virtio_vfio_pci` 并直通给 L2，再把 L2 迁移到另一个 L1 实例。VF 自己不记录 DMA 写过哪些页，所以脏页来自 IOMMU：第二级页表的 Dirty 位。

- [ ] L1 的 minivmm 经 iommufd 打开 VF 的脏页跟踪，迁移期间设备 DMA 写过的页由 `IOMMU_HWPT_GET_DIRTY_BITMAP` 取回并补进脏页集合
- [ ] L2 guest 在 iperf3 收发过程中被迁移到另一个 L1 实例，迁移后网络继续工作，TCP 连接不断，传输的数据校验一致
- [ ] 关掉 IOMMU 脏页跟踪重做一次，看到迁移后的 guest 内存与源端不一致（DMA 写入的页没有被重传），说明这一项是必要的

---

## 固件与机密计算

### fw-cfg-seabios — 经 SeaBIOS 和 GRUB 启动

依赖: emu-blk, pci-bus · 参考: QEMU `docs/specs/fw_cfg.rst`、SeaBIOS 源码、ACPI spec

到这里之前 VMM 一直直接装载内核。这个里程碑补上 BIOS 启动链：复位向量 → 固件 → 磁盘上的引导程序 → 内核。

- [ ] 实现 fw_cfg 接口，VMM 把 E820、ACPI 表、启动顺序交给固件
- [ ] SeaBIOS 映射在 4 GiB 以下的复位向量处，从实模式开始执行，串口能看到固件输出
- [ ] 固件依赖的芯片组寄存器（例如 shadow RAM 控制）按 SeaBIOS 源码确认后实现
- [ ] SeaBIOS 从 AHCI 盘上的 GRUB 启动 Arch，结果和直启一致

### ovmf-uefi — 经 UEFI 启动

依赖: fw-cfg-seabios, pcie-ecam · 参考: UEFI Specification、OVMF 源码、CFI flash 规范

- [ ] 实现 pflash 设备，OVMF 的代码区只读、变量区可写并持久化到 host 文件
- [ ] OVMF 从 EFI 系统分区启动 Arch
- [ ] guest 里用 `efibootmgr` 修改启动项，重启后修改仍然生效

### sev-csv — 机密虚拟机

依赖: ovmf-uefi, mem-backend · 参考: AMD SEV API Specification、Linux `Documentation/virt/kvm/x86/amd-memory-encryption.rst`

前提: CPU 支持 SEV（AMD）或 CSV（海光），host 内核开启对应支持。

- [ ] 按 SEV launch 流程启动 guest，guest dmesg 报告内存加密已启用
- [ ] host 直接读取 guest 私有内存只能看到密文
- [ ] launch measurement 能在 host 侧独立算出并校验

### sev-snp — 带完整性保护的机密虚拟机

依赖: sev-csv, guest-memfd · 参考: AMD SEV Secure Nested Paging Firmware ABI Specification、AMD APM Vol. 2（RMP）、Linux `Documentation/virt/kvm/x86/amd-memory-encryption.rst`（`KVM_SEV_SNP_LAUNCH_*`）

前提: CPU 支持 SEV-SNP，host 内核和固件开启 SNP。

SEV 只加密内存，hypervisor 仍能把一页换成另一页、把旧密文重放回去。SNP 加上反向映射表（RMP）记录每一页属于谁，guest 私有内存放在 guest_memfd 里，共享和私有的转换要 guest 自己确认（PVALIDATE）。

- [ ] 用 guest_memfd 作私有内存，按 `KVM_SEV_SNP_LAUNCH_START`/`UPDATE`/`FINISH` 启动 guest，guest dmesg 报告 SNP 已启用
- [ ] guest 请求的共享/私有转换经 `KVM_HC_MAP_GPA_RANGE` 完成，VMM 改写私有页的尝试被 RMP 拦下
- [ ] guest 取得的 attestation report 里的 measurement 与 host 侧独立算出的一致

### tdx — Intel TDX 机密虚拟机

依赖: ovmf-uefi, guest-memfd · 参考: Intel TDX Module 规范、Linux `Documentation/virt/kvm/x86/intel-tdx.rst`、`Documentation/arch/x86/tdx.rst`

前提: CPU 支持 TDX，host BIOS、内核开启 TDX，装有 TDX module。

TDX 用一个 CPU 里的受保护模块（TDX module）管理 guest 的状态和页表，KVM 只能经 SEAMCALL 请它办事，guest 寄存器、私有内存 VMM 都碰不到。VMM 能看到的 exit 也换成了 guest 主动发出的 TDVMCALL。

- [ ] 用 `KVM_TDX_INIT_VM`、`KVM_TDX_INIT_MEM_REGION`、`KVM_TDX_FINALIZE_VM` 启动 TD，guest dmesg 报告 TDX 已启用
- [ ] guest 的 MMIO、PIO、CPUID 经 TDVMCALL 退出到 VMM 并正确处理，私有内存 VMM 读不到
- [ ] guest 取得的 TD quote 里的 MRTD 与 host 侧独立算出的一致

### tee-io — 机密设备直通

依赖: cxl-mem, sev-snp · 参考: PCIe Base Spec（DOE、IDE、TDISP）、DMTF SPDM（DSP0274）、Linux `Documentation/driver-api/pci/tsm.rst`、`drivers/pci/tsm.c`、`drivers/pci/ide.c`

机密虚拟机信不过 hypervisor，也就信不过 hypervisor 模拟或转交的设备。TEE-IO 让设备自己证明身份（SPDM 经 DOE 邮箱交换证书和测量值），链路上的 TLP 用 IDE 加密，设备接口按 TDISP 的状态机锁定后才交给机密 guest。这个里程碑先在模拟设备上把 DOE、SPDM、IDE 的设备侧做出来，再在有硬件的 host 上走完 TDISP。

- [ ] 设备带 DOE extended capability，SPDM responder 经 DOE 响应 GET_VERSION、GET_CAPABILITIES、NEGOTIATE_ALGORITHMS、GET_CERTIFICATE、CHALLENGE，guest 里的 SPDM requester 用测试证书链验证通过
- [ ] 设备和 root port 带 IDE extended capability，guest 的 PCI IDE 代码枚举出 stream 和 key 资源
- [ ] （前提: 有 SEV-TIO 或 TDX Connect 的 host）设备经 PCI TSM 完成 TDISP 的 LOCK 和 RUN，被分配给机密 guest，guest 验证设备报告后接受它

---

## 内核实验平台

有了能承载发行版的 VMM，就可以把 guest 内核当作实验对象，从两边同时施压：guest 里的程序从系统调用这一边，VMM 从硬件这一边。这一章做的是让两边配合起来的工具。

### guest-runner — 一条命令在指定内核上跑一个测试

依赖: monitor, virtio-9p, virtio-vsock, virtio-balloon, virtio-mem · 参考: virtme-ng（只作实现参考）、Linux `Documentation/dev-tools/testing-overview.rst`、`tools/testing/selftests/`

只是换一个内核跑一条命令，virtme-ng 已经做得很好。这里多出来的是同步点：测试进行到指定的一步时停下来，由 VMM 改变硬件环境，再让它继续。现成的测试集大多在安静的机器上跑，内存热插拔、设备复位这类事件发生在它们中间的情形很少被测到。

- [x] 一条命令完成：启动干净的 guest（对磁盘的改动用完即弃），只读共享程序目录、可写共享结果目录，运行命令，以它的退出码退出
- [x] guest 内核的报告（Oops、KASAN、lockdep、hung task 等）即使在命令成功时也算失败；guest 崩溃、卡死、测试失败三者有不同的结果；保存内核日志和重现用的命令
- [x] 被测内核可以是钉住 commit 以外的树（主线最新、子系统维护者的树），并能叠加调试配置片段（KASAN、`DMA_API_DEBUG`、`DEBUG_SG`、lockdep）
- [x] guest 里的测试经 vsock 报告到达同步点并等待，host 执行指定的 monitor 命令之后放行；同一组步骤重跑时，事件落在同一个位置
- [x] 同一个测试先不加事件跑出基线，再加上内存热插拔、气球等事件，只报告多出来的失败；用 kselftest 的一个子集演示

### virtio-fault-inject — 合法但少见的设备时序，和 guest 驱动的健壮性

依赖: virtio-blk, virtio-net, guest-runner · 参考: OASIS VirtIO Spec（各设备的 Device Requirements）、Linux `drivers/virtio/virtio_ring.c`、`drivers/block/virtio_blk.c`、`drivers/net/virtio_net.c`、`Documentation/fault-injection/fault-injection.rst`、`Documentation/dev-tools/gcov.rst`

平时的设备很少乱序、很少变慢，也很少在请求进行到一半时消失，驱动里对应的代码因此很少运行，错误大多藏在拆除、恢复和出错的路径上。这里让设备在规范允许的范围内尽量难伺候，再和日常的管理操作撞在一起。重点不放在违反规范的设备上：那样找到的问题没有真实的设备会触发，上游维护者不会当成 bug。

- [x] 设备可以按指令改变完成的时机和次序：延迟、乱序、攒成一批，多余的和合并的中断，任意时刻的配置变更。每一种都写明规范里允许它的条款和真实设备上会出现的场景；打开时数据内容始终正确；每次注入的位置有日志，同一个种子重现同一组步骤
- [x] 上面的每一种都能和管理操作组合：请求进行中拔设备、解绑驱动、改队列数、休眠恢复，以及 guest 内存分配失败（`fail-nth`）。probe 和拆除过程里的注入点逐个枚举，不靠随机碰运气
- [x] 判据有三条，缺一不可：内核调试选项没有报告；数据正确；注入停止后设备能重新使用，移除时不卡死
- [x] 能说明查得有多全：撤掉若干历史 bug 的修复，统计能重新找到几个；用 gcov 列出驱动里从没执行过的出错分支。没找到的和没执行到的写进笔记并说明原因
- [x] 在主线内核上对现有的各种 virtio 设备跑完一遍。发现的问题先在 QEMU 上用普通操作重现，再按上游流程报告或修复
- [x] 违反规范的设备只作演示：used 环的 `len` 超过 buffer、`id` 越界或重复时，看清驱动已有的检查怎样反应，写进笔记

---

## 关联实验

这些实验研究的是 host 内核子系统，不改 minivmm 的代码。单列出来，是为了避免 VMM 为了容纳所有东西而膨胀。

### iommufd-selftest — IOMMUFD mock 测试

依赖: 无 · 参考: Linux `tools/testing/selftests/iommu/`、`CONFIG_IOMMUFD_TEST`

- [ ] 自编译开启 `CONFIG_IOMMUFD_TEST` 的内核，在 Arch guest 里跑通 iommu selftests
- [ ] 弄清 mock IOMMU 下 IOAS、HWPT、DMA 映射对象的生命周期，写成笔记
