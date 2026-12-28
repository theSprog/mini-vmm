# 从零入门虚拟化：vhost-vDPA

ioeventfd 和 irqfd 把 virtio 的通知路径从 VMM 中卸载出去；Guest RAM 放在共享内存里，独立的后端也能直接访问它。

这一章要回答的是：如果一个设备不仅能接收通知，而且能够自行理解 virtqueue，那么 VMM 是否还需要处理每一次 I/O？

## 1. 从 VMM 模拟设备到接入设备

先以 virtio-net 为例。最初的用户态实现由 VMM 的 I/O 线程解析 virtqueue，从 Guest RAM 取出网络包，再交给 TAP。即使使用了 ioeventfd 和 irqfd，免去了数据面通知引起的用户态 exit，VMM 仍然需要逐个消费 descriptor。

vhost-net 将这部分工作移入 Host 内核。真正执行 virtio 数据面协议的，变成了内核中的软件后端。

还能继续卸载吗？假设我们有一块智能网卡，它自己就能按 virtio 的环格式读取 descriptor、DMA 访问 Guest RAM、发送网络包并更新 used ring，那么 Host CPU 为什么还要代替它做这些工作？

![三种 virtio 数据面的执行位置](./assets/images/datapaths.svg)

这里所说的「硬件理解 virtqueue」，并不是说硬件认识 Linux 的 C 语言数据结构。以 split ring 为例，规范定义的 descriptor 是一个 16 字节的二进制协议布局：

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 8 字节 | addr |
| 8 | 4 字节 | len |
| 12 | 2 字节 | flags |
| 14 | 2 字节 | next |

硬件按规范读取这些字节即可。这与网卡理解以太网帧是相同的道理。

Linux 私有的 `struct vring_virtqueue` 可以随内核演进，硬件完全不需要认识它。反过来，改变线上协议布局就必须考虑设备兼容性。比如 packed ring 改变了队列格式，只有双方协商了 `VIRTIO_F_RING_PACKED` 才能使用；旧设备仍可使用 split ring。

因此，真正决定数据面执行位置的，是**谁理解并执行 virtio 协议**，而不是谁最终发送网络包或访问物理磁盘。

## 2. vDPA 是一种设备抽象，而不是某一块网卡

难点在于，不同硬件可能使用不同的控制接口。假设厂商 A 需要通过寄存器设置队列地址，而厂商 B 通过固件命令设置队列地址，Guest 不应该为此使用不同的 virtio 驱动。

vDPA（virtio data path acceleration）的思想是：

- 数据面遵循 virtio 规范。
- 底层设备的控制面可以有不同实现，由统一的接口抽象起来。

注意术语区别：**virtio 是设备协议；vDPA 是围绕这个协议建立的设备抽象架构；Linux vDPA 框架是其中的一种实现。**

Linux 通过 `struct vdpa_config_ops` 描述统一的设备控制接口，例如：

| 回调 | 含义 |
| --- | --- |
| `get_device_features` | 获取后端设备支持的 feature |
| `set_driver_features` | 下发协商后的 feature |
| `set_vq_num` | 设置队列长度 |
| `set_vq_address` | 设置队列地址 |
| `set_vq_ready` | 设置队列就绪状态 |
| `kick_vq` | 通知设备有新请求 |
| `set_status` | 更新设备状态 |

不同设备实现对应的 ops，上层便可以通过统一的接口控制它。

![Linux vDPA 设备的控制面拓扑](./assets/images/vdpa-architecture.svg)

### 2.1 三类后端

按照数据面的执行者，可以把常见的 vDPA 后端分为三类。这里是便于理解的架构分类，不是 Linux 定义的三个正式设备类型。

| 后端 | virtio 数据面执行者 | 用途 |
| --- | --- | --- |
| `vdpa_sim` | Host 内核线程 | 功能模拟与测试 |
| VDUSE | 独立用户态进程 | 自定义软件设备 |
| 硬件 vDPA | 物理设备 | 硬件卸载 |

`vdpa_sim_net` 是内核自带的模拟网卡，可将发送的报文回环接收；`vdpa_sim_blk` 则是内存盘。它们是具体的设备实现。

VDUSE（vDPA Device in Userspace）不同，它提供的是一个让用户态程序实现 vDPA 设备的框架。比如独立进程可以解析 virtio-blk 请求后，将其交给本地文件、物理 NVMe SSD 或分布式存储。真实 SSD 无需支持 virtio，因为 VDUSE 后端自己负责协议转换。

因此，软件设备使用了真实硬件完成 I/O，并不等于它就是硬件 vDPA。**判断的关键是 virtqueue 由谁解析。**

这里还要区分解耦与加速。VDUSE 即使和原来一样由软件解析 virtqueue，也可以使 VMM 不再需要实现该设备的数据面。vDPA 带来统一的接入能力；实际性能收益则取决于后端实现。

### 2.2 vhost-vdpa 与 virtio-vdpa

Linux vDPA 总线上的设备可以由不同上层驱动消费：

- `virtio_vdpa`：将 vDPA 设备呈现给 Host 内核的 virtio 驱动。
- `vhost_vdpa`：通过 `/dev/vhost-vdpa-N` 字符设备将控制接口提供给 VMM。

我们的目标是将设备交给 Guest 使用，因此采用后一种。同一个 vDPA 设备不能同时由这两个驱动绑定。

这也解释了为什么 vhost-vdpa 不像 vhost-net 那样自行解释每个请求。其 kick 处理最终调用底层的 `ops->kick_vq()`，而不是替底层设备解析 descriptor。

## 3. 从一次真实的内存访问开始

进入 vDPA 之后，最容易混淆的是 GPA、HVA、HPA 和 IOVA。不要一开始就把所有模式混在一起讨论。

先只考虑一个 Guest 没有虚拟 IOMMU、后端为物理设备的情况。

### 3.1 一个 buffer，四个地址

假设 Guest 驱动正在准备一个待发送的网络包。为便于讨论，它对应的地址如下（数值均为示例）：

| 地址 | 示例 | 属于谁的地址空间 |
| --- | --- | --- |
| GVA | 0x4000 | Guest CPU 的虚拟地址空间 |
| GPA | 0x8000 | Guest 物理地址空间 |
| HVA | 0x7f100000 | VMM 进程的虚拟地址空间 |
| HPA | 0x350000 | Host 物理地址空间 |

这些不同的地址，最终指向同一份 Guest RAM。

![同一个 buffer 在 CPU 和 VMM 中的地址](./assets/images/buffer-addresses.svg)

Guest CPU 通过 GVA 写入网络包。CPU 内存管理硬件先根据 Guest 页表得到 GPA，再通过 EPT（以 x86 为例）找到 HPA。

VMM 自己也映射了这段 Guest RAM，因此它可以通过 HVA 访问同一份物理内存。

注意，Guest CPU 在实际执行时并不需要经过 HVA。HVA 只是 VMM 自己访问内存、以及向内核描述 Guest RAM 的方式。

### 3.2 没有 Guest IOMMU：设备地址就是 GPA

Guest 驱动将 buffer 的 DMA 地址填入 descriptor。对于我们此处采用的直接 DMA 映射：

```text
desc.addr = 0x8000
```

设备读取这个地址，发起 DMA 访问。

但是物理网卡并不查询 Guest 页表，也不查询 EPT。它只知道要访问设备地址 0x8000。

因此需要 Host 侧的 IOMMU（或者设备自己的地址翻译设施），将设备使用的地址转换为 HPA：

```text
设备地址 0x8000 → Host 物理地址 0x350000
```

设备地址称为 IOVA（I/O Virtual Address）。在这里，我们让 IOVA 与 GPA 数值相同，但它们的含义仍不相同：

- GPA 属于 Guest CPU 的物理地址空间。
- IOVA 属于设备可见的地址空间。

### 3.3 有 Guest IOMMU：IOVA 不一定等于 GPA

现在只增加一个条件：Guest 拥有虚拟 IOMMU。

Guest OS 可以给设备配置 DMA 地址空间，例如要求：

```text
IOVA 0x9000 → GPA 0x8000
```

Guest 驱动通过 DMA API 获得 0x9000，因而将它写入 descriptor。虽然地址数值改变了，但 buffer 本身没有改变。

vIOMMU 是 Guest 可见的虚拟设备。它具有 Guest 所需的寄存器和映射状态，但不必是一块独立的物理 IOMMU。

采用影子 IOMMU 的实现时，VMM 感知 Guest IOMMU 的映射变化，根据 Guest RAM 的布局将 GPA 转换为 HVA，再由 Host 内核落实设备侧映射。

对于物理设备，最终映射可以是：

```text
IOVA 0x9000 → HPA 0x350000
```

注意，**建立映射的是 Host 软件，执行 DMA 地址翻译的是 IOMMU 硬件。** 并不是物理 IOMMU 自己去理解 Guest IOMMU 的配置或者搜索 GPA。

![有和没有 vIOMMU 时，设备如何访问同一份内存](./assets/images/guest-iommu.svg)

实际硬件还可能支持嵌套 IOMMU 翻译，即在运行时执行两阶段转换。这不属于本章 mini-vmm 的实现。我们的 VMM 不提供 Guest IOMMU，而是直接采用 IOVA = GPA 的地址布局。

## 4. IOVA → HVA：VMM 与后端之间的抽象边界

不论 Guest 是否拥有 vIOMMU，VMM 最终都可以将设备地址与自己管理的 RAM 联系起来。

| 场景 | VMM 如何获得映射 |
| --- | --- |
| 无 Guest IOMMU | IOVA = GPA，再根据 RAM 布局得到 HVA |
| 有 Guest IOMMU（影子映射） | IOVA → GPA，再根据 RAM 布局得到 HVA |

于是，我们需要一个能够表达如下语义的内核接口：

```text
map_device_memory(iova, hva, size, perm)
```

在 vhost-vdpa 中，它通过字符设备的 write() 实现。VMM 提交一条 IOTLB update：

```c
struct vhost_msg_v2 msg = {
    .type = VHOST_IOTLB_MSG_V2,
    .iotlb = {
        .type = VHOST_IOTLB_UPDATE,
        .iova = 0x9000,
        .uaddr = 0x7f100000,
        .size = 4096,
        .perm = VHOST_ACCESS_RW,
    },
};

write(vdpa_fd, &msg, sizeof(msg));
```

这里只展示消息形状；实际实现还要检查 write() 的返回值、设备允许的 IOVA 范围与映射重叠。

现在开始区分 PA 模式和 VA 模式。这与 Guest 是否具有 IOMMU 是两个独立维度。

### 4.1 PA 模式：提前转换成物理地址

PA 模式中的 PA 指 Host 物理地址。

内核的 `vhost_vdpa_pa_map()` 根据提交的 HVA 调用 `pin_user_pages()`，获得并固定对应的物理页，再建立 IOVA 到 HPA 的映射。

如果使用平台 IOMMU，内核会调用 IOMMU 子系统的映射接口（例如 `iommu_map()`）；设备也可能通过自己的 `dma_map` / `set_map` 回调实现地址映射。

硬件真正处理请求时，只需要：

```text
IOVA → HPA
```

不会在每次 DMA 时经过 HVA 或 VMM。长期 pin 的页需要维持映射稳定性，并受到相应锁页资源限制。

### 4.2 VA 模式：保留虚拟地址

以软件后端 `vdpa_sim` 为例，它可以由 CPU 执行数据面操作。没有必要为所有访问提前固定物理页。

内核的 `vhost_vdpa_va_map()` 可以在软件 IOTLB 中保存 IOVA 到 HVA 的关系，以及映射背后的共享文件信息。

```text
IOVA → HVA → HPA
```

第一步是软件 IOTLB 的查询；第二步由 CPU MMU 完成。

HVA 属于 VMM 进程，不能被随意当成所有进程都能访问的地址。`vdpa_sim` 在 VA 模式下可以通过 `kthread_use_mm()` 临时借用 VMM 的 mm，再使用用户内存访问接口处理 virtqueue。

如果后端是独立的 VDUSE 进程，它可以重新映射共享内存，在自己的地址空间中使用另一个 VA；并不要求两个进程的 VA 数值一样。

![VMM 映射接口与 PA、VA 两种后端模式](./assets/images/map-modes.svg)

这里的 IOTLB 是设备地址映射的表示或查询结构，不应狭义地理解为只能保存 IOVA → HVA。PA 模式的软件记录表也可以保存 IOVA → HPA，并配合实际设备的映射状态。

总结一下：

| | PA 模式 | VA 模式 |
| --- | --- | --- |
| VMM 提交 | IOVA → HVA | IOVA → HVA |
| 后端映射 | IOVA → HPA | IOVA → VA |
| 典型访存者 | DMA 设备 | CPU 上的软件 |
| 是否提前长期 pin 页 | 是 | 通常不需要 |

**VMM 不必关心映射最终如何实现。IOVA → HVA 就是它与 vhost-vdpa 之间的抽象边界。**

### 4.3 为什么 VA 模式要求共享文件映射？

这与第 49 章的 memfd 知识直接相关。

设想 VMM 与独立 VDUSE 后端是两个进程。VMM 的 HVA 对另一个进程没有直接意义，但如果两者共享同一个内存文件对象和对应偏移，它们就可以分别建立虚拟内存映射，访问同一份内存。

![VMM 与第三方 VDUSE 后端共享 Guest RAM](./assets/images/shared-memory.svg)

Linux 的通用 vhost-vdpa VA 映射路径根据 HVA 找到 VMA，再提取：

- `vma->vm_file`：底层文件对象。
- `vma->vm_pgoff`：映射开始的文件页偏移。
- HVA 相对 VMA 起始地址的偏移。

相关实现只接受满足条件的共享文件映射（例如包含 `VM_SHARED`、具备 `vm_file`，并排除特殊 VMA）。

虽然 `vdpa_sim` 可以借用 VMM 的 mm，它仍然经过这个通用 VA 映射路径。限制来自通用框架，而不是说内核线程本质上不能访问匿名私有内存。

因此，mini-vmm 为避免不同后端之间的差异，统一要求 vDPA 使用 `--mem-backend memfd`。这是一项实现策略，不意味着所有 PA 模式 vDPA 后端都必须使用 memfd，也不意味着 memfd 是唯一可用的共享文件映射。

### 4.4 映射生命周期与复位

mini-vmm 的 Guest 内存布局（哪些 GPA 对应哪些 HVA）在后端打开之后不再变化，因此可在打开后端时按照内存 slot 注册映射：

```text
内存 slot: GPA base, HVA base, size
IOTLB:     IOVA=GPA base, uaddr=HVA base, size
```

如果后端支持 `VHOST_BACKEND_F_IOTLB_BATCH`，可用 BATCH_BEGIN / BATCH_END 包裹多个更新，减少后端重复更新映射的开销。

但 Guest 重启会复位 virtio 设备。此时队列状态必然需要重新初始化，而地址映射是否仍然有效取决于后端的复位语义。

Linux 提供了后端 feature `VHOST_BACKEND_F_IOTLB_PERSIST`。协商它后，常规设备复位不会要求底层清除映射（不传递 `VDPA_RESET_F_CLEAN_MAP`）。

对于某些 `vdpa_sim` 实现，未协商时清理映射的复位会将其设备侧映射恢复为默认恒等布局，而 vhost-vdpa 的上层映射记录不一定同步丢弃。直接重发相同范围的 UPDATE 可能因重叠而失败。因此不能假设 reset 后简单重放即可恢复。

mini-vmm 的选择是：后端提供 IOTLB_PERSIST 时一定要求它，复位只重建当前设备的队列状态，保留相同的 Guest RAM 映射；后端不提供时（例如 VDUSE），复位之后映射还在不在没有保证，所以每次 DRIVER_OK 之前先撤销再重新下发全部映射。先撤销是因为 vhost-vdpa 自己的记录一定还在，重叠的 UPDATE 会被拒绝。销毁设备、释放内存之前也要完成必要的停止和 unmap。

有一种内存会在运行中增减：可热插拔的区域，它的地址范围是固定的，但是其中的块随时可能插上或拔出。这部分不能一次映射完，因为映射会钉住页，没有插上的块也会占用内存。做法是每插上一块发一条 UPDATE，每拔出一块先发 INVALIDATE，再把页还给 Host。每块必须单独成为一条映射：内核撤销一段范围时，会把与它重叠的映射整条删掉，不会切开。

这实际上区分了两种生命周期：**内存资源的生命周期**与**设备运行状态的生命周期**。

## 5. VMM 仍然负责什么？

到这里，Guest RAM 已经可以被底层后端访问。但 Guest 依然看到 virtio-pci 设备，它需要进行 feature 协商、配置队列、访问 PCI BAR 和 MSI-X Table。

VMM 仍然实现 virtio-pci transport，并负责将设备控制操作转发给 vhost-vdpa。

### 5.1 两种 feature 协商

Guest 与虚拟设备之间存在 virtio feature 协商；VMM 与 vhost 后端之间还存在后端 feature 协商：

| 协商对象 | 例子 | 用途 |
| --- | --- | --- |
| Guest ↔ virtio 设备 | `VIRTIO_F_VERSION_1`、`VIRTIO_F_RING_PACKED` | Guest 与设备共同理解的协议 |
| VMM ↔ vhost 后端 | `VHOST_BACKEND_F_IOTLB_PERSIST`、`VHOST_BACKEND_F_IOTLB_BATCH` | VMM 与后端间的资源管理能力 |

以前 VMM 自己解析 virtqueue，可以声明自己实现的 ring feature。现在 ring 由设备处理，VMM 不能擅自提供后端不支持的 ring feature。

同时，底层设备支持某个 feature 并不一定意味着可以直接向 Guest 暴露。如果该 feature 涉及 PCI transport 行为（例如通知寄存器的数据格式、队列 reset 寄存器等），VMM 也必须实现相应语义。

mini-vmm 将 `VERSION_1`、`INDIRECT_DESC`、`EVENT_IDX`、`IN_ORDER`、`ORDER_PLATFORM` 等作为其实现允许的 ring / transport feature 候选，只在底层支持时转发。这个清单不是所有 VMM 的通用规则，更不是允许忽略 `ORDER_PLATFORM` 等特性对整个平台语义的要求。

`ACCESS_PLATFORM` 还需要区分 Guest 侧和后端侧的语义：mini-vmm 不向 Guest 提供虚拟 IOMMU，但 vDPA 后端仍可能需要通过 IOTLB 访问 Guest RAM。实现中可以在确认后端支持及语义匹配后，与后端协商相应能力，而不必把 Guest 不具备的平台能力暴露给 Guest。不能因此推断任意 virtio 设备都允许不受约束地修改协商结果。

### 5.2 配置队列与 DRIVER_OK

Guest 驱动按照 virtio 初始化状态机配置设备，先协商 feature，再设置队列。

在 mini-vmm 中，Guest 写队列长度、三段 ring 地址以及 enable 时，VMM 首先保存这些信息。在 Guest 设置 DRIVER_OK 时，VMM 将已启用队列依次下发：

| ioctl | 作用 |
| --- | --- |
| `VHOST_SET_VRING_NUM` | 设置队列长度 |
| `VHOST_SET_VRING_BASE` | 设置初始消费位置（新复位的 split ring 通常为 0） |
| `VHOST_SET_VRING_ADDR` | 设置 descriptor / avail / used 的设备地址 |
| `VHOST_SET_VRING_KICK` | 设置请求通知 eventfd |
| `VHOST_SET_VRING_CALL` | 设置完成通知 eventfd |
| `VHOST_VDPA_SET_VRING_ENABLE` | 启用队列 |

其中 VHOST_SET_VRING_ADDR 对 vhost-vdpa 使用的是设备可见的地址；设备再通过前面建立的映射找到对应的 Guest RAM。

全部队列配置完成后，才通过 `VHOST_VDPA_SET_STATUS` 设置完整的 DRIVER_OK 状态，并检查后端是否接受。VHOST 状态只能增加位或者整体清零，不能随意撤销某一个状态位。

之所以采用这个顺序，是因为并非所有后端都支持在 DRIVER_OK 之后启用队列。只有协商了 `VHOST_BACKEND_F_ENABLE_AFTER_DRIVER_OK`，才能依赖这种能力。

对失败的初始化不能假装启动成功；VMM 需要保留相应错误状态，并采用明确的设备复位或恢复路径。

## 6. Host setup：/dev/vhost-vdpa-N 是怎么出现的？

为什么有些 Host 上连 /dev/vhost-vdpa-0 都不存在？因为加载驱动并不等于创建了设备实例。首先需要一个具体的 vDPA 设备，并由 vhost_vdpa 驱动绑定它。

### 6.1 配置 Host 内核、加载模块

检查 Host 的内核配置（不是 Guest 的内核配置）：

```sh
grep -E '^(CONFIG_VDPA|CONFIG_VDPA_SIM|CONFIG_VDPA_SIM_NET|CONFIG_VDPA_SIM_BLOCK|CONFIG_VHOST_VDPA|CONFIG_VIRTIO_VDPA)=' "/boot/config-$(uname -r)"
```

如果发行版没有这个文件，可检查 /proc/config.gz（需要内核启用相应配置导出）。区分内建 y、模块 m 和未启用；未启用时，需要安装具备相应支持的内核或重新编译。

| 内核配置 | 用途 |
| --- | --- |
| CONFIG_VDPA | vDPA 核心、总线和管理框架 |
| CONFIG_VDPA_SIM | 内核设备模拟器核心 |
| CONFIG_VDPA_SIM_NET | 模拟网络设备 |
| CONFIG_VDPA_SIM_BLOCK | 模拟块设备 |
| CONFIG_VHOST_VDPA | 将 vDPA 设备提供给用户态 VMM |
| CONFIG_VIRTIO_VDPA | 供 Host virtio 驱动使用的上层驱动（我们的 VMM 不需要它） |

部分内核版本的模拟器选项依赖 RUNTIME_TESTING_MENU 等 Kconfig 条件。若找不到选项，先查对应版本的 drivers/vdpa/Kconfig。

若编译成模块，可执行：

```sh
sudo modprobe vhost_vdpa
sudo modprobe vdpa_sim_net
sudo modprobe vdpa_sim_blk
```

modprobe 会处理依赖，内建驱动无需再加载。这些是 Host vDPA 组件，而不是 Guest 的 virtio-net/blk 驱动。

### 6.2 管理设备与具体设备实例

安装带有 vdpa 工具的 iproute2，然后查询：

```sh
vdpa mgmtdev show
```

典型输出（具体名称以本机查询结果为准）：

```text
vdpasim_net:
  supported_classes net

vdpasim_blk:
  supported_classes block
```

这里的 vdpasim_net 和 vdpasim_blk 是 management device，即能够创建具体设备的管理入口，类似设备工厂。此时还没有 Guest 要使用的网卡和磁盘实例。

通过对应管理设备创建：

```sh
sudo vdpa dev add name vdpa-net0 mgmtdev vdpasim_net
sudo vdpa dev add name vdpa-blk0 mgmtdev vdpasim_blk
vdpa dev show
vdpa dev config show vdpa-net0
vdpa dev config show vdpa-blk0
```

vdpa 命令通过 Generic Netlink 向内核发送管理请求；模拟器的 management device 根据请求分配并注册实际的 vDPA 设备。

vdpa_sim_net 创建的是发送报文可回环接收的模拟网卡；vdpa_sim_blk 是在内存中完成 I/O 的模拟磁盘。两个实例都不是 Host 上已经存在的物理 PCI 设备。

### 6.3 绑定 vhost_vdpa 驱动

当 vDPA 设备注册到总线后，Linux 设备模型会尝试将它绑定到匹配的上层驱动。如果 vhost_vdpa 已经加载且没有其它驱动先绑定，设备可能已经自动绑定到它。

先检查实际绑定结果：

```sh
readlink /sys/bus/vdpa/devices/vdpa-net0/driver
readlink /sys/bus/vdpa/devices/vdpa-blk0/driver
```

如果绑定到 virtio_vdpa，设备会由 Host virtio 驱动使用，而不是生成供 VMM 使用的 vhost-vdpa 字符设备。需要在设备未被使用的前提下改绑到 vhost_vdpa。

现代内核的 vDPA bus 提供 driver_override 属性。如果安装了 driverctl，可以为自己刚创建的实验设备显式选择驱动：

```sh
sudo driverctl -b vdpa set-override vdpa-net0 vhost_vdpa
sudo driverctl -b vdpa set-override vdpa-blk0 vhost_vdpa
```

若没有 driverctl，也可逐步操作 sysfs。以新创建且未被使用的 vdpa-net0 为例：

```sh
D=/sys/bus/vdpa/devices/vdpa-net0
echo vhost_vdpa | sudo tee "$D/driver_override"
```

设置 override 决定允许匹配的 driver，但不会自动解除已经存在的绑定。仅在前面查询明确显示设备绑定到 virtio_vdpa 时，才执行：

```sh
echo vdpa-net0 | sudo tee /sys/bus/vdpa/drivers/virtio_vdpa/unbind
```

若设备现在未绑定任何驱动，手动绑定：

```sh
echo vdpa-net0 | sudo tee /sys/bus/vdpa/drivers/vhost_vdpa/bind
readlink "$D/driver"
```

vdpa-blk0 同理，替换设备名称即可。如果已经正确绑定，无需重复 unbind/bind。较早内核可能没有 driver_override 属性，应参考对应版本的总线行为。

自动化 setup 脚本也可能在创建实例前临时关闭 vDPA 总线的 drivers_autoprobe，再进行显式绑定。这个设置影响整条总线；若确有需要，必须保存并恢复原有值，避免影响其它设备。

### 6.4 字符设备是 probe 的结果

绑定 vhost_vdpa 后，内核的 vhost_vdpa_probe() 分配 minor number，将字符设备命名为 vhost-vdpa-N，再通过 cdev_device_add() 注册。通常由 devtmpfs/udev 在 /dev 下呈现相应节点。

![从 Host 模块、管理设备到 net/blk 实例及字符设备](./assets/images/setup-topology.svg)

设备实例名称、管理设备名称以及字符设备编号是三个不同的概念。vdpa-net0 不一定对应 vhost-vdpa-0，minor number 也可能在删除重建后变化。

通过 sysfs 查找具体实例下的节点，不要写死编号：

```sh
ls -d /sys/bus/vdpa/devices/vdpa-net0/vhost-vdpa-*
ls -d /sys/bus/vdpa/devices/vdpa-blk0/vhost-vdpa-*
ls -l /dev/vhost-vdpa-*
```

如果 sysfs 下已有对应字符设备但 /dev 还未出现，检查 devtmpfs 或 udev 的实际状态。若节点存在但 VMM 无法打开，检查节点权限、所属组等；仓库中的 setup 脚本可能还包含 udev 权限规则，那并不是 vDPA 核心协议的一部分。

不再需要这些实验实例时，先关闭使用它们的 VMM，再删除：

```sh
sudo vdpa dev del vdpa-net0
sudo vdpa dev del vdpa-blk0
```

**管理设备用于创建设备实例；具体设备实例只有绑定到 vhost_vdpa 后，才会产生供 VMM 打开的字符设备。** 这就是 setup 脚本所承担的工作。

## 7. 用户态 API：VMM 如何真正接入 vDPA 设备

前面讨论了各种抽象，现在从 VMM 的视角把 Linux 用户态接口走一遍。

注意，同样叫 vDPA，实际上有两套不同的用户态入口：**设备管理**和**设备控制**。

### 7.1 先有设备，再打开设备

设备管理员通常使用 iproute2 的 `vdpa` 命令。这套命令通过 vDPA Generic Netlink 接口管理设备：

| 命令 | 作用 |
| --- | --- |
| `vdpa mgmtdev show` | 查询能够创建 vDPA 设备的管理设备 |
| `vdpa dev add` | 创建一个 vDPA 设备实例 |
| `vdpa dev show` | 查询已经创建的设备 |
| `vdpa dev config show` | 查看设备配置 |
| `vdpa dev del` | 删除设备实例 |

设备实例的创建和驱动绑定属于管理接口。这里仅从用户态 API 的角度区分管理接口与控制接口。

当设备绑定到 `vhost_vdpa` 后，内核创建对应的字符设备。VMM 不需要自己实现 vDPA Generic Netlink，也不必负责创建底层设备，只需要打开管理员已准备好的节点：

```c
int fd = open("/dev/vhost-vdpa-0", O_RDWR | O_CLOEXEC);
```

这个 fd 代表 VMM 与特定后端设备之间的控制连接，后续 ioctl 和 write 都针对它。

### 7.2 打开后端：确认身份、能力与所有者

在真正启动 Guest 之前，VMM 需要建立控制关系，确认后端是不是它期望的设备，并检查双方能够使用哪些接口能力。

| ioctl | 参数 / 结果 | 作用 |
| --- | --- | --- |
| `VHOST_SET_OWNER` | 无额外参数 | 建立 vhost 所有者关系，关联调用者的地址空间等上下文 |
| `VHOST_VDPA_GET_DEVICE_ID` | u32 | 查询 virtio device ID，例如网络或块设备 |
| `VHOST_VDPA_GET_VRING_NUM` | u16 | 查询队列支持的最大长度 |
| `VHOST_VDPA_GET_IOVA_RANGE` | vhost_vdpa_iova_range | 查询后端允许的 IOVA 范围 |
| `VHOST_GET_BACKEND_FEATURES` | u64 | 查询 vhost 后端 API 能力 |
| `VHOST_SET_BACKEND_FEATURES` | u64 | 协商要使用的后端能力 |
| `VHOST_GET_FEATURES` | u64 | 查询底层 virtio 设备的 feature |

例如 mini-vmm 可以确认设备是 virtio-net 还是 virtio-blk、检查队列大小与 IOVA 范围，并决定是否启用 IOTLB_PERSIST、IOTLB_BATCH。

```c
uint32_t device_id;
uint64_t backend_supported;
uint64_t backend_enabled;
uint64_t device_features;

ioctl(fd, VHOST_SET_OWNER);
ioctl(fd, VHOST_VDPA_GET_DEVICE_ID, &device_id);
ioctl(fd, VHOST_GET_BACKEND_FEATURES, &backend_supported);

/* 从支持的能力中选择本 VMM 需要的能力；
 * 强制要求的能力不存在时应拒绝接入。 */
backend_enabled = select_backend_features(backend_supported);
ioctl(fd, VHOST_SET_BACKEND_FEATURES, &backend_enabled);

ioctl(fd, VHOST_GET_FEATURES, &device_features);
```

这是调用形状示例，省略了所有错误处理；`select_backend_features()` 是 VMM 自己的策略函数，而不是 Linux API。后端 feature 常量是位编号，构造 u64 feature mask 时需要按位移位，而不是把编号直接做 OR。

`VHOST_SET_FEATURES` 则是在 Guest 完成 virtio feature 协商时使用，不应与 `VHOST_SET_BACKEND_FEATURES` 混为一谈。

### 7.3 让设备访问 Guest RAM

VMM 负责注册之前讨论的 IOVA → HVA：

```text
write(fd, VHOST_IOTLB_UPDATE)
write(fd, VHOST_IOTLB_INVALIDATE)
```

这里的第二个参数只是语义上的消息名；真实代码要写入包含类型、范围、权限与用户地址等字段的 `struct vhost_msg_v2`。

- UPDATE：让后端建立相应的设备地址映射。
- INVALIDATE：撤销指定 IOVA 范围的映射。
- BATCH_BEGIN / BATCH_END：在协商了对应后端能力时，将若干映射变更组合在一起。

注意这里以 IOVA 描述范围，不要把 KVM memory slot 接口当成 DMA 映射接口。KVM memory slot 描述 GPA 与用户态 Guest RAM 的关系；vhost-vdpa 的 UPDATE 则描述设备 IOVA 与 Guest RAM 的关系，两者服务的访问者不同。

### 7.4 用 eventfd 将 vhost-vdpa 与 KVM 接在一起

配置 virtqueue 时，每个队列需要 ring 地址、长度、消费位置，也需要通知机制。

`VHOST_SET_VRING_KICK` 与 `VHOST_SET_VRING_CALL` 都使用 `struct vhost_vring_file`，其 index 指定队列，fd 指定关联的 eventfd：

```c
/* kickfd 和 callfd 由 VMM 提前创建并保有。 */
struct vhost_vring_file kick = {
    .index = queue_index,
    .fd = kickfd,
};
struct vhost_vring_file call = {
    .index = queue_index,
    .fd = callfd,
};

ioctl(fd, VHOST_SET_VRING_KICK, &kick);
ioctl(fd, VHOST_SET_VRING_CALL, &call);
```

VMM 另外在 KVM VM fd 上注册 KVM_IOEVENTFD 与 KVM_IRQFD。典型快速路径中，KVM 和 vhost-vdpa 各自持有同一个 eventfd 对象的引用：

| fd | KVM 的角色 | vhost-vdpa 的角色 |
| --- | --- | --- |
| kickfd | Guest 写 notify 时触发 eventfd | 接收该事件并通知设备 |
| callfd | 接收事件并注入 Guest 中断 | 在设备完成后触发 eventfd |

因此，vhost 的 ioctl 不是 KVM 的 ioctl；它们针对不同的 fd。VMM 通过 eventfd 将两个子系统连接起来。

队列参数的 ioctl 使用的结构也各有区别：

| ioctl | 参数 |
| --- | --- |
| VHOST_SET_VRING_NUM | vhost_vring_state（index、num） |
| VHOST_SET_VRING_BASE | vhost_vring_state（index、初始位置） |
| VHOST_SET_VRING_ADDR | vhost_vring_addr（队列编号、三段 ring 地址等） |
| VHOST_SET_VRING_KICK / CALL | vhost_vring_file（index、fd） |
| VHOST_VDPA_SET_VRING_ENABLE | vhost_vring_state（index、使能值） |
| VHOST_VDPA_SET_CONFIG_CALL | int（专用 config eventfd） |

虽然 `vhost_vring_addr` 中的部分字段名称包含 user_addr，但 vhost-vdpa 的队列地址在本章语境下是后端可访问的 IOVA，不要把这几个字段机械地解释成 VMM 的 HVA。

### 7.5 一次接入的整体顺序

![VMM 使用的三个用户态接口及其职责](./assets/images/userspace-api.svg)

在 mini-vmm 的设计里，可以将一次接入分为以下几个阶段：

1. 打开字符设备、建立 owner、检查类型、查询及协商后端能力。
2. 注册 Guest RAM 的 IOTLB 映射，准备通知 eventfd。
3. Guest 访问 virtio-pci 寄存器时，VMM 转发设备 feature、设备配置及 status；确认 FEATURES_OK。
4. Guest 设置 DRIVER_OK 时，将队列大小、初始位置、地址及通知 eventfd 完整配置到后端，启用队列，再设置 DRIVER_OK。
5. 运行期间仅在控制状态变化时介入，例如切换 call 路径、同步配置变化。
6. 正常复位时重新配置队列及状态；根据协商保留或清理地址映射。最终停止设备时，撤销不再需要的映射、通知关联并释放 fd 和内存资源。

这是本章的实现顺序，不是声称所有 vDPA 设备都必须严格使用完全相同的初始化细节。真实程序必须检查每次调用的返回值、设备生命周期限制以及协商结果，并有相应的回滚或停止路径。

整个用户态接口的核心，是让 VMM 通过少量控制调用完成接入。配置完成之后，不再需要为每个 virtio 请求调用一遍这些 API。

## 8. Kick 和 Call：将每次请求的通知交给内核

第 48 章已经分别讨论了 ioeventfd 和 irqfd。vDPA 只需让它们与后端连接起来。

### 8.1 Kick

Guest 发布 avail ring 后写 notify 寄存器。KVM 通过 ioeventfd 触发 eventfd，vhost-vdpa 监听该事件并通知底层设备的 `kick_vq`。

这样，无需 VMM 的 I/O 线程读取通知、解析 ring。

mini-vmm 的 offloaded 队列不再将 kick fd 登记给原用户态后端的 epoll；否则多个消费方会让通知语义复杂化，某些 vhost 不消费 eventfd 计数的实现下，还可能造成 epoll 持续报告可读。

### 8.2 Call

设备完成请求、写入 used ring 后，通过配置的完成回调触发 call eventfd。vhost-vdpa 的普通完成回调经 `eventfd_signal()` 通知该 eventfd；如果设备和平台支持，还可能采用 IRQ bypass 等更直接的机制。

VMM 将同一个 eventfd 对象分别注册到 vhost-vdpa 和 KVM irqfd，KVM 就可以按配置好的路由注入 MSI。

![Kick、Call 和共享内存构成的正常数据面](./assets/images/kick-call.svg)

因此，正常状态下的请求通知和完成通知都可以避开 VMM 数据面。但这不等于所有硬件、所有中断配置、所有操作都一定走相同的快速路径。

## 9. MSI-X 屏蔽：快路径不总能维持

第 48 章已经遇到过这个问题：VMM 模拟 MSI-X Table 和 PBA，而 KVM irqfd 不会自动知道 VMM 中记录的 MSI-X 向量屏蔽状态。

当 Guest 屏蔽向量时，设备产生的中断应体现为 pending 状态；解除屏蔽时才按照 MSI-X 语义发送。除此之外，Guest 还可能修改队列的向量、设置 NO_VECTOR，或者关闭 MSI-X 回到 INTx。

因此，mini-vmm 为每个 virtqueue 准备两种完成通知路径：

- **快路径**：call eventfd 直接关联 KVM irqfd（当前 MSI-X 路由有效且允许注入）。
- **中转路径**：call eventfd 由 VMM 监听，VMM 根据当前 virtio-pci 状态处理 PBA、ISR、INTx 或 NO_VECTOR 等语义。

![MSI-X 状态变化时选择不同的 Call 路径](./assets/images/call-paths.svg)

以前 VMM 自己执行 virtio 后端，直接选择通知路径即可；现在通知由独立的 vDPA 设备发起，因此 VMM 还需要通过 `VHOST_SET_VRING_CALL` 告诉后端当前应使用哪个 eventfd。

这一设计是对控制面和数据面分离的补充：快路径不能满足完整的设备语义时，回退给 VMM。

### 9.1 运行时切换不是只改一个 fd

这里必须主动提出我们在 patch review 中使用过的问题：旧配置下已产生、但还未完成的事件怎么办？

例如向量从 unmasked 切换为 masked：

- 后端是否还有使用旧 call 的在途回调？
- 旧 irqfd 是否已经发出中断，或者有待执行的注入工作？
- 关联旧向量的 pending 事件如何保留，而不被错记到新向量？
- 切换 call 的 ioctl 失败时，当前路由与后端的状态是否仍一致？
- reset 时是否会误把上一次运行的通知重新注入？

eventfd 能够保存尚未消费的计数，并不等价于完整的中断切换正确性证明。尤其不能假设所有 irqfd 注销时刻的事件都会以同样方式保留。

应结合后端切换回调的同步保证、KVM 注销时的在途注入处理、MSI-X pending 状态与错误路径一起验证。

### 9.2 复位会失去队列通知配置

`vdpa_sim` 的队列复位会清理队列地址、ready 状态和完成回调。因此，复位后即使 VMM 选择的 eventfd 仍然与复位前相同，也必须重新配置后端的 call，不能仅凭 fd 数值不变就跳过下发。

mini-vmm 在重新配置队列时将缓存的 call 状态标记为未知，再重新注册。这与 IOTLB_PERSIST 不矛盾：保留内存映射，不代表保留队列的运行状态。

在确认停止旧通知源并处理必要的在途事件后，也需要清除不应进入下一次设备初始化的旧通知状态。

## 10. 配置空间及配置变化

既然底层 vDPA 设备拥有实际配置，VMM 不应该独立维护一套可能失真的设备配置副本。

例如设备的 MAC、MTU、磁盘容量等，由 `VHOST_VDPA_GET_CONFIG` / `VHOST_VDPA_SET_CONFIG` 转发读写。设备配置空间的长度应以实际设备为准，mini-vmm 在读虚拟窗口未实现部分时按其 transport 策略处理。

设备也可能主动改变配置，例如物理链路状态变化。为此，vhost-vdpa 还提供 `VHOST_VDPA_SET_CONFIG_CALL`，注册专用的 configuration eventfd。

| 通知 | 含义 | mini-vmm 的处理 |
| --- | --- | --- |
| Queue call | 队列请求已完成 | 优先 irqfd，必要时中转给 VMM |
| Config call | 设备配置发生变化 | VMM 处理配置 generation、状态和配置中断 |

configuration 通知保留在 VMM 中是合理的，因为它需要使 Guest 看到的 transport 状态与底层设备保持一致；如果发生 DEVICE_NEEDS_RESET，也要将对应状态呈现给 Guest。

## 11. 到底卸载了什么？如何验证？

对照第 48 章：使用 ioeventfd 和 irqfd 之后，原本的用户态 virtio-blk 也能避开每次队列通知的用户态 exit。因此，只统计 MMIO 写 exit，往往不能区分用户态后端和 vDPA。

| 功能 | 用户态 virtio | vhost-vDPA |
| --- | --- | --- |
| PCI transport 和控制状态 | VMM | VMM |
| Guest RAM 映射 | VMM | VMM 注册，后端使用 |
| Virtqueue 解析 | VMM | vDPA 设备 |
| 数据 I/O 处理 | VMM | vDPA 后端 |
| 常规请求通知与完成注入 | ioeventfd / irqfd | vhost-vdpa 与 KVM 协作 |
| 特殊中断、配置变更 | VMM | VMM |

因此，重点不是「有无 VM exit」，而是「谁承担了每个请求的数据面成本」。

### 11.1 对照实验

采用同一个 Guest 和相同 I/O 形式，例如 4 KiB direct I/O，分别运行用户态 virtio-blk 和 `vdpa_sim_blk`。观察：

1. BAR 通知写所导致的用户态 exit 数量。在 ioeventfd 生效时，两者的正常通知都可以避开用户态 exit。
2. VMM 侧的中断发送统计。直接 irqfd 路径上的通知不必由 VMM 发出，因此该统计预期降低；它不是 Guest 实际完成中断的总数。
3. VMM I/O 线程的 CPU 时间，例如 `/proc/PID/task/*/stat` 中的 utime 和 stime。卸载后，VMM 不再逐请求解析 ring，I/O 线程的数据面负担预期明显下降。

不应把请求数、kick 数、中断数强行等同：virtio 可以合并通知，并支持通知抑制。也不能将 vDPA 线程 CPU 时间预期降低，直接解释为 Host 总 CPU 时间一定降低。

`vdpa_sim` 是软件功能模拟器。它并不代表硬件 vDPA 的吞吐性能；总 CPU 成本、拷贝次数和时延仍需独立测量。

### 11.2 验证正确性

测试要验证的是：

| 场景 | 需要验证的行为 |
| --- | --- |
| 建立映射 | 每个内存 slot 使用正确的 IOVA、HVA、size 和权限；不允许静默遗漏 |
| 初始化设备 | 队列参数设置完成后再进入 DRIVER_OK，失败不伪装成功 |
| 完成通知 | irqfd 与中转路径均能工作；覆盖 mask、unmask、改向量和 INTx |
| 复位 | 保留协商允许的内存映射，重建队列和 call；旧完成不进入新一轮运行 |
| 数据正确性 | 磁盘 direct I/O 读写比对、网卡回环报文比对，重启后再次检查 |

测试入口是 `vdpa_test`、`tests/e2e/vhost-vdpa.py` 以及 `tests/mutate.py vhost-vdpa`。变异测试有针对性地将 IOVA 错写成 HVA、交换 DRIVER_OK 和队列配置顺序、漏发 reset、漏切换或重发 call、漏协商 IOTLB_PERSIST，从而检查现有测试是否真的覆盖这些不变量。

这些场景尤其适合区分「桩设备的表现」与「实际后端的合同」：如果桩设备复位后没有清除 call，单纯测试重启成功不足以证明重新注册通知的行为正确。

## 12. 自己动手

先按第 6 节完成 Host setup，确认 net/blk 实例与对应字符设备已正确创建。

先查看支持的设备及配置：

```sh
vdpa mgmtdev show
vdpa dev show
```

mini-vmm 提供了 `tools/setup_vdpa.sh`，用来创建模拟设备并绑定 vhost_vdpa。实际支持的 management device 名称、sysfs 节点以及设备访问权限依赖 Host 环境。若系统自动将设备绑定到 virtio_vdpa，需要先按实际绑定情况选择正确的驱动。

用 vDPA 网卡启动 Guest：

```sh
sudo tools/setup_vdpa.sh
vdpa dev config show vdpa-net0
ls -d /sys/bus/vdpa/devices/*/vhost-vdpa-*
```

```sh
N=/dev/$(basename /sys/bus/vdpa/devices/vdpa-net0/vhost-vdpa-*)
build/vmm --mode linux --mem 256M --mem-backend memfd \
    --device virtio-net-pci,vdpa="$N" \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

Guest 中检查设备配置并进行回环验证（`ethloop` 是仓库里的测试工具，源码在 `tools/guest/`）：

```sh
cat /sys/class/net/eth0/address
ip link set eth0 up
ethloop eth0 1000
grep virtio /proc/interrupts
```

再做三个对照：

- 去掉 memfd 参数，验证 mini-vmm 是否在启动阶段拒绝不符合自己内存策略的配置。
- 将网卡后端交给 virtio-blk，验证设备类型不匹配是否及时报错。
- 使用同一负载，分别打开和关闭 irqfd，比较 VMM 侧的消息统计、实际 Guest 中断及 CPU 时间。

## 结语：VMM 从执行者变成管理者

vhost-vDPA 不等于把整个 virtio 设备从 VMM 中移走。Guest 可见的 PCI transport、feature 协商、配置及中断控制仍然由 VMM 管理。

它真正卸载的是 virtio 的数据面。

本章最重要的三个认识是：

1. virtio 是标准数据面协议，vDPA 将遵循该协议的不同后端抽象成统一设备。
2. VMM 负责建立 IOVA → HVA 的资源描述；PA/VA 模式决定后端如何落实和使用这份映射，而 Guest 是否具有 vIOMMU 决定前面的 IOVA 来源。
3. 通过共享 Guest RAM、ioeventfd、call eventfd 和 irqfd，后端可以脱离 VMM 处理 I/O；控制路径以及运行时状态切换仍需 VMM 正确管理。

这就是这一里程碑的价值：让原本亲自执行每个 I/O 请求的 VMM，逐步变为设备的管理者。

## 参考资料

- [OASIS Virtio 1.3 规范](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)：设备状态、feature、split ring、packed ring、virtio PCI transport。
- [Linux VDUSE 文档](https://docs.kernel.org/userspace-api/vduse.html)：vDPA 的架构与用户态后端接口。
- [Linux KVM API](https://docs.kernel.org/virt/kvm/api.html)：KVM_IOEVENTFD、KVM_IRQFD、GSI routing。
- Linux 源码：`include/linux/vdpa.h`、`include/uapi/linux/vhost.h`、`include/uapi/linux/vhost_types.h`。
- [drivers/vhost/vdpa.c](https://linux.googlesource.com/linux/kernel/git/torvalds/linux/+/077ab8985ee278c3d8618182d335b0f0cd919e16/drivers/vhost/vdpa.c)：PA / VA 映射、复位、kick 与 call 回调、配置空间。
- [drivers/vdpa/vdpa_sim/vdpa_sim.c](https://linux.googlesource.com/linux/kernel/git/torvalds/linux/+/077ab8985ee278c3d8618182d335b0f0cd919e16/drivers/vdpa/vdpa_sim/vdpa_sim.c)：模拟设备队列、VA 访问与复位实现。
- [vDPA 项目与 iproute2 管理工具示例](https://vdpa-dev.gitlab.io/)：management device 与 net/blk 实例创建。
- Linux 源码：drivers/vdpa/Kconfig、drivers/vhost/Kconfig 和 Documentation/ABI/testing/sysfs-bus-vdpa：内核配置、驱动绑定与 sysfs 接口。
- PCI Local Bus Specification 3.0：MSI-X 的屏蔽和 pending 语义。
