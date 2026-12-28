# 从零入门虚拟化：virtio-mmio

Virtio 设备最常见的样子是 PCI 设备：Guest 从 PCI 总线上枚举它，通过 BAR 和 Capability 找到控制接口，配置 Virtqueue，再利用 MSI-X 收到完成通知。

这一章做一个对照实验：把同样的网卡或磁盘从 virtio-pci 换成 virtio-mmio。应用仍然通过网络接口或者块设备访问它，Virtqueue 也仍然位于 Guest Memory 中。真正变化的是 Guest 如何找到设备、配置设备、通知设备，以及设备怎样通知 Guest。

## 1. 先把设备用起来

### 1.1 在 QEMU 中切换 Transport

以 Virtio 网卡为例，假设已经有一个名为 `n0` 的网络后端：

| 设备类型 | PCI Transport | MMIO Transport |
| --- | --- | --- |
| 网卡 | `-device virtio-net-pci,netdev=n0` | `-device virtio-net-device,netdev=n0` |
| 磁盘 | `-device virtio-blk-pci,drive=d0` | `-device virtio-blk-device,drive=d0` |

这里的 `-device` 后缀表示将 Virtio 功能设备挂到机器提供的适当 Virtio Bus，而不是所有 Machine Type 都能凭空创建 MMIO Transport。比如 ARM 的 `virt` Machine 同时提供 PCIe 和 virtio-mmio；x86 的 `microvm` 默认可以不依赖 PCI，较新的 QEMU 也支持选择启用 PCIe。

对于我们熟悉的 x86/KVM 环境，可以用已有的 Linux 内核及根文件系统做实验。例如：

```sh
qemu-system-x86_64 -machine microvm -enable-kvm -cpu host \
    -m 512M -smp 2 -nodefaults -no-user-config -nographic \
    -serial stdio -kernel bzImage \
    -append "console=ttyS0 root=/dev/vda" \
    -drive id=d0,file=rootfs.img,format=raw,if=none \
    -device virtio-blk-device,drive=d0 \
    -netdev user,id=n0 -device virtio-net-device,netdev=n0
```

这是启动参数示例，需要替换成自己实际可启动的内核、磁盘和 root 参数；若驱动位于模块而非内建，可能还需要对应的 initrd。

Guest 内核须支持 `CONFIG_VIRTIO_MMIO`、具体功能驱动，以及机器所采用的设备发现方式。QEMU 的 MMIO Transport 还存在 legacy/modern 之分，若实验需要明确使用 modern 接口，可检查对应版本的 `virtio-mmio.force-legacy` 属性并设为 false。

### 1.2 Guest 用户态能观察到什么

进入 Guest 后：

```sh
lspci
ls /sys/bus/platform/drivers/virtio-mmio/
ls -l /sys/bus/virtio/devices/
lsblk
ip link
cat /proc/interrupts
```

如果没有其他 PCI 设备，`lspci` 不会发现这些 MMIO 设备。它们可以通过 Platform Bus 和 Virtio Bus 找到，最终仍然产生普通的块设备、网卡等。

这里尤其值得看 `/sys/bus/virtio/devices/` 中的符号链接：Virtio Device 的父设备究竟是 PCI Device 还是 Platform Device？

![不同 Transport 下相同 Virtio 功能设备的层次关系](./assets/images/device-topology.svg)

对于应用程序而言，Transport 的差异通常已经被内核驱动封装了。它没有必要知道磁盘的队列通知来自 PCI BAR 还是固定地址的 MMIO 寄存器。

### 1.3 PCI 和 MMIO 为什么能并列

PCI 是一套设备互连和资源管理体系；MMIO 是一种设备寄存器访问机制，两者本来就不处于同一个抽象层次。PCI 设备的 BAR 完全可以映射成 MMIO 地址，并由 CPU 通过访存指令访问。

Virtio 语境下，二者并列，是因为比较的是 **Transport：设备如何呈现给 Guest**。

- virtio-pci：通过 PCI 设备暴露 Virtio 的控制接口。
- virtio-mmio：直接把 Virtio 控制接口呈现为平台上的 MMIO 寄存器窗口，并提供中断资源。

如果为了理解而重新命名，后者甚至可以想象成 virtio-platform。但规范采用的是 virtio-mmio。

Virtio 的功能驱动则只关心设备语义。以 virtio-blk 为例，磁盘请求格式、Virtqueue 中的 descriptor、数据 Buffer 以及完成状态，并不会因为 Transport 变化而改变。

Linux 通过 `virtio_config_ops` 将 Feature 协商、设备状态、队列创建、删除和复位等操作的实现差异封装起来。

## 2. Guest 怎么知道设备存在？

PCI 提供标准的配置空间访问机制：操作系统可以枚举设备，并发现其资源。

Platform Bus 本身没有这种通用的硬件枚举机制，Guest 必须先得到设备资源描述。

这个描述至少需要告诉 Guest：**设备是什么类型的 Transport、寄存器在哪里、用什么中断。**

这里的地址和 IRQ 通常由平台预先决定，并不是 Linux 驱动里必须写死一个地址。VMM 在虚拟物理地址空间中安排设备，同时生成相应的描述。

### 2.1 Device Tree

以 ARM 为例，设备树节点可以像这样（简化表示，具体 cell 数量与中断编码取决于父节点及 interrupt controller）：

```dts
virtio_mmio@10001000 {
    compatible = "virtio,mmio";
    reg = <0x10001000 0x1000>;
    interrupts = <42>;
};
```

| 属性 | 含义 |
| --- | --- |
| `compatible` | 匹配 virtio-mmio Transport 驱动 |
| `reg` | MMIO 地址范围 |
| `interrupts` | 中断资源描述 |

Linux 可以根据节点创建 Platform Device，匹配 `virtio_mmio` 驱动。

### 2.2 ACPI

ACPI 和 Device Tree 承担相似的职责，但采用另一种描述方式。VMM 可以在 DSDT 或 SSDT 中提供如下对象：

```asl
Device (VR00)
{
    Name (_HID, "LNRO0005")
    Name (_UID, 0)

    Name (_CRS, ResourceTemplate ()
    {
        Memory32Fixed (ReadWrite, 0xFEB00000, 0x1000)
        Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive)
        {
            20
        }
    })
}
```

`LNRO0005` 是 Linux 的 virtio-mmio ACPI 匹配 ID；`_CRS` 提供内存与中断资源。在 x86 上，中断描述符中的 GSI 会通过 ACPI 及中断子系统建立到 Linux IRQ 的映射。

这里使用 Extended Interrupt 描述符，能够表达大于 15 的中断资源，也能声明触发方式、极性等。上述地址和 GSI 是 mini-vmm 的板级分配，不是 Virtio 规范规定的固定地址和 IRQ。

### 2.3 Kernel Command Line

Linux 还可以接受直接描述设备资源的启动参数（需启用 `CONFIG_VIRTIO_MMIO_CMDLINE_DEVICES`）：

```text
virtio_mmio.device=<size>@<baseaddr>:<irq>[:<id>]
```

例如：

```text
virtio_mmio.device=0x1000@0xfeb01000:6
```

驱动解析这些参数，注册名为 `virtio-mmio.N` 的 Platform Device。QEMU microvm 在关闭 ACPI、直接加载内核并启用 `auto-kernel-cmdline` 的条件下，可以为已经挂载功能设备的 MMIO Transport 自动附加这类参数。

可以用 `cat /proc/cmdline` 查看实际传入的设备描述。

有一个容易忽略的区别：这里的 `irq` 是 Linux 的 IRQ 编号，而不是任意 GSI。ACPI 的描述方式还负责建立中断资源映射；命令行方式依赖已经能够使用的 IRQ。因此不能简单把 ACPI 的 GSI 号码搬过来。

mini-vmm 使用传统 x86 IOAPIC 资源分配，给 ACPI 设备使用 20–23 脚，给命令行设备使用已有 ISA IRQ 5、6、10、11。在这个特定机器设计下，前者声明为电平触发，后者沿用 ISA IRQ 的边沿触发方式。这不是说所有机器的命令行设备都只能使用 ISA IRQ。

### 2.4 两次发现：先 Transport，后功能设备

Platform Device 的描述不会直接把一个节点认定为 virtio-net 或 virtio-blk。它只告诉 Guest：这里有一个 Virtio MMIO Transport。

virtio-mmio 驱动拿到 MMIO 资源后，映射寄存器，读取 MagicValue、Version 和 DeviceID。DeviceID 为 1 才对应 virtio-net，为 2 对应 virtio-blk，为 4 对应 virtio-rng。

QEMU 的某些 Machine 会预先准备多个 MMIO Transport 插槽，然后将功能设备挂载到其中。**没有挂载功能设备的空插槽返回 DeviceID = 0**，Linux 不注册相应的 Virtio Device。

从 Host 的设备模型来看，这是两层对象；在 Guest 的 Linux 设备模型中，也对应两层匹配。第一层负责发现 Transport，第二层才匹配功能驱动。这和 virtio-pci 的分层是一致的。

## 3. 固定寄存器窗口

### 3.1 同样的语义，不同的布局

Modern virtio-pci 使用 PCI Capability 描述 Common Config、Notify Config、ISR Config、Device Config 等区域的位置；这些区域可以位于同一个 BAR，也可以分散在不同 BAR 中。

MMIO Transport 则直接规定各控制寄存器相对于基址的偏移。例如，QueueNotify 位于基址 + 0x050，设备状态位于基址 + 0x070。

![PCI Capability 定位功能区域与 MMIO 固定偏移的区别](./assets/images/register-window.svg)

寄存器窗口的实际分配大小由机器设计决定，而非规范统一规定为一页。

mini-vmm 给每个设备分配 4 KiB，从 0xFEB00000 开始依次排布；QEMU microvm 的示例实现则使用 512 字节窗口。设备类型所需配置空间也需要在资源范围内。

以下是 Modern MMIO Transport 的核心控制寄存器（低、高地址组成 64 位字段的细节合并展示）：

| 偏移 | 寄存器 | 作用 |
| --- | --- | --- |
| 0x000 | MagicValue | 固定值 0x74726976（小端 virt） |
| 0x004 | Version | Transport 版本 |
| 0x008 / 0x00c | DeviceID / VendorID | 功能类型 / 厂商 |
| 0x010 / 0x014 | DeviceFeatures / DeviceFeaturesSel | 读取设备提供的 Feature |
| 0x020 / 0x024 | DriverFeatures / DriverFeaturesSel | 写入驱动接受的 Feature |
| 0x030 | QueueSel | 选择队列 |
| 0x034 / 0x038 | QueueNumMax / QueueNum | 最大容量 / 实际容量 |
| 0x044 | QueueReady | 启用或停止当前选中队列 |
| 0x050 | QueueNotify | 通知设备处理队列 |
| 0x060 / 0x064 | InterruptStatus / InterruptACK | 中断状态 / 中断应答 |
| 0x070 | Status | Virtio 设备状态 |
| 0x080 / 0x084 | QueueDesc | Descriptor Area 地址 |
| 0x090 / 0x094 | QueueDriver | Driver Area 地址 |
| 0x0a0 / 0x0a4 | QueueDevice | Device Area 地址 |
| 0x0ac – 0x0bc | SHMSel、SHMLen、SHMBase | 共享内存区域选择和描述 |
| 0x0c0 | QueueReset | 协商相应 Queue Reset 特性时使用；具体实现支持情况另查 |
| 0x0fc | ConfigGeneration | 设备配置一致性计数 |
| 0x100 起 | Device-specific configuration | 由具体功能设备规范定义 |

控制寄存器采用对齐的 32 位访问；64 位地址拆成低、高两个 32 位字段。

Device-specific Configuration 内的字段则依据设备规范使用相应宽度的访问。它的内部布局与 Transport 无关，例如 Virtio 网卡的 MAC 字段。

### 3.2 固定偏移还能扩展吗？

已经发布的寄存器偏移是一种二进制 ABI，不能为加入新字段而把后面的字段整体后移。但是固定布局并不意味着完全不可扩展。

规范可以利用之前未定义的地址。例如 QueueReset 被定义在 0x0c0，并通过 `VIRTIO_F_RING_RESET` 协商是否具备该能力，既有的 ConfigGeneration 仍然位于 0x0fc。

这个设计的主要取舍是：PCI Capability 提供更灵活的区域位置与长度描述；MMIO 直接按偏移访问，简单但需要在有限的控制窗口内规划新功能。

Feature 的选择器也使同一个数据寄存器可以访问多个 32 位 Feature 字，而不必为每一个新 Feature 字增加寄存器。

## 4. QueueSel：多个 Virtqueue 如何共用一组控制寄存器

假设一个 virtio-net 设备具有多个队列，如果每条队列都占用一套固定配置寄存器，窗口大小就会随着队列数量增长。

Virtio 使用寄存器窗口来解决这个问题：先通过 QueueSel 选择队列，再使用固定偏移的队列配置寄存器访问对应队列的内部状态。PCI Modern Common Config 也采用类似设计。

![固定的寄存器窗口如何选择多个独立队列状态](./assets/images/queue-window.svg)

配置一条 Modern Virtqueue 时，Guest Driver 大致执行：

1. 写 QueueSel，选中欲配置的队列。
2. 读取 QueueNumMax，确定可用容量；返回 0 表示此队列不可用。
3. 在 Guest Memory 中建立 Virtqueue。
4. 写 QueueNum 和三段区域的设备可访问地址。
5. 写 QueueReady = 1，启用队列。

对 Split Virtqueue，三段区域分别为 Descriptor Table、Avail Ring、Used Ring。地址在简单直接映射的虚拟机中通常是 GPA；若使用相应 DMA/IOMMU 地址转换机制，应理解为设备可访问的 DMA 地址，而不是一律等同于 GPA。

QueueSel 本身是设备级共享状态，所以选择与依赖它的访问需要在逻辑上串行化。单次 readl/writel 的原子性或 I/O 顺序并不能替代整个操作序列的互斥。

Linux virtio-mmio 的 `vm_find_vqs()` 与 `vm_del_vqs()` 分别逐个调用 `vm_setup_vq()` 与 `vm_del_vq()`。当前检查的实现没有专门的 QueueSel 锁，而依赖控制面调用在正常生命周期中的串行化；不能据此断言所有上层并发情形已经被穷举验证。数据面的 `vm_notify()` 和 `vm_interrupt()` 则不需要改变 QueueSel。

尤其重要的是 QueueNotify：它通过写入值直接选择要通知的队列，不依赖当前 QueueSel。否则每次 Kick 都需要共享选择器，会给多队列的热路径增加不必要的串行化。

**MMIO 窗口不承载正常网络数据或磁盘数据；它配置和通知位于共享 Guest Memory 中的 Virtqueue。**

## 5. 通知设备：一个 QueueNotify，多个 eventfd

所有 Virtqueue 都使用同一个 MMIO 通知地址，KVM 怎么知道应该唤醒哪个队列的后端？

答案是：区别不在地址，而在**写入的值**。

在普通 KVM 虚拟设备模型中，访问软件模拟的 MMIO 区域会产生相应的虚拟化陷出；KVM 可以把未处理的访问作为 KVM_EXIT_MMIO 交给 VMM。但队列通知是高频操作，没有必要让每次访问都回到 QEMU 用户态。

第 48 章介绍过 KVM_IOEVENTFD：VMM 可以先注册某个地址与 eventfd 的关联，当 Guest 写到对应的 MMIO 地址时由 KVM 直接 signal eventfd。

Modern virtio-pci 的通知地址由通知区域基址、每队列的 queue_notify_off 和 notify_off_multiplier 计算。

**virtio-mmio 则明确共享 QueueNotify 寄存器，因此可以用 datamatch 区分写入值**。

QEMU 可以预先注册：

| MMIO 地址      | datamatch | 对应 eventfd |
| -------------- | --------- | ------------ |
| `base + 0x050` | 0         | eventfd 0    |
| `base + 0x050` | 1         | eventfd 1    |
| `base + 0x050` | 2         | eventfd 2    |

如此一来，即便所有队列共用同一个寄存器，仍然能够分别走各自的 eventfd 快路径，无须经过 QEMU 用户态进行分发。

KVM 并不知道什么是 Virtqueue，只知道地址、访问宽度、数据匹配条件与 eventfd 的关联。后端看到 eventfd 信号后，会按 Virtio 机制检查相应队列。匹配成功时无需用 KVM_EXIT_MMIO 返回 VMM 用户态；这并不等于没有硬件级 VM Exit。

如果协商了 VIRTIO_F_NOTIFICATION_DATA，通知值还可能带有额外的队列进度信息，不能沿用仅精确匹配队列号的假设。

另一个差异是地址资源的生命周期：PCI BAR 的位置可能被重新编程，ioeventfd 的地址匹配需要随之维护；平台 MMIO 窗口通常固定，因而更容易管理。

## 6. 设备通知 Guest：一根 IRQ 线路

### 6.1 为什么不能只拉高 IRQ？

假设一块 virtio-net 网卡收到了数据，或者它的链路状态发生变化。这两种事件可能使用同一根设备中断线：

![设备内的多个事件如何汇聚到同一中断线路](./assets/images/interrupt-lines.svg)

IRQ 只能通知 CPU 有设备事件需要处理，不能凭线路编号区分它属于哪个 Virtqueue 或是否为配置变更。因此，Virtio MMIO 还提供 InterruptStatus：

| 位 | 含义 |
| --- | --- |
| bit 0 | Virtqueue 通知 |
| bit 1 | 设备配置变化 |

在典型电平触发实现中，只要有未应答的中断状态位，设备就保持中断线路有效。

这与支持 MSI-X 的 virtio-pci 不同。PCI 可以为不同队列及配置变更分配不同向量，令向量编号承担一部分来源识别功能；实际可以分配独立向量，也可以共享向量。MMIO 的设备级通知则需要驱动进一步检查状态。

### 6.2 既然知道是队列事件，怎么知道是哪个队列？

Linux 的 `vm_interrupt()` 在发现 bit 0 后会遍历这个设备的 Virtqueue，调用相应的 Virtqueue 中断检查逻辑。

对 Split Virtqueue，驱动判断是否有尚未消费的完成项的核心思路是：

```c
last_used_idx != used->idx
```

不是靠 IRQ 数量推断完成项，而是查看共享内存中的队列状态。对 Packed Virtqueue，则依据 descriptor 的 USED/AVAIL 标志及 wrap counter 判断进度。

![中断服务扫描队列时，新完成项可以被同一次服务发现](./assets/images/queue-scan.svg)

例如 VQ 0 的完成项引发了中断，而在 Guest 扫描到 VQ 2 之前，后者也发布了完成项。Guest 就有机会在同一次中断服务期间发现两条队列的工作。不要求每个完成项都对应一个中断。

但这里的“发现”不必然意味着所有数据都在硬中断上下文消费完毕：具体回调可能直接处理，也可能调度 NAPI 等后续工作。如果完成项在队列已被检查之后才发布，则需要由正常通知及重新启用回调后的检查机制处理。

### 6.3 InterruptStatus、InterruptACK 和 EOI 各管什么

三者经常被混淆：

| 操作 | 对象 | 语义 |
| --- | --- | --- |
| 读取 InterruptStatus | Virtio 设备 | 知道设备报告的事件类别 |
| 写入 InterruptACK | Virtio 设备 | 应答相应事件位，让设备更新中断状态 |
| EOI / 中断结束操作 | 中断控制器 | 完成本次中断服务的控制器侧状态处理 |

为什么要有两个设备寄存器？规范可以选择 Read-to-Clear，例如 PCI INTx 的 ISR；MMIO 则把读取状态和应答状态分开，读状态没有清除副作用，写 ACK 时通过掩码明确哪些位已应答。

![interrupt-ack-eoi](./assets/images/interrupt-ack-eoi.svg)

Linux virtio-mmio 驱动读取 InterruptStatus，原值写回 InterruptACK，随后按位调用配置变化与队列通知处理。这里的 ACK 是设备事件的应答，并不表示后续所有处理已经结束。

若 CPU 只执行 EOI，却没有应答设备中断源，那么电平触发设备可能仍保持线路有效，中断控制器可以再次投递该中断。

![设备事件状态、线路电平和控制器中断服务时序](./assets/images/interrupt-timing.svg)

电平与边沿触发的意义也在这里显现。电平模式下，若应答后仍有其他事件位处于待确认状态，设备可保持线路有效。边沿模式则需要保证新事件能够形成可被控制器观察到的边沿；不能仅照搬电平线路的保持逻辑。

### 6.4 为什么 QEMU 的 MMIO 中断不像 MSI-X 那样走 irqfd？

后端 signal eventfd 后，KVM 根据预先建立的路由向 Guest 注入中断。如果这是 MSI-X 等适合直接注入的路径，数据面可以避免 VMM 用户态中转。

但是 MMIO 还有一个设备状态：InterruptStatus。它保存在 VMM 模拟的设备对象中，而不是通常的 Guest RAM。通用 KVM IRQFD 只负责中断注入，不知道这个 Virtio 设备的中断状态如何维护。

所以当前 QEMU MMIO 的常规 guest notifier 设置路径采用 `with_irqfd = false`，事件由 QEMU notifier handler 处理，再建立设备状态和中断线路状态。

![ioeventfd 的通知快路径与 MMIO 中断回程的区别](./assets/images/notification-paths.svg)

这不是说 irqfd 不支持电平中断。KVM 也提供 level-triggered irqfd 和 resamplefd 机制。真正的区别在于，VMM 设备模型承担的状态更新是否被其他机制接管。

可以设想另一种设计：让内核侧的设备逻辑与 VMM 共享 InterruptStatus，从而在注入中断前更新它。但这属于额外的设备模型、接口和同步设计，不是现有通用 KVM_IRQFD 的职责。还需要协调 ACK、状态生命周期和线路有效性。

在当前常规用户态 MMIO 模拟路径中，一次被服务的中断通常涉及读取 InterruptStatus 和写入 InterruptACK 两次寄存器访问。它们可能产生用户态 MMIO exit。与 MSI-X + irqfd 的路径相比，额外的回程中转和队列扫描是 MMIO Transport 简单性的代价；不能据此直接推出所有负载下的性能差值。

## 7. Transport Version 和 Reset

MMIO 的 Version 寄存器描述 Transport 版本，不等于 Virtio 标准文档版本号。

| Version | 主要特征 |
| --- | --- |
| 1 | Legacy MMIO；通过 GuestPageSize、QueuePFN 等表达传统连续 ring 布局 |
| 2 | Modern MMIO；分别设置三段队列区域地址，同步设备 Reset |
| 3 | Modern MMIO 的进一步扩展，允许异步设备 Reset |

V2 与 V3 的复位都通过向 Status 写 0 发起。区别在于**什么时候可以认为设备 Reset 已完成**。

![同步与异步 Reset 的完成边界](./assets/images/reset-timing.svg)

Version 2 的接口语义要求重置在写操作返回前完成。Version 3 允许设备稍后完成重置，驱动必须轮询 Status，直到读回 0。

Linux 在 2026 年合入 Peter Hilber 提交的 `virtio-mmio: add support for transport version 3`（commit fa8833c085b6），在 Reset 路径里对 Version 3 增加等待。其语义可以简化成：

```c
writel(0, base + VIRTIO_MMIO_STATUS);

if (version >= 3) {
    while (vm_get_status(vdev))
        fsleep(1000);
}
```

V3 的变化不是更换寄存器布局，而是允许发出 Reset 请求与 Reset 完成发生在不同时间。该变化与 modern virtio-pci 的复位等待思路更接近。

设备完成 Reset、驱动已经停止队列访问、Guest 上此前已交付的中断回调已经执行完毕，也是不同的同步边界。Reset 的设备侧完成不应与 Guest 中在途 handler 的完成混为一谈。

mini-vmm 只实现 Version 2，避免再维护 legacy ring 布局；V3 是理解现代 Linux 驱动所需的补充，这里没有实现。

## 8. 回到自己的 mini-vmm

### 8.1 两个 Transport，一份功能代码

mini-vmm 的目标，是不把 virtio-net、virtio-blk、virtio-rng 的具体请求处理与 PCI 模型绑在一起。

功能设备通过 Transport 相关的操作实现控制与通知。接口如下：

| 操作 | PCI 实现 | MMIO 实现 |
| --- | --- | --- |
| notify_queue | MSI-X 或 INTx | 设置队列事件并更新线路 |
| notify_config | 配置向量或 INTx | 设置配置变化事件并更新线路 |
| dma_enabled | 考虑 PCI Bus Master 等状态 | 无 PCI Bus Master 开关，仍遵守设备访问权限和状态 |
| reset | 清理 PCI Transport 的内部状态 | 清理 MMIO Transport 的内部状态 |
| queue_irqfd | 在支持的场景取得直接中断路由 | MMIO 实现返回不支持 |

反方向，Transport 接收寄存器访问，再操作共同的 Feature、状态机、Queue 配置和通知接口。设备层不必知道某个寄存器来自 BAR 的哪片区域。

`virtio-blk-pci` 与 `virtio-blk-mmio` 共享功能代码，选择不同的设备绑定；`virtio-net`、`virtio-rng` 也采用这一模式。Vhost/vDPA 后端同样可以隐藏在共同的功能设备层后面，通知的中转机制则由 Transport 的能力决定。

### 8.2 窗口与资源分配属于虚拟主板

mini-vmm 每个 MMIO 窗口分配 4 KiB、最多挂载四个这类设备，ACPI 设备使用预留的 IOAPIC GSI 20–23，命令行设备使用既定的 ISA IRQ。这个上限来自该虚拟主板的资源规划，而不是 Virtio-Mmio 规范或所有 IOAPIC 平台的统一限制。

板级设备表应成为资源描述的统一来源：MMIO 窗口、IRQ、discovery 类型由挂载阶段确定，然后由相应的固件表生成器或内核命令行生成器呈现给 Guest。重新启动时，描述应与实际设备资源一致，避免设备枚举与 VMM 映射来自不一致的配置。

窗口分发需要区分控制寄存器访问和 Device Config 访问，并检查范围、对齐和宽度。未定义访问的处理方式属于该 VMM 的实现策略；不得将其当成规范规定的通用返回值。

停用单个队列（对已启用的队列写 QueueReady = 0，再读回确认）在 DRIVER_OK 之前有效：这时设备还没有碰过队列，手里没有请求，直接停下即可。Linux 驱动设置队列中途失败，收回已经设好的队列，走的就是这条路；读回来的不是 0，内核会告警。DRIVER_OK 之后写 0 会被忽略并记下诊断，因为设备可能还拿着这个队列的请求，停用要每种设备配合。规范没有这样区分，所以后一半是这个项目的功能缺口；驱动通常先复位整个设备再释放队列，不会遇到它。

### 8.3 在项目里亲自观察

mini-vmm 的命令行示例：

```sh
truncate -s 32M a.img
truncate -s 48M c.img

build/vmm --mode linux --mem 512M \
    --drive id=a,file=a.img --drive id=c,file=c.img \
    --device virtio-blk-mmio,drive=a \
    --device virtio-blk-mmio,drive=c,discovery=cmdline \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

在 Guest 里观察：

```sh
ls /sys/bus/platform/devices/ | grep -E 'LNRO|virtio-mmio'
ls -l /sys/bus/virtio/devices/
lsblk
grep -i virtio /proc/interrupts
cat /proc/cmdline
```

可以通过实际的 sysfs 路径判断这两块盘的父设备，也能查看命令行是否附加所需资源，以及 IRQ 类型是否与机器的描述一致。不要假定每次运行磁盘命名与输出格式一定相同。

还可以对照以下实验（使用项目自身支持的参数，且保持负载相同）：

| 实验 | 观察目标 |
| --- | --- |
| 同一功能设备分别使用 PCI 和 MMIO | 数据的正确性与设备模型的区别 |
| ACPI 与 cmdline 两种发现方式 | 设备路径、实际 IRQ、触发方式 |
| ioeventfd=on / off | QueueNotify 对应用户态 MMIO exit 是否减少 |
| PCI MSI-X 与 MMIO 共享 IRQ | 回程中断路径、设备寄存器访问次数与队列扫描 |
| 重新启动 Guest | 资源描述与设备枚举的一致性 |
| vhost-vDPA 后端磁盘 | 后端替换后功能语义是否仍然一致 |


## 9. 为什么还需要 virtio-mmio？

假设我们只是开发一个轻量 VMM，提供一张网卡和一块磁盘。如果采用 virtio-pci，就需要为 Guest 提供足以支持 PCI 访问、资源发现和中断路由的虚拟硬件体系。如果采用 virtio-mmio，只需要直接呈现 Virtio 的 MMIO 控制窗口以及相应的平台中断资源和设备描述。

| | Modern virtio-pci | Modern virtio-mmio |
| --- | --- | --- |
| 发现 | PCI 枚举 | DT、ACPI、cmdline 等平台描述 |
| 寄存器定位 | Capability + BAR | 固定寄存器偏移 |
| 队列配置 | Common Config 选择器 | QueueSel 选择器 |
| 队列通知 | Notify 区域 | 共享 QueueNotify |
| 中断 | MSI-X / INTx 等 | 通常设备级 IRQ |
| 热插拔基础设施 | PCI 支持相应机制 | 需要平台另行设计 |
| 数据面 | 共享 Virtqueue | 共享 Virtqueue |

MMIO 的主要优势是虚拟设备模型和发现结构简单，不是它天然有更高的 I/O 吞吐量。对于多队列、高并发的 I/O 场景，PCI 的独立向量和更灵活的中断分配可能更有价值。正确的性能判断还需要考虑协商特性、后端、负载、队列数量及中断合并。

**如果系统只需要 Virtio，就不必为了使用 Virtio 而实现整套 PCI 体系。**

这一章也检验了分层的意义：从 Guest 的用户态看，同一网卡或磁盘始终是同一类设备；从底层看，真正改变的是 Transport 的发现、寄存器位置及通知方式，而不是核心的 Virtio 数据传输模型。

## 参考资料

- [OASIS Virtio 1.3（第 4.1、4.2 节）](https://docs.oasis-open.org/virtio/virtio/v1.3/csd01/virtio-v1.3-csd01.html)：PCI 与 MMIO Transport 布局、队列初始化、通知和中断。该版本文档中的 MMIO 版本定义早于后续 Version 3 扩展。
- [Linux virtio_mmio.c](https://github.com/torvalds/linux/blob/master/drivers/virtio/virtio_mmio.c)：平台匹配、寄存器选择、通知与中断处理。
- [Linux virtio_mmio.h](https://github.com/torvalds/linux/blob/master/include/uapi/linux/virtio_mmio.h)：MMIO 寄存器偏移。
- [Linux virtio_config.h](https://github.com/torvalds/linux/blob/master/include/linux/virtio_config.h)：Transport 操作的抽象接口。
- [Linux：支持 MMIO Transport Version 3 的提交](https://kernel.googlesource.com/pub/scm/linux/kernel/git/torvalds/linux/+/fa8833c085b6ce066f424fd46871c7862c015ef9)
- [Linux KVM API](https://docs.kernel.org/virt/kvm/api.html)：KVM_IOEVENTFD、KVM_IRQFD 与 RESAMPLE。
- [QEMU ARM virt Machine](https://www.qemu.org/docs/master/system/arm/virt.html)
- [QEMU x86 microvm Machine](https://www.qemu.org/docs/master/system/i386/microvm.html)
- [QEMU virtio-mmio.c](https://github.com/qemu/qemu/blob/master/hw/virtio/virtio-mmio.c)：MMIO 通知与 guest notifier 的具体实现。
- ACPI 6.5 §6.4.3.6：Extended Interrupt Descriptor。
