# 从零入门虚拟化：ioeventfd 与 irqfd

在此前的 mini-vmm 中，kick 是一次 MMIO 写：vCPU 发生 VM exit，`KVM_RUN` 返回用户态，VMM 找到对应队列、唤醒 I/O 线程，然后重新进入 `KVM_RUN`。中断则是 I/O 线程调用 `KVM_SIGNAL_MSI`，每次都把 MSI 的地址和数据交给 KVM。

能不能让 VMM 提前告诉 KVM 如何处理这两类通知，而不是每次都亲自参与？

- **ioeventfd**：把 Guest 的某个 I/O 写操作绑定到 eventfd。KVM 命中规则时直接 signal eventfd。
- **irqfd**：把 eventfd 绑定到 KVM 的一个中断路由编号（GSI）。eventfd 被 signal 时，KVM 按该路由注入中断。

两者都是在建立快路径，但真正困难的不是建立连接，而是连接建立以后，Guest 仍然可以修改 BAR、MSI-X 消息和屏蔽状态。**控制面必须保证内核中的快路径始终符合设备当前的语义。**

## 一、eventfd：让彼此无关的内核组件传递通知

`eventfd(2)` 是一个 Linux 通用机制，与虚拟化无关。用户态可以这样创建一个 eventfd：

```c
int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
```

它内部维护一个 64 位计数器。默认模式下，写入一个 64 位整数会将它累加到计数器；读取则返回当前计数并清零。计数器非零时 fd 可读，可以通过 `poll` 或 `epoll` 等待。如果计数为零，非阻塞读返回 `EAGAIN`。

连续 signal 三次，然后读取一次，可以得到 3；并不需要保存三条独立消息，也不要求消费者每次都被独立调度。这个语义很适合 virtqueue：通知只负责提醒对方检查共享内存，真实的请求数量和完成状态仍以 ring 为准。

不过 eventfd 的价值不止是用户态 IPC。内核也提供操作同一个事件对象的接口（以较新的 Linux 内核为例）：

```c
struct eventfd_ctx *eventfd_ctx_fdget(int fd);
void eventfd_signal(struct eventfd_ctx *ctx);
void eventfd_ctx_put(struct eventfd_ctx *ctx);
```

用户态把 fd 通过 ioctl 交给内核子系统，后者可以获取 `eventfd_ctx` 的引用。不同子系统可以持有同一个对象的引用，成为事件的生产者或消费者。消费者也可以在 eventfd 的等待队列注册自定义回调，而不是专门创建线程阻塞在 `read()` 上。

### 1. VMM 建立连接，内核传递事件

以未来接入 vhost 为例：

![KVM、vhost 与 VMM 之间的控制面和通知拓扑](./assets/images/notification-topology.svg)

| eventfd | KVM 侧的绑定 | vhost 侧的绑定 |
|---|---|---|
| `kick_fd` | `KVM_IOEVENTFD` | `VHOST_SET_VRING_KICK` |
| `call_fd` | `KVM_IRQFD` | `VHOST_SET_VRING_CALL` |

VMM 负责创建 eventfd、配置队列和建立绑定。运行时，KVM 不需要了解 vhost 的队列实现，vhost 也不需要了解 KVM 的中断控制器实现。双方通过 eventfd 传递通知。

目前 mini-vmm 的设备后端仍在用户态。每个 virtqueue 已有一个 `kick_fd`，I/O 线程通过 `epoll` 等待它。引入 ioeventfd 只改变 kick 的生产者：原来是 VMM vCPU 线程调用 `virtio_kick`，现在可以由 KVM 直接 signal，I/O 线程仍然消费同一个 fd。vhost 相关接口在这里是对后续架构的说明，不是本里程碑已经实现的功能。

## 二、ioeventfd：让 KVM 认领一个 I/O 地址

### 1. KVM 暴露了什么接口？

`KVM_IOEVENTFD` 是 VM ioctl，参数为 `struct kvm_ioeventfd`：

| 字段 | 含义 |
|---|---|
| `addr` | Guest 物理地址，或者 PIO 端口 |
| `len` | 访问宽度；为 0 时不比较宽度（需要相应 capability） |
| `fd` | 命中规则时 signal 的 eventfd |
| `flags` | MMIO/PIO、是否匹配数据、是否撤销注册等 |
| `datamatch` | 开启 `KVM_IOEVENTFD_FLAG_DATAMATCH` 时匹配的写入值 |

假设 virtio-blk Queue 0 的 notify 寄存器位于 GPA `0x10003000`，注册可以写成（省略错误处理）：

```c
struct kvm_ioeventfd ioev = {
    .addr = 0x10003000,
    .len = 2,
    .fd = kick_fd,
};

ioctl(vm_fd, KVM_IOEVENTFD, &ioev);
```

KVM 此后便可以接管该地址的 2 字节 MMIO 写。若多个队列共用一个 notify 地址，也可以开启 `DATAMATCH`，根据写入值区分队列。撤销注册使用同一个 ioctl，设置 `KVM_IOEVENTFD_FLAG_DEASSIGN`。

mini-vmm 的 `notify_off_multiplier` 为 4，队列 i 的 notify 偏移为 `0x3000 + 4 * i`，每个队列有独立地址，因此不需要用 `DATAMATCH` 区分队列。

### 2. KVM 怎么知道哪些 MMIO 要返回用户态？

先区分两件事：**VM exit 是 CPU 从 Guest 进入 Host；`KVM_RUN` 返回则是 KVM 将控制权交还给用户态 VMM。** 前者发生并不意味着后者一定发生。例如 CPUID 等许多退出，KVM 自己处理完就能继续运行 Guest。

x86 的 `vcpu_run()` 内部有运行循环。其核心语义是：处理结果大于 0，继续循环；等于 0，带着 `struct kvm_run` 中的退出原因正常返回用户态；小于 0，返回错误。这里省略信号、请求处理等其他分支。

对于 MMIO，KVM 内部有一套软件 I/O bus。它不是物理 PCI 总线，而是地址范围与 `kvm_io_device` 回调之间的映射。普通 MMIO 会尝试内核 LAPIC 等处理器，再尝试 `KVM_MMIO_BUS`；PIO 有自己的 `KVM_PIO_BUS`。

![KVM MMIO bus 上的地址与处理对象](./assets/images/mmio-bus.svg)

ioeventfd 也被抽象为一个 I/O device。`virt/kvm/eventfd.c` 中的 `_ioeventfd` 内嵌 `struct kvm_io_device`，注册时获取 eventfd 引用，检查注册冲突，并调用 `kvm_io_bus_register_dev()`。它主要提供 `.write` 和 `.destructor`，不需要模拟读操作。

普通 MMIO 写的分发逻辑可以概括为：

1. KVM 根据 GPA 和访问长度寻找匹配的内核处理对象。
2. 调用对象的 write 回调。ioeventfd 的 `ioeventfd_in_range()` 检查地址、宽度和可选的写入值。
3. 命中时 `ioeventfd_write()` signal eventfd 并返回 0，表示访问已经由内核处理；否则返回 `-EOPNOTSUPP`，还可以尝试其他匹配的对象。
4. 如果整次 MMIO 最终需要用户态模拟，KVM 填写 `run->exit_reason = KVM_EXIT_MMIO` 及地址、长度、方向、写入数据等信息，返回 VMM。

VMM 通过共享的 `struct kvm_run` 获取访问内容，再分发到设备。读操作还要把结果填回 `run->mmio.data`；再次进入 `KVM_RUN` 时，KVM 完成相应的指令模拟。这里不展开 MMIO 分片和模拟器内部状态。

**KVM 不需要知道某个地址是不是 virtio-blk 的 notify 寄存器。** 它只需要知道有没有内核对象能够处理这次访问。设备其他寄存器照旧由 VMM 模拟。

### 3. `len = 0` 为什么更快？

Guest 的 notify 寄存器没有映射成普通 Guest RAM，写它仍会产生 VM exit（例如 VMX EPT violation/misconfig，或者 SVM NPF）。对于某些退出路径，硬件已经提供 GPA，但 KVM 若要判断访问宽度和写入值，仍需要解码指令或利用相应的硬件辅助信息。

当 `len = 0` 且不启用 `DATAMATCH` 时，KVM 只需要知道地址。MMIO ioeventfd 可以额外注册到 `KVM_FAST_MMIO_BUS`。在满足快路径条件的 `handle_ept_misconfig()` / `npf_interception()` 中，KVM 可以在常规指令模拟之前查询这条总线；命中后 signal eventfd 并跳过指令。并非所有 VM exit 都能进入这种优化路径。

| 路径 | VM exit | 常规指令解码/模拟 | `KVM_RUN` 返回 |
|---|---|---|---|
| 普通设备 MMIO | 有 | 通常需要 | 有 |
| 普通 ioeventfd，`len=2` | 有 | 通常需要 | 无 |
| FAST MMIO 命中 | 有 | 可省略 | 无 |

既然如此，为什么 mini-vmm 选择 `len=2`？未协商 `VIRTIO_F_NOTIFICATION_DATA` 时，virtio-pci notify 的规范访问宽度为 16 位。若 Guest 错误执行 32 位写，`len=0` 可能把它当成合法 kick 吞掉；`len=2` 则让它退回 VMM，保留非法访问诊断。

即便如此，ioeventfd 也会绕过 VMM 对 `DRIVER_OK` 和队列 enable 等状态的日志检查。当前 I/O 线程仍检查设备状态，不会处理这类非法 kick，但失去了原来的诊断位置。因此 `tests/e2e/virtio-pci.sh` 专门测试驱动违规行为时需要关闭 ioeventfd。

快路径应尽可能保持慢路径的行为语义；无法保持的诊断能力，应明确说明。

## 三、ioeventfd 的生命周期：BAR 搬家并不是复制设备

### 1. 设备身份不变，地址映射变了

ioeventfd 注册的是绝对 GPA，而 PCI BAR 的基地址由 Guest 配置。固件可能分配一次，Linux 也可能重新分配。假设 BAR0 从 `0x10000000` 改为 `0x20000000`，队列 notify 偏移仍是 `0x3000`。

![同一个 virtio 设备在新旧 GPA 地址空间中的映射](./assets/images/bar-relocation.svg)

设备对象、virtqueue 和 `kick_fd` 都没有移动；变化的是 BAR 映射及其派生的 ioeventfd 注册地址。没有设备数据需要复制。

如果 ioeventfd 不跟着变：

- 新地址没有注册：kick 退回普通 MMIO 路径，功能正常但性能下降。
- 旧地址仍然注册：如果旧地址重新分配给其他设备，它的访问可能被错误截获，破坏正确性。

另外，BAR 不仅有基地址，还有 decode 状态。PCI Command 中的 Memory Space Enable（MSE）控制设备是否响应 memory space。Linux 探测 BAR 大小时也可能先关闭 MSE，再写全 1 读取大小，最后恢复。因此即使地址没变，只要 BAR 不再 decode，就不应继续注册 ioeventfd。

### 2. `moved` 回调维护派生状态

mini-vmm 在 PCI core 中提供 BAR `moved` 回调，基址或者 decode 状态改变时由 transport 重新同步：

```c
static void bar_moved(void *opaque)
{
    struct virtio_pci *vp = opaque;
    const struct pci_bar *b = &vp->pci.bars[VIRTIO_PCI_BAR];

    if (!vp->ioeventfd)
        return;
    ioeventfd_unregister(vp);
    if (b->mapped)
        ioeventfd_register(vp, b->base);
}
```

这个回调更接近 `mapping_changed()`，不是执行内存复制的通用 move 操作。PCI core 不需要了解 ioeventfd 的实现，transport 也不需要自己监听所有 PCI 配置寄存器。

为什么还需要 `ioeventfd_base` 和 `ioeventfd_queues`？因为 `b->base` 是当前目标基址，而撤销必须使用旧注册的地址、长度、fd 等参数；某些队列还可能注册失败。两份状态不能混为一谈：

| 状态 | 表示什么 |
|---|---|
| `pci_bar.base` / `mapped` | 设备当前配置所要求的状态（desired state） |
| `ioeventfd_base` / `ioeventfd_queues` | KVM 实际已安装的注册（applied state） |

某个队列注册失败，可以继续走慢路径。但是撤销失败不能简单按同样方式处理，因为残留的旧注册可能破坏慢路径。还需要考虑另一个 vCPU 在 BAR 切换期间访问新旧地址的情况：映射何时对外生效、旧注册何时失效？仅凭上述回调不能证明切换具有原子性，也不能断言存在 bug，需要阅读 PCI core 调用点和同步实现。

**建立快路径失败可以退回慢路径；撤销快路径失败却可能破坏慢路径本身。** 两者的错误处理并不对称。

## 四、irqfd：中断触发与投递方式分离

### 1. 为什么不直接让 irqfd 保存 MSI 消息？

原先 `KVM_SIGNAL_MSI` 每次提交完整的 MSI address 和 data。irqfd 只需要指定 fd 与 GSI，核心绑定是：

```c
struct kvm_irqfd irqfd = {
    .fd = call_fd,
    .gsi = 24,
};

ioctl(vm_fd, KVM_IRQFD, &irqfd);
```

这里的 GSI 不是 Guest Linux IRQ number，也不是 MSI-X table index，更不是 APIC vector。它是 KVM 中断路由层的逻辑编号。

传统中断场景下，VMM 模拟串口时只需要表达 GSI 4 被拉高，而不必让串口了解 PIC 或 IOAPIC。路由表可以让 GSI 4 同时连接两个中断控制器的引脚。PCI MSI 没有持续的物理中断线，但同样可以用一个 GSI 指代它的投递关系。

![GSI 将触发源与实际中断路由解耦](./assets/images/irq-routing.svg)

`KVM_SET_GSI_ROUTING` 的每个 `kvm_irq_routing_entry` 有 `gsi`、`type` 和一个 union。类型为 `KVM_IRQ_ROUTING_IRQCHIP` 时，路由内容是 irqchip/pin；类型为 `KVM_IRQ_ROUTING_MSI` 时，内容则是 MSI address/data（以及相关可选字段）。同一个 GSI 在允许的情况下可以有多条路由，例如同时连接 PIC 和 IOAPIC。

| 标识 | 含义 |
|---|---|
| MSI-X Table Index | PCI 设备表项编号 |
| Guest Linux IRQ | Guest 内核分配的 IRQ 编号 |
| GSI | VMM/KVM 路由层的逻辑编号 |
| APIC Vector | CPU 中断向量 |

**GSI 统一的是中断路由，不是中断传输机制。** `KVM_IRQFD` 决定什么事件触发中断，路由表决定怎样投递。`KVM_IRQFD_FLAG_RESAMPLE` 还支持电平中断的重新采样，本章专注 MSI-X，不展开 INTx 的 irqfd resampling。

### 2. KVM 不需要专门的线程等待 eventfd

Linux wait queue 的 `wait_queue_entry` 可以注册任意符合约束的 wake function，不只是唤醒睡眠线程。`kvm_irqfd_assign()` 将 `irqfd_wakeup()` 注册到 eventfd 的等待队列。当用户态 `write()` 或内核 `eventfd_signal()` 触发唤醒时，回调可以在生产者的上下文里运行。

此时持有 eventfd 等待队列的自旋锁，不能任意睡眠。KVM 先尝试 `kvm_arch_set_irq_inatomic()`；如果返回 `-EWOULDBLOCK`，就调度 `irqfd_inject()` work item，在 worker 上通过 `kvm_set_irq()` 走完整投递路径。

`-EWOULDBLOCK` 很容易被误解为尝试获取一把锁失败。实际上，x86 MSI 分支先将路由转换成 LAPIC IRQ，调用 `kvm_irq_delivery_to_apic_fast()`；若快速投递无法处理，就可能返回 `-EWOULDBLOCK`。例如 APIC map 不可用或广播中断等场景，需要更通用的目标匹配逻辑。

worker 执行的不是对 atomic 函数的盲目重试：完整投递函数可以再次尝试快路径，并在需要时遍历 vCPU 匹配目标。不能仅凭这个返回码断定具体存在一个会睡眠的锁；源码能够证明的是，完整处理路径不在 irqfd atomic 快路径承诺的范围内。

中断注入成功也不意味着 Guest 马上进入 handler，仍取决于虚拟 LAPIC 状态、中断屏蔽和目标 vCPU 的运行状态。

### 3. irqfd 的架构价值

对于目前的用户态 I/O 线程，一次 `KVM_SIGNAL_MSI` ioctl 变成一次 `write(call_fd)`，系统调用次数并没有减少。而且原本的 ioctl 已经能提供直接的中断投递能力。irqfd 的关键价值是让中断生产者与 VMM 解耦：vhost-net、vhost-vdpa 等内核后端可以直接 signal eventfd；VFIO 也可以使用 eventfd 将物理设备的中断接入 KVM。在支持的硬件和配置上，IRQ bypass 与 posted interrupt 还能进一步减少软件介入。

代价是诊断信息减少。`KVM_SIGNAL_MSI` 的返回值可以反映投递结果（包括无目标等情况），`write(eventfd)` 成功只说明写事件成功，不能证明 Guest 收到了 MSI。

## 五、GSI 路由表的管理：原子发布不等于原子修改

### 1. 为什么只能有一个路由表管理者？

`KVM_SET_GSI_ROUTING` 每次替换整个 VM 的路由表，没有逐条增加、删除、修改的 ioctl，也没有对称的 `KVM_GET_GSI_ROUTING` ioctl。VMM 必须自己维护路由配置。

在 x86 kernel irqchip 模式下，`KVM_CREATE_IRQCHIP` 已经建立了默认路由。这是 KVM API 公开的约定，而非必须读取内核才能知道的隐含状态。

| GSI | 路由目标 | 条目数 |
|---|---|---:|
| 0–7 | Master PIC 和 IOAPIC | 16 |
| 8–15 | Slave PIC 和 IOAPIC | 16 |
| 16–23 | IOAPIC | 8 |

一共 40 条。如果 PCI core 直接提交仅包含自己的 MSI 的新表，就会覆盖传统中断路由。因此 mini-vmm 由 `gsi_route` 统一持有整表：中断控制器提供基础段（GSI 0–23），PCI core 从动态段（GSI 24 起）分配 GSI，设置 MSI 消息。

![基础段、动态段与统一的路由管理者](./assets/images/gsi-table.svg)

在 split irqchip 模式下基础段的内容会变成来自用户态 IOAPIC 的 MSI 格式路由，但仍然由同一个模块拼成整表提交。这些 GSI 必须留着：KVM 靠路由表里的 level 项判断哪些向量的 EOI 要退出到用户态。

### 2. KVM 内部如何发布新表？

`virt/kvm/irqchip.c` 的 `kvm_set_irq_routing()` 采用典型的 copy–publish–reclaim 思路：

1. 分配并验证完整的新表。
2. 在 `irq_lock` 保护下用 RCU 指针发布新表，更新 irqfd 缓存等派生信息。
3. 等待 `irq_srcu` 的宽限期（`synchronize_srcu_expedited()`），再回收旧表。

数据面读者可以在 SRCU 保护下读取某一版路由表，无需为了整表构造而停下来等待全局 mutex。已绑定的 irqfd 会通过 `kvm_irq_routing_update()` / `irqfd_update()` 更新缓存，不必仅为了消息地址变化而重新绑定。

但新表发布并不能取消已经开始的中断投递，也不代表所有派生状态在同一个瞬间切换。整表提交的优点是可以验证完整的新配置，避免逐条发布造成的中间路由表；这不是对其历史设计动机的考证。

### 3. 原子替换为什么仍会丢失更新？

假设 VMM 的初始路由为 `{24: X, 25: Y}`，A 修改 GSI 24，B 修改 GSI 25。如果 A/B 各自读取同一份本地快照，再提交完整的新表，就会得到下面的结果：

![两个 writer 基于同一快照构造不同路由表](./assets/images/route-conflict.svg)

A 先提交 `{24: X', 25: Y}`，B 后提交 `{24: X, 25: Y'}`。两张表各自合法，两次 ioctl 都可以成功；B 却把 A 的修改覆盖了。KVM 不知道 B 是基于旧表构造的，也没有 expected generation 字段供它拒绝这次提交。

这是 Lost Update。`irq_lock` 序列化的是发布过程，SRCU 保护的是旧表生命周期，二者都不能防止基于过时快照的覆盖。

因此 VMM 必须在统一管理模块中序列化整个 read-modify-write，而不是仅给 ioctl 加锁。若采用锁，语义上类似：

```c
lock(route_lock);
candidate = copy_current_table();
modify(candidate);
ret = submit(candidate);
if (ret == 0)
    commit_local_table(candidate);
unlock(route_lock);
```

也可以由单线程控制面实现等价的序列化。这里是设计约束，不是对 mini-vmm 具体加锁实现的描述。

### 4. 去重优化必须比较已提交的状态

整表替换有构造、更新缓存以及 SRCU 宽限期等开销。Guest 初始化时可能反复写相同的 MSI-X 表项和 RTE，因此 mini-vmm 只在路由内容真正变化时提交。

原实现曾经先修改本地表，再提交 ioctl，却没有在失败时回滚。假设已安装路由为 X，第一次请求改成 Y，但提交失败：本地变成 Y，KVM 还是 X。第二次请求同样的 Y 时，VMM 误以为没有变化，跳过 ioctl，KVM 的路由就一直是 X。

修复是提交失败后恢复旧的本地状态。另一种可行设计是先构造候选表，提交成功后再将候选表作为本地权威状态。`gsi_route_test` 通过故障注入验证第一次失败后，同样的消息仍然会触发第二次提交。

**如果本地缓存用于跳过重复操作，它必须反映远端实际接受的状态，而不能只反映上一次尝试提交的状态。**

## 六、Split irqchip 与 EOI：为什么还要保留 GSI 0–23？

### 1. 先理解传统电平中断中的两套协议

IOAPIC 在用户态并不意味着它消失了。要理解 KVM 为什么还需要知道它的路由，先把虚拟化放到一边，看真实的传统电平触发中断。

![设备确认与 EOI 是不同的通信关系](./assets/images/interrupt-topology.svg)

IOAPIC 可以支持边缘触发和电平触发，这里只讨论电平触发。假设设备有事件需要处理，将中断线拉高，IOAPIC 投递中断后设置 Remote IRR，表示已经发出了这次中断，仍在等待 EOI。

CPU 执行 IRQ handler 时，驱动可以直接访问设备寄存器，根本不需要经过 IOAPIC。例如设备内部的逻辑可以是（假想设备）：

```c
irq_line = !!(irq_status & irq_enable);
```

驱动读取 `IRQ_STATUS`，处理事件，再通过 W1C 寄存器清除状态，或者消耗 FIFO 中的数据。设备发现没有待处理事件，就可以撤销中断线。不同设备有不同的确认协议。

而 CPU 向 LAPIC 发送 EOI 则是另一回事：清除相应的 In-Service 状态，并在需要时让 IOAPIC 清除 Remote IRR。IOAPIC 随后可以重新评估当前电平，如果仍然有效且未屏蔽，就再次投递。

| | Device ACK | EOI |
|---|---|---|
| 接收者 | 设备 | 中断控制器 |
| 语义 | 设备事件已被确认或处理 | 本次 CPU 中断服务结束 |
| 效果 | 可能撤销中断线 | 解除中断控制器对后续投递的限制 |

EOI 本身并不拉低设备中断线。若驱动没有清除设备事件，而 CPU 正常 EOI，IOAPIC 发现电平仍然有效，可能反复注入，形成中断风暴。

PCI MSI 则是一次消息，不存在持续拉高的设备中断线。LAPIC 仍然需要 EOI 清除 ISR，但不需要把 EOI 反馈给 MSI 设备。对于电平触发的 IOAPIC，可以把 EOI 理解为一个允许重新评估（re-evaluate）投递条件的时机。

### 2. IOAPIC 搬到用户态之后，EOI 怎么传回去？

| 控制器 | Kernel irqchip | Split irqchip |
|---|---|---|
| PIC | KVM | VMM |
| IOAPIC | KVM | VMM |
| LAPIC | KVM | KVM |

Kernel 模式下，GSI 4 可以路由至 PIC 和 IOAPIC 引脚，KVM 内部完成 IOAPIC 与 LAPIC 的协作。Split 模式下，VMM 自己模拟 IOAPIC，引脚状态和 RTE 仍在用户态。它可以把 RTE 中的目标、vector、trigger mode 等转换为 MSI 格式消息，让 KVM 向 LAPIC 投递。

难点在于反方向：LAPIC 收到 EOI 时，需要通知用户态 IOAPIC 清除 Remote IRR。但普通 PCI MSI 的 EOI 并不需要通知 VMM。

所以 `KVM_CAP_SPLIT_IRQCHIP` 允许 VMM 通过 `args[0]` 指定预留给用户态 IOAPIC 的 GSI 数量。mini-vmm 使用 24，将对应的 RTE 变换为 MSI 路由提交到基础段。内核扫描这一段就能建立 EOI 拦截所需的信息。

| GSI 示例 | Kernel 模式中的路由 | Split 模式中的路由 |
|---|---|---|
| 4 | PIC/IOAPIC pin 4 | 用户态 IOAPIC RTE 4 的 MSI 格式路由 |
| 24 | PCI MSI | PCI MSI |

这里的 MSI 格式是一种投递描述，并不意味着用户态 IOAPIC 的电平语义消失了。预留范围也不是 KVM 硬编码的 24，而是 `nr_reserved_ioapic_pins` 所描述的范围。若把普通 PCI MSI 混进其中，KVM 就可能误将其视作 IOAPIC 路由。

### 3. EOI Exit Bitmap：不是每次 EOI 都要 VM exit

最简单的办法是每次 EOI 都退到用户态，让 VMM 判断是否需要处理。但大量 PCI MSI-X 中断不需要这条反向路径，全部拦截会非常浪费。

`kvm_scan_ioapic_routes()` 扫描预留的 IOAPIC GSI，筛选 MSI 类型且为电平触发的路由，根据 APIC destination 和 vector 计算每个 vCPU 的 `ioapic_handled_vectors`。这是一张以 APIC vector 为索引的 256 位 bitmap，而不是 GSI bitmap。

![每个 vCPU 的 EOI 拦截位与当前 IOAPIC 路由](./assets/images/eoi-bitmap.svg)

在支持并启用 Intel APICv virtual-interrupt delivery 的情况下，VMCS 有四个 64 位 EOI Exit Bitmap 字段（`EOI_EXIT_BITMAP0` 至 `EOI_EXIT_BITMAP3`）。`vmx_load_eoi_exitmap()` 将软件计算的位图写入这些字段。硬件能够处理虚拟 LAPIC 的 EOI；只有需要额外软件处理的 vector 才产生 EOI-induced VM exit。

以 split irqchip 为例，KVM 在需要转交 EOI 时通过 `KVM_EXIT_IOAPIC_EOI` 报告 vector，VMM 再更新用户态 IOAPIC 的状态。内核态 IOAPIC 所需的 EOI 则可留在内核完成。没有相应硬件加速时，EOI 可能仍产生 VM exit；选择性返回用户态和选择性硬件 VM exit 是两层不同的优化。

### 4. 切换路由时，旧中断怎么办？

假设一条 IOAPIC 电平中断使用 vector `0x31`，原先投递给 vCPU 0。Guest 已经收到该中断但还没执行 EOI，此时路由改到 vCPU 1。如果只根据新路由重建 bitmap，就可能立即清掉 vCPU 0 的 `0x31` bit，丢掉旧中断仍需要的 EOI 通知。

![新路由与尚未完成的旧 EOI 可以同时存在](./assets/images/stale-eoi.svg)

KVM 的 `kvm_scan_ioapic_irq()` 不仅检查 vCPU 是否匹配当前路由目标，还通过 `kvm_apic_pending_eoi()` 检查该 vector 是否存在尚未结束的中断。如果存在，就保留旧 vCPU 的拦截位，并跟踪 `highest_stale_pending_ioapic_eoi`。

当被记录的旧 vector 完成 EOI 时，`kvm_ioapic_send_eoi()` 通过 `KVM_REQ_SCAN_IOAPIC` 请求重新扫描，清理不再需要的拦截位。KVM 不是替 Guest 主动发送 EOI，而是在旧中断自然完成后重新评估是否还需要拦截。上述例子特意保持 vector 不变，只讨论目标迁移；不意味着任意重编程 RTE 的情形都能用同一判断证明正确。

这是一个通用的并发设计：**新配置可以生效，但旧配置产生的义务必须得到善后处理。** 路由切换不需要阻塞到所有旧中断完成，可以允许新旧状态暂时共存。

## 七、MSI-X Mask 与 irqfd：快路径必须服从设备语义

### 1. 屏蔽不是丢弃通知

MSI-X table 的每个表项包含 address low/high、data、vector control（其中有 Mask bit）。Capability 的 Message Control 还包含 MSI-X Enable 和 Function Mask。

当一个表项被屏蔽时，设备不能发送该 MSI 消息；如果产生了本应发送的中断，则在 PBA（Pending Bit Array）里记录该表项的 pending bit，解除屏蔽时补发。

| 状态 | 设备的行为 |
|---|---|
| Unmasked | 发送中断 |
| Masked | 不发送，记录 pending |
| 解除 Mask 且 pending = 1 | 补发一次中断，清除 pending |

PBA 不是中断计数器。屏蔽期间完成三次需要通知的请求，只要记住有 pending 事件即可；解除屏蔽时不需要机械地发送三次 MSI。对于 virtio，Guest 检查 used ring 就能获知真实的完成情况。

### 2. 谁来检查 Mask？

当前 mini-vmm 的用户态后端可以在 `pci_msix_notify()` 中直接检查 Mask，决定发送还是设置 PBA。但未来 vhost 等内核后端直接 signal eventfd 时，事情就不同了：Mask/PBA 由 VMM 模拟，vhost 和 KVM 都不理解这份 MSI-X 状态。

如果每次中断都返回 VMM 查询 Mask，快路径的意义就消失了。反过来，Guest 修改 Mask 的频率通常比设备发送中断低得多。既然如此，可以把判断移到配置变化时：由 VMM 动态建立或撤销 irqfd，而不是让 KVM 在每次注入时查询 PCI 设备状态。

![MSI-X 状态决定 eventfd 的消费路径](./assets/images/msix-mask.svg)

Guest 写 MSI-X Vector Control 是一次普通 MMIO 访问，不是 virtqueue notify，通常会通过 `KVM_EXIT_MMIO` 回到 VMM。VMM 根据表项偏移找到对应的 eventfd 和 GSI，再调用 `KVM_IRQFD_FLAG_DEASSIGN` 解除它与 KVM 的绑定。eventfd 本身可以继续存在。

mini-vmm 的规则是：在支持并成功启用 irqfd 的前提下，只有 MSI-X Enable、表项及 Function Mask 均允许投递、消息合法时才应挂上 irqfd。每次可能改变条件的写操作都需要同步，reset 时全部摘下。分配或注册失败可以走原来的 `KVM_SIGNAL_MSI` 路径，但若撤销失败，不应假定快路径已被关闭。

### 3. 解除屏蔽时，由谁补发？

**VMM 决定是否补发，KVM 执行实际的中断注入。** PBA 是 VMM 的设备状态，KVM 本身并不知道它。

Linux 修改 MSI-X affinity 时，`__pci_write_msi_msg()` 在需要时先 mask，写 address/data，再恢复 mask。这个过程恰好经过 mini-vmm 的控制面：

1. Mask = 1：撤销 irqfd，阻止后续事件通过这条绑定直接注入。
2. 写 address/data：更新设备 MSI-X table，屏蔽期间不必提交中间 MSI 消息。
3. Mask = 0：先提交最终的 GSI 路由，再重新绑定 irqfd，最后处理 PBA 中记录的 pending。若快路径可用，VMM 可以自己写 eventfd 来补发；否则走慢路径。

为什么一定是先更新路由、再绑定？因为绑定后 eventfd 可能立即触发中断。如果先绑定再更新，就可能按旧消息投递。先恢复正确的投递路径再补发，pending 中断也能使用新的路由。

KVM 本身支持修改路由而不重绑 irqfd；这里摘下再挂上不是因为路由更新必须这么做，而是因为 MSI-X Mask 本身要求改变投递行为。

### 4. 将来接入 vhost：eventfd 可以记录屏蔽期间的通知，但并非自动完成交接

解绑后如果内核后端继续 signal，eventfd 计数可以积累。PBA 只需要布尔语义，因此 VMM 可以将非零计数转换为 pending；如果 Guest 在屏蔽期间读取 PBA，也必须能够看到相应的待通知状态。

一个容易遗漏的问题是重新绑定前的通知会不会丢失。假设 VMM 已读取并清空计数器，vhost 在重新绑定前又 signal 一次。`kvm_irqfd_assign()` 会通过 `vfs_poll()` 注册回调并检查 eventfd 是否可读；如果发现已有事件，就安排注入。`eventfd_poll()` 先注册等待项、再检查计数器，这与 virtqueue 开启通知后重新检查 ring 的防丢失唤醒模式相似。

但这并不是完整的 Mask/PBA 交接协议。初次 poll 不等于清空计数器；irqfd shutdown 中的 `eventfd_ctx_remove_wait_queue()` 还会读取并清除计数，随后等待已经安排的注入工作完成。已经投递给 LAPIC 的中断也不能靠解绑撤回。若 VMM 和 KVM 同时消费同一个 fd，或者切换期间没有明确的通知归属，就不能仅凭 eventfd 的计数特性证明不丢事件、不错误注入。

因此后续接入 vhost 时，需要单独设计后端、VMM 和 KVM 之间的交接协议，明确何时停止旧消费者、如何保留 pending、何时启用新消费者，并覆盖解绑、PBA 读取、重绑与并发 signal 等窗口。**本章当前实现仍是用户态设备后端，不能将这一扩展设想当成已经实现并验证的 vhost 支持。**

### 5. 其他影响快路径的条件

- **Bus Master Enable（BME）**：与 MSE 不同，BME 控制设备发起事务的能力。MSI/MSI-X 是设备发出的 memory write；mini-vmm 在 BME 关闭时禁止通过 irqfd 发送，走原路径记录丢弃。未来内核后端也需要相应的约束，不能只依赖用户态发送前检查。
- **没有内核 irqchip**：mini-vmm 的裸机 payload 模式不创建 irqchip，不能使用本章的 irqfd 路由，因此在注册设备时关闭 irqfd 并记录日志。
- **资源按需分配**：某表项第一次需要 irqfd 时才分配 eventfd 和 GSI，未使用的表项不占用路由资源。

归纳一下控制面和快路径的关系：

| Guest 配置 | VMM 维护的派生状态 |
|---|---|
| BAR 地址、MSE | ioeventfd 地址、注册状态 |
| MSI-X address/data | GSI 路由 |
| MSI-X Enable、Function Mask、Vector Mask | irqfd 绑定状态与 PBA 行为 |
| BME | 是否允许发送 MSI |

KVM 提供通用的机制，PCI 设备语义仍然由 VMM 负责。

## 八、快了多少，为什么两者不对称？

ioeventfd 和 irqfd 看起来是镜像关系，但当前 mini-vmm 的性能收益并不对称。

没有 ioeventfd 时，Guest 写 notify 之后，vCPU 线程必须返回 VMM、完成 MMIO 分发、唤醒 I/O 线程，再进入 `KVM_RUN`。这段工作位于该 vCPU 的同步执行路径上；其他 Host CPU 再多，该 vCPU 也无法在本次 MMIO 模拟完成前继续执行。ioeventfd 省去了这段用户态往返，而不是消除硬件 VM exit。

对于用户态设备后端，irqfd 则将 I/O 线程的一次 `KVM_SIGNAL_MSI` ioctl 换成一次 eventfd write。目标 vCPU 不必为了这两种系统调用主动等待 VMM 模拟 MMIO；两条路径的开销差异远小于 kick 方向消除的整段用户态处理。具体性能仍要测量。

| | ioeventfd | irqfd（当前用户态后端） |
|---|---|---|
| 省去的用户态往返 | vCPU 的 MMIO 退出/再进入 | 无直接对应的往返 |
| 系统调用 | 省去本次 kick 后重新 `KVM_RUN` | ioctl 换成 write |
| VM exit | kick 的硬件退出仍存在 | 不直接减少退出 |
| 核心收益 | 缩短 vCPU 同步停顿 | 将中断生产者与 VMM 解耦 |

未来引入 vhost 后，irqfd 能让内核后端直接触发 KVM 注入，才真正省掉中断路径上的用户态参与。

### 1. 四组对照

两个设备属性默认都打开。保持 Guest、二进制和工作负载不变，分别测试四种组合：

| ioeventfd | irqfd | 目的 |
|---|---|---|
| off | off | 慢路径基线 |
| on | off | 隔离 kick 加速收益 |
| off | on | 隔离 irqfd 收益 |
| on | on | 两个机制共同启用 |

```sh
tools/build_arch_image.sh          # 第一次需要，联网
tests/blk_fio.py --devices virtio-blk-pci \
    --dev-props ioeventfd=on,irqfd=on --dev-props ioeventfd=off,irqfd=off \
    --dev-props ioeventfd=off,irqfd=on --dev-props ioeventfd=on,irqfd=off | column -t -s $'\t'
tests/net_iperf.py --devices virtio-net-pci \
    --dev-props ioeventfd=on,irqfd=on --dev-props ioeventfd=off,irqfd=off \
    --dev-props ioeventfd=off,irqfd=on --dev-props ioeventfd=on,irqfd=off | column -t -s $'\t'
```

每组属性启动一次 Guest，跑同样的负载，前后各从 monitor 读一次 exit 统计相减。`blk_fio.py` 按 I/O 次数归一，`net_iperf.py` 的 TCP 按 MiB、UDP 按报文数归一。`dev_exits` 是退到用户态的设备 MMIO exit，`kvm_exits` 是所有 VM exit，`irqs` 是注入的中断。

实验预期如下（不是固定的性能保证）：

1. **ioeventfd 打开，`dev_exits` 接近 0**，但 `kvm_exits` 没有降到 0。notify 那次写仍然是 VM exit，只是在内核里处理完了。
2. **只关 ioeventfd，队列深度 1 时，设备 notify exit 通常接近每个请求一次**；深度 32 时少于一次，因为 EVENT_IDX 等通知抑制机制：多个请求可以共享一次 kick。吞吐在深度大的磁盘负载和 TCP 两个方向上明显下降，vCPU 线程每个 kick 都要回一趟用户态，这段时间 Guest 什么也做不了。
3. **只关 irqfd，设备 MMIO exit 次数原则上没有直接变化**，吞吐差别和反复跑同一组属性的波动同量级。中断多的负载（比如 TCP 接收）上可能看出一点倾向，但要多跑几次、比较波动范围才能下结论。原因是两条中断路径都是 I/O 线程的一次系统调用。
4. **64 字节 UDP 两个方向几乎不受影响**：发送很密时通知可能长期被抑制，kick 的占比很低；瓶颈在 Host 一侧生成或消耗小包的速度上。

单次结果的波动可能比两组之间的差别还大，尤其是深度 1 的磁盘负载。判断差别是不是真的，就把同一组属性多跑几遍，看差别是否超出了同组之间的散布。

### 2. 如何解释这些现象？

加速的收益取决于快路径实际被使用的频率。EVENT_IDX 和 notification suppression 已经可以减少 kick：设备正在处理大量请求时，Guest 不必为每个请求单独写 notify。因此应同时观察吞吐、通知频率与 exit 统计，而不是只看功能开关。

## 九、怎么证明它是对的？

- **单元测试 `gsi_route_test`**：KVM ioctl 换成记录整张表的桩。检查第一次给 MSI 提交时基础段一条不少、内容没变不提交、提交失败后同样的消息会再提交、地址高 32 位参与比较。
- **单元测试 `pci_bus_test`**：用例扮演 Guest 写 MSI-X 表和控制位，检查屏蔽时摘下、解除屏蔽时路由先更新再挂上、关 Function Mask 和 Enable 的效果、Bus Master 关着不写 eventfd、复位全部摘下、没有 irqchip 时回到 `KVM_SIGNAL_MSI`。
- **单元测试 `virtio_pci_test`**：检查注册的地址、长度 2、fd 是队列的 `kick_fd`，BAR 搬家后旧地址撤销、新地址注册，`ioeventfd=off` 时一个都不注册。
- **mutant**：`tests/mutate.py ioeventfd-irqfd` 里 11 个源码 mutant 和 3 个 e2e mutant 全部变红。e2e 的三个是：不注册 ioeventfd、不挂 irqfd、解除屏蔽时不更新路由。单元测试的 KVM 是桩，只有真实的 KVM 加真实的 Linux 驱动才能验证「设备 MMIO 不再返回用户态」「中断真的到了新 CPU」。
- **e2e `ioeventfd-irqfd`**：kernel 和 split 两种 irqchip，各跑一遍快路打开和关闭。读写一段数据比较内容，再做一批 direct 读：打开时 BAR0 的写 exit 远少于 Guest 数到的完成中断，关掉时不少于完成中断；`info pci` 里经 irqfd 的消息数等于总数。然后把 virtio-rng 的中断改到 CPU1，再读一批随机数：打开时路由提交次数增加、中断几乎都落在 CPU1。

最后一个用例用 virtio-rng 而不是 virtio-blk，是因为 blk-mq 的队列中断是内核托管的（managed affinity），用户写 `smp_affinity` 会被拒绝。

## 十、自己动手

```sh
truncate -s 64M disk.img
build/vmm --mode linux --smp 2 --mem 512M -v --monitor mon.sock \
    --drive id=d0,file=disk.img --device virtio-blk-pci,drive=d0 \
    --device virtio-rng-pci \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux 2>vmm.log
```

在 Guest 里：

```sh
dd if=/dev/vda of=/dev/null bs=4k count=2000 iflag=direct
grep virtio /proc/interrupts                          # 记下 virtio-rng 那一行（名字以 -input 结尾）的中断号 N
echo 2 > /proc/irq/N/smp_affinity                     # 将 N 替换为实际 IRQ 号，改到 CPU1
dd if=/dev/hwrng of=/dev/null bs=64 count=200
grep input /proc/interrupts                          # 对照 CPU1 列新增中断数
```

在 Host 上：

```sh
python3 tests/monitor_client.py mon.sock 'info pci' 'info irqchip' 'info exit-stats'
grep -E 'irqfd|ioeventfd' vmm.log
```

`info pci` 里每个设备一行 `MSI-X via irqfd, messages sent N (irqfd N)`；`info irqchip` 末尾是路由表的基础段条目数、MSI 路由数和提交次数；`info exit-stats` 里 `virtio-blk-pci.bar0` 一行的写次数远小于 2000。`vmm.log` 里能看到 `smp_affinity` 那一下引起的 irqfd 摘下和以新地址挂上。

再做几个对照：

1. 设备属性加上 `,ioeventfd=off,irqfd=off` 再跑一遍，比较 `bar0` 的写次数和 `info pci` 里括号中的数。
2. 加 `--kernel-irqchip split`，看 `info irqchip` 的基础段变成 24 条，启动过程中提交次数明显更多（每次 RTE 变化都要提交）。
3. 在 `src/pci/pci.c` 里让写 Vector Control 时不调 `msix_irqfd_sync`，编译后再改一次 `smp_affinity`：中断还落在原来的 CPU 上，因为 KVM 按旧路由注入。

## 本章小结

本章引入了两条通知快路径，真正要掌握的不只是两个 ioctl，而是它们与设备控制面的关系。

- 内核的通用机制只负责执行规则，VMM 负责设备语义与规则生命周期。
- 原子发布不等于 read-modify-write 原子性；缓存必须记录已经提交的状态。
- 配置变化以后，旧配置产生的在途义务仍然需要处理。
- 通知不是数据，不能把通知次数当成请求次数；优化也不能改变本来应有的错误语义。

本章为后续 vhost 与 VFIO 的内核数据面建立了基础。

## 参考资料

规范：

- OASIS [Virtual I/O Device (VIRTIO) Version 1.3](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)，4.1.4.4 Notification structure layout、4.1.5.2 Available Buffer Notifications。
- PCI Local Bus Specification 3.0，6.8.2 MSI-X Capability and Table Structure、6.8.3.5 Per-vector Masking and Function Masking。
- Linux `Documentation/virt/kvm/api.rst` 的 `KVM_IOEVENTFD`、`KVM_IRQFD`、`KVM_SET_GSI_ROUTING`、`KVM_SIGNAL_MSI` 小节。

mini-vmm 源码：

| 路径 | 重点 |
|---|---|
| `include/devices/platform/gsi_route.h`、`src/devices/platform/gsi_route.c` | 唯一的路由表主人，两段布局，失败回退 |
| `include/pci/pci.h`、`src/pci/pci.c` | 「MSI-X 经 irqfd」规则，`msix_irqfd_sync`、`msix_send` |
| `include/virtio/pci_transport.h`、`src/virtio/pci_transport.c` | 两个设备属性，`bar_moved`、`ioeventfd_register` |
| `src/devices/platform/irqchip.c`、`src/devices/platform/split_irqchip.c` | 两种 irqchip 交出的基础段 |
| `tests/unit/gsi_route_test.c`、`tests/e2e/ioeventfd-irqfd.py`、`tests/blk_fio.py`、`tests/net_iperf.py` | 判据与测量 |

Linux 源码：

| 路径 | 重点 |
|---|---|
| `virt/kvm/eventfd.c` | `ioeventfd_in_range`、`kvm_assign_ioeventfd`、`irqfd_wakeup`、`irqfd_update` |
| `virt/kvm/irqchip.c` | `kvm_set_irq_routing` 整表替换 |
| `arch/x86/kvm/irq.c` | `default_routing`、`kvm_scan_ioapic_routes` |
| `arch/x86/kvm/vmx/vmx.c`、`arch/x86/kvm/svm/svm.c` | `handle_ept_misconfig`、`npf_interception` 里的 `KVM_FAST_MMIO_BUS` |
| `drivers/pci/msi/msi.c` | `__pci_write_msi_msg` 先屏蔽再改消息 |
| `drivers/virtio/virtio_pci_common.c` | `vp_notify` |

补充阅读（本章扩展的内核机制）：

- [KVM API 文档](https://docs.kernel.org/virt/kvm/api.html)：`KVM_CREATE_IRQCHIP`、`KVM_CAP_SPLIT_IRQCHIP`、`KVM_EXIT_IOAPIC_EOI` 等。
- [eventfd(2)](https://man7.org/linux/man-pages/man2/eventfd.2.html) 与 [fs/eventfd.c](https://codebrowser.dev/linux/linux/fs/eventfd.c.html)：计数与 poll 的防丢失唤醒顺序。
- [virt/kvm/eventfd.c](https://code.googlesource.com/linux/torvalds/linux/+/4edcdefd4083ae04b1a5656f4be6cd83ae919ef4/virt/kvm/eventfd.c)：irqfd 注册、回调与 shutdown。
- [arch/x86/kvm/irq.c](https://codebrowser.dev/linux/linux/arch/x86/kvm/irq.c.html)、[lapic.c](https://codebrowser.dev/linux/linux/arch/x86/kvm/lapic.c.html)：APIC 投递、IOAPIC 路由扫描、旧 EOI 跟踪。
- [virt/kvm/kvm_main.c](https://codebrowser.dev/linux/linux/virt/kvm/kvm_main.c.html)、[arch/x86/kvm/x86.c](https://codebrowser.dev/linux/linux/arch/x86/kvm/x86.c.html)：I/O bus 分发与 vCPU 运行循环。
- [arch/x86/kvm/vmx/vmx.c](https://codebrowser.dev/linux/linux/arch/x86/kvm/vmx/vmx.c.html)：EOI Exit Bitmap 与 FAST MMIO。

