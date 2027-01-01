最省事的做法是用 `KVM_CREATE_IRQCHIP` 和 `KVM_CREATE_PIT2` 两个 ioctl 拿到整套中断控制器：两颗 8259A、一个 IOAPIC、每个 vCPU 一个 LAPIC，外加 8254 定时器，全在 KVM 里。设备要中断时调一次 `KVM_IRQ_LINE`，剩下的事 VMM 看不见。

另一种做法叫 split irqchip：只把 LAPIC 留在内核，8259A、IOAPIC 和 PIT 由 VMM 在用户态模拟。`--kernel-irqchip split` 下三颗芯片都换成 mini-vmm 自己写的模型，现有的 e2e 在两种模式下都通过。

这一篇讲架构：主板接线、KVM 的四条通道、中断窗口、工程集成与性能对比。

本文先从虚拟主板的结构出发，再沿 IOAPIC 和 PIC 两条中断路径分别建立跨层通信，最后回到 mini-vmm 的集成与验证。

## 一、从完整 irqchip 到 split irqchip

### 1.1 Guest 硬件不变，模拟边界改变

kernel irqchip 下，以串口为例，设备调用 `KVM_IRQ_LINE(4, 1)`；

- KVM 内部的 PIC IRQ4 路径经过 IRR、INT 和 LAPIC LINT0

- IOAPIC pin 4 路径则经过 RTE 进入 LAPIC IRR

若为需要 EOI 握手的 level 中断，KVM 也负责把 Guest 的 EOI 反馈给 IOAPIC、清除 Remote IRR。

下面对比两种模式下这些组件的归属（图中的连线仅概括跨层接口）：

![kernel 与 split irqchip 的硬件归属和跨层通信](./assets/images/irqchip-ownership.svg)

IOAPIC 的 RTE 编成了什么、PIC 现在屏蔽了哪些线、level 中断的 EOI 什么时候回来、PIT 欠了几个 tick，这些都在内核里，VMM 可以通过 `KVM_GET_IRQCHIP` 读取内核 PIC/IOAPIC 的状态（PIT 状态使用 `KVM_GET_PIT2`），但正常投递时看不到这些芯片内部的处理过程。

这对一个学习型 VMM 是个缺口：中断控制器是 guest 内核启动早期最频繁打交道的设备之一，Linux 在 `check_timer()`、`setup_IO_APIC()` 里对它们做的事，在 kernel irqchip 下都只能读内核源码去猜。

split 模式把这三颗芯片交给 VMM：guest 对端口 `0x20`、`0xA0`、`0x40`–`0x43`、`0x61` 和 MMIO `0xFEC00000` 的每一次访问都以 `KVM_EXIT_IO` / `KVM_EXIT_MMIO` 回到用户态，芯片状态就在 VMM 的一个结构体里，`--trace-pio`、`--exit-stats`、monitor 都能直接看。

**Guest 所见的硬件不变，改变的是模拟者。** 同样的 PIO/MMIO 寄存器、IRQ 接线和 ACPI 描述，可以由不同层的软件实现。这里的 split 是既定模式名，并不表示 LAPIC 从技术上不能搬到用户态。

### 1.2 为什么保留 LAPIC

LAPIC 不搬，理由是访问频率。普通 LAPIC 中断通常需要写 EOI，LAPIC 定时器可能频繁重编程，多核下发送 IPI 要访问 ICR，这些全在 LAPIC 上，搬到用户态每次都要多一个往返。

IOAPIC 只在驱动初始化和调整亲和性时被写，PIC 在 Linux 切到 IOAPIC 之后几乎不再被碰，PIT 在 LAPIC 定时器接手后通常不再承担周期性时钟事件职责。把它们搬出来，代价只落在启动早期和 level 中断的 EOI 上。

QEMU/KVM 在保留内核 LAPIC、又需要由用户态虚拟 IOMMU 实现中断重映射时，需要 split 模式，因为重映射发生在 IOAPIC 发出消息和 LAPIC 收到消息之间，这一段必须在用户态。

mini-vmm 的路线图上，`user-lapic` 里程碑会把 LAPIC 也搬出来，split 是它的前一步：先把不涉及 vCPU 内部状态的三颗芯片做对。

| 模式 | 用户态芯片 | 内核态芯片 |
|---|---|---|
| `on` | — | PIC、IOAPIC、PIT、LAPIC |
| `split` | PIC、IOAPIC、PIT | LAPIC |
| `off`（mini-vmm 尚未实现） | PIC、IOAPIC、PIT、LAPIC | — |

留在内核的 LAPIC 也更容易利用 APICv / AVIC 等硬件辅助能力；本章先讨论软件接口，不深入其实现。

### 1.3 如何开启 split 模式

KVM 的 split 模式在 `Documentation/virt/kvm/api.rst` 里只有 `KVM_CAP_SPLIT_IRQCHIP` 一小节，加上 `KVM_INTERRUPT` 和 `KVM_EXIT_IOAPIC_EOI` 各自的几句说明。很多约定写在 `arch/x86/kvm/` 的代码里。

```c
cap.cap = KVM_CAP_SPLIT_IRQCHIP;
cap.args[0] = IOAPIC_NUM_PINS;          /* 24 */
ioctl(vm->vm_fd, KVM_ENABLE_CAP, &cap);
```

它取代 `KVM_CREATE_IRQCHIP`，顺序约束也一样：LAPIC 是在 `KVM_CREATE_VCPU` 里按“这台 VM 有没有内核 irqchip”决定创建与否的，所以必须在第一个 vCPU 之前调用。`args[0]` 是“保留给 IOAPIC 的 GSI 路由条数”，这些 GSI 的路由用来告诉 KVM 哪些向量的 EOI 要退出到用户态。

开了之后 KVM 里有 LAPIC，没有 PIC、IOAPIC、PIT，GSI 路由表是空的（`kvm_setup_empty_irq_routing`）。在这种 VM 的初始空路由表中，`KVM_IRQ_LINE` 不再能像完整内核 irqchip 一样驱动 PIC/IOAPIC 的引脚。

mini-vmm 里设备仍然调 `irqchip_set_irq(vm, gsi, level)`，在 split 模式下这个函数转给用户态的芯片（`src/devices/platform/irqchip.c`），设备代码一行不改。

```text
--kernel-irqchip on|split     默认 on
```

名字沿用 QEMU 的 `kernel-irqchip`。`off`（连 LAPIC 也在用户态）是 `user-lapic` 里程碑的事，现在给 `off` 会直接报错并指向那个里程碑，而不是悄悄退回 `on`。split 只在 `--mode linux` 下有意义，裸机 payload 模式不创建中断控制器。

## 二、先搭建虚拟主板

三颗芯片的模型（`src/devices/platform/ioapic.c`、`i8259.c`、`i8254.c`）都不认识 KVM，对外只有回调：IOAPIC 的 `deliver` 和 `rte_changed`，PIC 的 `int_changed`，PIT 的 `now_ns`。

单元测试给它们接假回调，不需要 `/dev/kvm`。把它们接到 KVM 上、彼此连起来的是 `src/devices/platform/split_irqchip.c`，它扮演主板的角色。

### 2.1 IRQ 线怎样连接芯片

![虚拟主板的 IRQ 扇出、PIC 与 IOAPIC 以及 LAPIC](./assets/images/board-wiring.svg)

mini-vmm 采用一套简化的 PC 主板接线：ISA IRQ 0–15 同时接到 8259A 和 IOAPIC 的同号引脚；PCI 的 INTx 经 PIRQ 路由后接到 IOAPIC 的 16–23。真实主板的具体映射可能不同。guest 用哪颗芯片，由它自己决定（Linux 默认用 IOAPIC，`noapic` 时退回 PIC）。mini-vmm 照这个接法：

```c
static void set_line_locked(struct split_irqchip *s, int gsi, int level)
{
    if (gsi < ISA_IRQS)
        i8259_set_irq(&s->pic, gsi, level);
    ioapic_set_irq(&s->ioapic, gsi, level);
}
```

ISA IRQ n 接 IOAPIC pin n，这个恒等映射必须和固件表一致：MADT 里没有 Interrupt Source Override（`src/boot/acpi.c`），MP table 的 16 条 I/O interrupt entry 也是恒等的（`src/boot/mptable.c`）。真实 PC 常见的 IRQ0 → pin 2 的 ISO 在这里没有，因为没有理由制造这个历史包袱；如果某天加上，`set_line_locked` 必须同步改，否则 guest 会在 pin 2 上等一个永远不来的时钟中断。

**MADT 描述接线，不负责接线。** 如果只增加 IRQ0 → GSI 2 的 ISO，Guest 就会按固件描述配置 IOAPIC pin 2，而实际 PIT 脉冲仍进入 pin 0。固件表与设备模型必须共同改变。

### 2.2 PIT：在用户态自己计时

PIT 在 KVM 里没有对应物要对接，它是三颗芯片里最“用户态”的一个：guest 编程计数器，VMM 算出下一个 OUT 上升沿的时刻，用一个 `CLOCK_MONOTONIC` 的 timerfd 在 I/O 线程上等它，到期时在 IRQ0 上送一个脉冲。

PIT Channel 0 的 OUT 通过 IRQ0 接到 PIC 和 IOAPIC，Guest 决定启用哪条路径。LAPIC Timer 接管的是时钟事件职责，不是接管 IRQ0 这根线。

## 三、IOAPIC：跨越边界的消息和 EOI

IOAPIC 的跨层通信有三个不同职责：投递、完成通知、配置同步。

### 3.1 正向投递：`KVM_SIGNAL_MSI`

IOAPIC 决定发一个中断时，要把它交给某个 LAPIC。真实的 82093AA 在 APIC 总线上发消息，这里可以复用 KVM 的 MSI 消息接口。x86 的 MSI 地址和数据格式，IOAPIC 的 RTE 正好能逐字段翻译过去（目标 ID、目标模式、向量、投递模式、触发模式）。翻译好之后：

```c
msi.address_lo = (uint32_t)addr;
msi.address_hi = (uint32_t)(addr >> 32);
msi.data       = data;
r = ioctl(s->vm->vm_fd, KVM_SIGNAL_MSI, &msi);
```

正常返回值表示消息的投递结果（正值表示投递成功的 vCPU 数量，0 表示未投递，负值表示错误；具体以 KVM API 为准）。IOAPIC 关心它，因为 level 中断的 Remote IRR 只在“确实有人收下”时才该置位，没人收的话也不会有 EOI 回来清它。

![IOAPIC RTE 和 PCI MSI 消息复用同一个投递接口](./assets/images/msi-message.svg)

这里的 MSI 是跨边界的消息表示，不会把原来的 INTx 设备变成 MSI 设备。IOAPIC 仍负责引脚、RTE、触发方式和 Remote IRR。

### 3.2 反向通知：`KVM_EXIT_IOAPIC_EOI` 与路由镜像

level 中断要求 guest 写 LAPIC 的 EOI 之后，IOAPIC 清掉 Remote IRR，引脚还被断言时再发一次。LAPIC 在内核、IOAPIC 在用户态，这个 EOI 就要从内核传出来。KVM 的办法是一个专门的退出原因：

```c
case KVM_EXIT_IOAPIC_EOI:
    return split_irqchip_eoi(vcpu, run->eoi.vector);
```

![Level 中断的跨层握手和 Remote IRR 状态](./assets/images/eoi-handshake.svg)

问题在于 KVM 没有必要对每个 EOI 都退出：普通 edge 中断、MSI/MSI-X、LAPIC Timer、IPI 通常无需用户态 IOAPIC 善后。

它只对一部分向量退出：每个 vCPU 有一张 `ioapic_handled_vectors` 位图，guest 写 EOI 时，向量在位图里才退出（`lapic.c` 的 `kvm_ioapic_send_eoi`）。位图是从 GSI 路由表里扫出来的：

```c
/* arch/x86/kvm/irq_comm.c */
void kvm_scan_ioapic_routes(struct kvm_vcpu *vcpu,
                            ulong *ioapic_handled_vectors)
{
    ...
    nr_ioapic_pins = min_t(u32, table->nr_rt_entries,
                           kvm->arch.nr_reserved_ioapic_pins);
    for (i = 0; i < nr_ioapic_pins; ++i) {
        hlist_for_each_entry(entry, &table->map[i], link) {
            if (entry->type != KVM_IRQ_ROUTING_MSI)
                continue;
            kvm_set_msi_irq(vcpu->kvm, entry, &irq);
            if (irq.trig_mode && (kvm_apic_match_dest(vcpu, ...) || ...))
                __set_bit(irq.vector, ioapic_handled_vectors);
        }
    }
}
```

条件是：GSI 编号小于 `args[0]`（`nr_reserved_ioapic_pins`），路由类型是 MSI，消息的 trigger 位是 level，目标包含这个 vCPU。也就是说，**用户态 IOAPIC 必须把自己的 24 条 RTE 翻译成 MSI 路由，用 `KVM_SET_GSI_ROUTING` 登记进 KVM**。投递本身仍然可以走 `KVM_SIGNAL_MSI`，路由表在这里的唯一用途是告诉 KVM“哪些向量的 EOI 要通知我”。

![RTE 路由镜像与每个 vCPU 的 EOI 位图](./assets/images/routing-mirror.svg)

`KVM_SIGNAL_MSI` 是一次投递，`KVM_SET_GSI_ROUTING` 是配置同步；在这里两者各司其职。登记路由不会自动产生一次中断。

漏掉这一步的现象很典型：level 中断第一次能送到，Remote IRR 置位，EOI 不退出，Remote IRR 永远不清，这根线从此再也没有中断。`tests/mutants/split-irqchip.py` 里的 `route-not-synced` 变异体就是删掉镜像，AHCI 的 level 中断用例会挡下它。

镜像有两个细节：

- **不看 mask 位**。guest 可能在中断送达之后、EOI 之前屏蔽 RTE：Linux 的 `ioapic_ack_level` 遇到亲和性正在迁移时，先由 `ioapic_prepare_move` 屏蔽引脚，再 `apic_eoi()`。如果屏蔽时把路由也撤掉，这个 EOI 就不退出了，Remote IRR 卡住。路由里不带 mask，被屏蔽的 level 引脚多出来的 EOI 退出无害。
- **只在翻译结果变了时提交**。`KVM_SET_GSI_ROUTING` 每次都替换整张表，内核里要等一次 SRCU 宽限期，开销不小。guest 改 RTE 时大量是只翻 mask 位（Linux 的 `mask_ioapic_irq` / `unmask_ioapic_irq`），这些不改变翻译结果，跳过：

```c
static void ioapic_rte_changed(void *opaque, int pin)
{
    struct split_irqchip *s = opaque;
    struct kvm_irq_routing_entry e;

    route_entry(s, pin, &e);
    if (!memcmp(&e, &s->routes[pin], sizeof(e)))
        return;
    s->routes[pin] = e;
    routes_commit(s);
}
```

一次默认启动里 guest 对 IOAPIC 的 MMIO 写有 931 次（RTE 是 64 位的，分高低两半各访问一次，每次都是先写 IOREGSEL 选寄存器、再读写 IOWIN），真正提交路由的只有一百多次（`info irqchip` 的 `route updates`）。

## 四、8259A：中断窗口与 INTA

PIC 和 IOAPIC 的区别在于，PIC 首先拉高 INT，直到 CPU 确认中断时才给出 vector。

### 4.1 `KVM_INTERRUPT` 与接收就绪协议

8259A 的输出是一根 INT 线，接到 BSP 的 LINT0，LAPIC 把 LVT0 编成 ExtINT 时，CPU 会发 INTA 周期向 8259A 要向量。split 模式下 LAPIC 在内核、8259A 在用户态，KVM 给的通道是 vCPU 级的 `KVM_INTERRUPT`：

```c
/* arch/x86/kvm/x86.c */
static int kvm_vcpu_ioctl_interrupt(struct kvm_vcpu *vcpu,
                                    struct kvm_interrupt *irq)
{
    ...
    /* With in-kernel LAPIC, we only use this to inject EXTINT, so
     * fail for in-kernel 8259. */
    if (pic_in_kernel(vcpu->kvm))
        return -ENXIO;

    if (vcpu->arch.pending_external_vector != -1)
        return -EEXIST;

    vcpu->arch.pending_external_vector = irq->irq;
    kvm_make_request(KVM_REQ_EVENT, vcpu);
    return 0;
}
```

参数是一个已经确定的向量，KVM 把它放进唯一的槽位 `pending_external_vector`，等 LAPIC 接受 ExtINT 时注入。VMM 交出向量之前要先完成 INTA：问 8259A 要向量，8259A 同时把 IRR 位转到 ISR。

这带来一个时机问题：INTA 做早了，guest 这时 IF=0 或者正在改 PIC，向量在槽位里放着，PIC 那边却已经认为“交给 CPU 了”。更重要的是，等待期间可能出现优先级更高的 IRQ，或者 PIC 的屏蔽、优先级配置发生变化。

**INT 只是存在可服务请求的信号；真正的 vector 应在 INTA 时按当时的状态确定。**

KVM 的回答是 `kvm_run->ready_for_interrupt_injection`，每次 `KVM_RUN` 返回时更新：

```c
static int kvm_vcpu_ready_for_interrupt_injection(struct kvm_vcpu *vcpu)
{
    return (kvm_arch_interrupt_allowed(vcpu) &&     /* IF=1，没有中断影子 */
            kvm_cpu_accept_dm_intr(vcpu) &&         /* 槽位空，LVT0 收 ExtINT */
            !kvm_event_needs_reinjection(vcpu) &&
            !kvm_is_exception_pending(vcpu));
}
```

它为 1 时，表示 KVM 在这次返回时判断可以接收外部中断。mini-vmm 据此执行 INTA、提交 vector，再进入 KVM_RUN；不是对未来任意并发事件或实际完成注入的无条件保证。为 0 时，VMM 置 `request_interrupt_window = 1`，KVM 在 guest 能接受中断的那一刻以 `KVM_EXIT_IRQ_WINDOW_OPEN` 返回，VMM 再试一次。

![PIC 与 KVM 的状态归属及中断窗口协议](./assets/images/pic-window.svg)

这相当于由 KVM 提供就绪通知，由 VMM 执行 INTA，并没有专门的 `KVM_EXIT_INTA`。与提前确定 vector 再等待 CPU 的普通 LAPIC 中断不同，PIC 的请求在窗口未打开时仍留在 PIC 内。

mini-vmm 把这段逻辑放在 vCPU 0 每次进 `KVM_RUN` 之前（`split_irqchip_pre_run`）：

```c
if (!__atomic_load_n(&s->pic_int, __ATOMIC_SEQ_CST)) {
    run->request_interrupt_window = 0;
    return VMM_OK;
}
if (!run->ready_for_interrupt_injection) {
    run->request_interrupt_window = 1;
    return VMM_OK;
}
pthread_mutex_lock(&s->lock);
...
irq.irq = i8259_inta(&s->pic);
ioctl(vcpu->fd, KVM_INTERRUPT, &irq);
...
pending = s->pic.int_out;
pthread_mutex_unlock(&s->lock);
run->request_interrupt_window = pending ? 1 : 0;
```

几个点：

- **只送 vCPU 0**。Linux 只在 BSP 上把 LVT0 编成未屏蔽的 ExtINT（`arch/x86/kernel/apic/apic.c` 的 `setup_local_APIC` 里 `!cpu` 的条件），AP 的 LINT0 一直屏蔽，送过去 `kvm_apic_accept_pic_intr` 也不收。
- **INT 拉高时要踢 vCPU 0**。vCPU 0 可能睡在 guest 的 `HLT` 里，KVM 不会自己醒来，因为它不知道用户态的 PIC 有中断。`pic_int_changed` 回调在 INT 上升时调 monitor 里程碑引入的 `vcpu_kick`（`immediate_exit` 加 `SIGUSR1`），vCPU 0 回到 run loop 顶部就会走上面的逻辑。
- **注入之后还有别的 IRQ 在等，就再请求窗口**。槽位只有一个，第二个向量要等第一个被 guest 接受。
- **`KVM_INTERRUPT` 失败要报错**。`EEXIST` 意味着就绪标志和 KVM 状态不一致，继续下去这个向量就丢了。日志带向量和 errno。

`ready_for_interrupt_injection` 的值在 `immediate_exit` 和被信号打断返回时也会更新（`post_kvm_run_save` 在 `KVM_RUN` 所有出口都调），所以 vCPU 被踢出来之后看到的值是新的。

`immediate_exit` 是 KVM_RUN 入口检查的共享字段，不是硬件 VMEXIT 控制位；单独设置它不能唤醒正在运行或阻塞的 vCPU。信号用于打断当前执行，VMM 按自己的 run loop 协议消费并清除 `immediate_exit`。这里仅解释接口职责，不展开 kick 与清零的并发证明。

### 4.2 硬件背景：SVM 的 V_IRQ 与中断窗口

`request_interrupt_window` 是 KVM 对 VMM 提供的接口，不等于某个特定 CPU 的硬件控制位。AMD SVM 和 Intel VMX 可以用不同方式实现它。

在 AMD SVM 中，VMCB 的 `V_IRQ` 表示存在待投递的虚拟中断，`V_INTR_VECTOR` 指定 vector，`V_INTR_PRIO` 指定优先级，`V_TPR` / `V_IGN_TPR` 参与优先级限制。正常的虚拟中断机制可以由硬件等待 IF、中断影子等接收条件满足后投递指定中断，而不必先为这个窗口退出到 KVM。`INTERCEPT_VINTR` 则改变满足条件时的行为：产生 VMEXIT 而不是投递这个虚拟中断。

| `V_IRQ` | `INTERCEPT_VINTR` | 在普通 SVM 虚拟中断机制下的行为 |
|---|---|---|
| 0 | 0 或 1 | 没有这个待投递的虚拟中断，不因它触发 VINTR |
| 1 | 0 | 接收条件满足后，硬件可直接投递指定 vector |
| 1 | 1 | 接收条件满足后，产生 VINTR VMEXIT |

这两个维度分别是事件存在和事件拦截。只设计一个专用窗口退出 bit 也可以，Intel VMX 的 interrupt-window exiting 就是类似的专用机制。KVM 在普通非嵌套 SVM 软件注入路径中，用 dummy V_IRQ 配合 VINTR intercept 探测中断窗口；真正的中断则通过 EVENTINJ 在 VM Entry 时注入。dummy 的 vector 不是 PIC 真正的 vector。

![SVM 的虚拟中断、窗口拦截与真正的中断注入](./assets/images/svm-window.svg)

为什么不用 V_IRQ 统一注入？V_IRQ 只有一个待投递 vector，并不是完整 LAPIC，不能代替 IRR/ISR 等状态和多中断仲裁。2009 年 Gleb Natapov 的 [KVM: SVM: Coalesce userspace/kernel irqchip interrupt injection logic](https://www.mail-archive.com/kvm-commits%40vger.kernel.org/msg01527.html) 将实际注入统一到 EVENTINJ，明确说明这样能避免选定中断被延迟；VINT 则用于窗口检测。这是 KVM 的实现选择，不能据此推断 V_IRQ 自动投递在所有场景都更慢。

| 机制 | 解决的问题 |
|---|---|
| EVENTINJ | Hypervisor 选定事件，安排在 VM Entry 时注入 |
| V_IRQ | 硬件等待条件满足，再投递单个指定中断（未拦截时） |
| AVIC | 硬件参与虚拟 APIC 状态管理、评估和投递 |
| AVIC + 支持的 IOMMU 中断重映射 | 在适用设备和配置下，进一步减少 Hypervisor 参与 |

AVIC 扩大了硬件加速范围，但不等同于把所有设备中断都直接交给硬件。这里不讨论 AVIC 的实现或具体性能。相关代码是 `arch/x86/kvm/svm/svm.c` 的 `svm_set_vintr`、`svm_enable_irq_window`、`svm_inject_irq`。

## 五、工程集成：共享状态、端口写与复位

下面回到接线层如何把这些模型集成进现有 VMM。

### 5.1 一把最内层的锁

三颗芯片共用 `split_irqchip.lock`，而不是挂在 VMM 已有的 `vm->io_lock` 下。原因是串口：它在 I/O 线程上收到 host stdin 的字符时，只持自己的 `serial8250.lock` 就拉中断线，不一定持 `io_lock`。kernel irqchip 下这没问题，线的另一头是 `KVM_IRQ_LINE`，内核自己加锁；芯片搬到用户态后要是靠 `io_lock` 保护，这条路径就没有锁。所以顺序是：

```text
vm->io_lock → 设备自己的锁（serial8250.lock）→ split_irqchip.lock → KVM ioctl
```

`split_irqchip.lock` 是最内层的，持它时调用的 `KVM_SIGNAL_MSI`、`KVM_SET_GSI_ROUTING`、`KVM_INTERRUPT` 都不会回头拿 VMM 的锁。PIO/MMIO 分发进来时已经持着 `io_lock`，包装层 `port_read` / `port_write` 再拿 `split_irqchip.lock` 调芯片回调，顺序符合上面的约定。

PIC 的 INT 输出 `pic_int` 是个例外：vCPU 0 每次进 `KVM_RUN` 之前都要看它，拿锁太贵，所以它在持锁时原子地写，vCPU 0 不拿锁原子地读，为 1 时才拿锁做 INTA，拿到锁后再确认一次 INT 还在。

### 5.2 写端口之后的善后

包装层除了加锁，还要在某些写之后做点事，用 `enum split_port_kind` 区分：

| 端口 | 写之后 |
|---|---|
| PIT `0x40`–`0x43`、`0x61` | 重算通道 0 的下一个上升沿，重设 timerfd；写通道 0 计数前先清补发积压 |
| PIC 主片 `0x20`/`0x21` | 看 IRQ0 的 ISR 位是否被清（补发的确认）、IMR 位是否解除（清积压） |
| IOAPIC | 看 pin 0 的 mask 是否解除（清积压） |

后两行是 tick 补发策略的输入：确认了一个 tick 才补下一个，解除屏蔽时把欠的清掉。

### 5.3 复位

整机复位在 kernel irqchip 下靠 `KVM_SET_IRQCHIP` 把内核芯片写回上电状态。split 模式下内核里没有这些芯片，`reset.c` 跳过这一步，改由 `split_irqchip_attach` 登记的复位回调把三颗芯片复位、按复位后的 RTE 重新提交 24 条路由、停掉 PIT 定时器、清补发积压。这个回调要排在所有设备的复位回调之前：复位时设备会把自己的中断线拉低，芯片要先回到“所有引脚都是低”的状态，否则设备的拉低在旧状态上被当成一个下降沿处理。

## 六、一次 split 启动

### 6.1 Guest 看到的

```bash
./build/vmm --mode linux --mem 256M --kernel-irqchip split \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

`/proc/interrupts` 和 kernel irqchip 下长得一样，芯片名都是 `IO-APIC`，guest 分不出 IOAPIC 是谁模拟的：

```text
           CPU0
  0:        255   IO-APIC   0-edge      timer
  1:          9   IO-APIC   1-edge      i8042
  4:         67   IO-APIC   4-edge      ttyS0
  9:          0   IO-APIC   9-fasteoi   acpi
```

### 6.2 VMM 看到的

monitor 的 `info irqchip` 把芯片的计数器打出来（启动完成后）：

```text
  split irqchip: LAPIC in KVM, PIC + IOAPIC + PIT in user space
  pit: reinject on, ticks 283, irqs 279, coalesced 0, acks 276, backlog 0, dropped 4
  kvm: extint injected 0, ioapic eoi exits 280, route updates 117
  pic acked: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0
  ioapic delivered: 276 0 0 0 320 0 0 0 0 0 0 0 0 0 0 0 0 4 0 0 0 0 0 0
```

几个数可以对上 guest 的行为：

- `pic acked` 全是 0，`extint injected` 是 0：Linux 默认从一开始就走 IOAPIC，PIC 被初始化后全部屏蔽，一次 INTA 都没有。加 `noapic` 启动时这两个数才会涨。
- `ioapic delivered` 的 pin 0 是 276，接近 PIT 的 tick 数：LAPIC 定时器接手之前，时钟中断都是 PIT 经 IOAPIC pin 0 送的。pin 4 是串口。
- `ioapic eoi exits` 280，几乎全是 pin 0 的：默认 `--pit-reinject on`，要靠 EOI 知道 tick 被处理了，所以 pin 0 的路由被标成 level，它的 EOI 要退出。

## 七、代价：两种模式的 exit 对比

同一个 guest 内核和 initramfs，1 个 vCPU、256M 内存，启动到 shell 后 `poweroff -f`，`--exit-stats` 收集用户态 exit，KVM 的 `exits`、`io_exits` 来自它自己的统计文件。每种配置跑多次，数字在几十以内波动，表里取一次有代表性的：

| 配置 | 用户态 exit 合计 | 其中 IO | MMIO | IOAPIC_EOI | KVM `io_exits` | KVM `exits` | guest 启动耗时 |
|---|---|---|---|---|---|---|---|
| 默认启动，内核 irqchip | 38337 | 38337 | 0 | 0 | 38452 | 42282 | 1.13 s |
| 默认启动，split | 39951 | 38456 | 1212 | 281 | 38456 | 42067 | 1.15 s |
| `no-kvmclock`，内核 irqchip | 38643 | 38643 | 0 | 0 | 46545 | 50542 | — |
| `no-kvmclock`，split | 44038 | 42510 | 1212 | 314 | 42510 | 46292 | — |

先区分两个统计层次：硬件 VMEXIT 只表示 Guest 退出到 Host KVM；`KVM_RUN` 返回用户态则表示处理还要交给 VMM。Guest 访问 IOAPIC 时，两种模式均可触发硬件退出，但只有 split 需要把这次寄存器访问交给用户态。

![两种模式的 VMEXIT 与 KVM_RUN 返回边界](./assets/images/exit-boundary.svg)

先看默认启动的两行。

- **VM exit 的总数几乎不变。** 内核 irqchip 下 guest 访问 IOAPIC 一样会退出，只是 KVM 在内核里就模拟掉了，算在 `exits` 里而不算用户态 exit。split 把这些处理挪到了用户态，硬件 exit 总数没有明显增加。
- **多出来的是一千六百次左右的用户态往返。** 1212 次 IOAPIC MMIO（281 次读、931 次写）、281 次 EOI 退出，再加 PIC 和 PIT 端口一百二十次左右（`pic-master` 16 读 46 写、`pic-slave` 16 读 35 写、`pit` 6 写）。内核 irqchip 那一行 `io_exits` 比用户态 IO 多出的 115 次，就是同一批 PIC、PIT 访问在内核里处理掉的。
- **差别只占百分之四，启动耗时看不出来。** 这些访问集中在驱动初始化和 LAPIC 定时器接手之前的 PIT tick 上；guest 进入稳态后这些芯片的寄存器访问通常较少，但 level INTx 仍可能持续产生 EOI 退出。

`no-kvmclock` 的两行差得多，原因是 TSC 校准。没有 kvmclock 时 Linux 用 PIT 通道 2 校准 TSC，在一个 10 ms 的窗口里不停地读端口 `0x61` 看 OUT2 有没有翻转，一共三轮。内核 irqchip 下这些读由 KVM 的 PIT 在内核里回答（`io_exits` 比用户态 IO 多出八千次左右）；split 下每一次都回到 VMM，`nmisc` 一行有三千八百次左右的读。反直觉的是，用户态 PIT 读得更慢，校准反而更容易成功。

## 八、验证：让测试经过真正需要验证的路径

若 AHCI 使用 MSI，中断可直接走 MSI 消息路径，测试便可能绕过 IOAPIC Remote IRR 的握手。`pci=nomsi` 的意义是强制受测设备走 level-triggered INTx，使结果和目标路径相关，而不仅仅是验证 Linux 能启动。

- **两种模式下现有 e2e 全部通过。** `tests/vmm_irqchip.sh` 是 `build/vmm` 的包装，`IRQCHIP=split` 时给每个 `--mode linux` 的命令行加上 `--kernel-irqchip split`。`IRQCHIP=split make test` 跑全部套件，包括装在 AHCI 盘上的 Arch Linux 发行版启动。
- **split-irqchip 套件** 的主启动用例挂一块 AHCI 盘并加 `pci=nomsi`，让 AHCI 走 level 的 INTx（`IO-APIC 17-fasteoi`）。判据：guest 的 AHCI 中断计数大于 1、没有 `qc timeout`；`info irqchip` 的 EOI 退出数不小于 AHCI 中断数，pin 17 的投递数不小于 AHCI 中断数。对于这条受测的 level 路径，Remote IRR 必须得到清除才能持续投递；这条判据能挡住漏掉镜像的错误实现。单看总 EOI 次数或启动成功并不能证明所有 pin 的 EOI 都正确。kernel 模式下同一个用例要求 exit-stats 里没有 `IOAPIC_EOI` 和 `pic-master`，证明那边确实没有走用户态。
- **变异测试。** `tests/mutants/split-irqchip.py` 里接线层的变异体：`route-not-synced`（RTE 改了不同步路由）、`eoi-exit-ignored`（收到 EOI 退出不处理），都被上面的断言挡下。

## 九、最难或最反直觉的地方

**EOI 退出是从路由表推出来的。** API 文档说明保留路由与 EOI 通知的关系；具体如何从路由计算每个 vCPU 的位图，则要看实现。答案在 `kvm_scan_ioapic_routes`：它读的是 VMM 登记的 GSI 路由。路由表本来是用来投递中断的，split 模式下 VMM 投递走 `KVM_SIGNAL_MSI` 用不上它，但不登记就没有 EOI。API 文档描述了保留路由与 EOI 的契约，位图扫描及其具体匹配条件则体现在代码里。

**“能注入”的判断属于 KVM。** 第一反应是“PIC 有中断就调 `KVM_INTERRUPT`”。可 `KVM_INTERRUPT` 只是把向量放进一个槽位，INTA 在 VMM 这边已经做了，PIC 的 ISR 已经置上。guest 这时如果关着中断、或者 LVT0 还屏蔽着，向量就停在槽位里，而 guest 可能正在重新编程 PIC，等它开中断时收到的是一个按旧编程算出来的向量。`ready_for_interrupt_injection` 把“IF、中断影子、LVT0、槽位、待重注事件”这些只有 KVM 知道的条件合成一位，VMM 据此决定是否执行 INTA 或请求窗口。

**锁不能挂在 `io_lock` 下。** 这条看起来是实现细节，但它来自一个已有的线程模型决定（串口在 I/O 线程上不拿 `io_lock`）。新子系统要先查清所有调用方持什么锁，再决定自己的锁放在哪一层。

## 十、限制

- ExtINT 只送 vCPU 0。Linux 只在 BSP 上开 LINT0，对现有 guest 足够；guest 如果在 AP 上也开了 ExtINT，PIC 的中断仍然只去 BSP。
- 没有 Interrupt Source Override，ISA IRQ 与 IOAPIC 引脚恒等映射。
- 路由表只登记 IOAPIC 的 24 条。MSI 设备仍然各自用 `KVM_SIGNAL_MSI` 投递，不进路由表；以后上 irqfd 时，MSI 路由要从 GSI 24（第 25 条）开始排，不能占用前 24 条。
- split 模式没有 `KVM_GET_IRQCHIP` 可用，monitor 只能看计数器，不能导出完整的芯片状态；snapshot 里程碑要自己序列化三颗芯片。

## 附录 A：本文引用的规范与源码

**规范**

- Linux `Documentation/virt/kvm/api.rst`：`KVM_CAP_SPLIT_IRQCHIP`（7.4 节）、`KVM_INTERRUPT`、`KVM_SIGNAL_MSI`、`KVM_SET_GSI_ROUTING`、`KVM_EXIT_IOAPIC_EOI`、`ready_for_interrupt_injection` / `request_interrupt_window`
- `linux/kvm.h`：`struct kvm_enable_cap`、`struct kvm_msi`、`struct kvm_irq_routing_entry`、`struct kvm_interrupt`

**Linux（guest）**

- `arch/x86/kernel/apic/apic.c`：`setup_local_APIC`（只在 BSP 上开 ExtINT）

**Linux（host KVM）**

- `arch/x86/kvm/irq_comm.c`：`kvm_scan_ioapic_routes`、`kvm_set_msi_irq`、`kvm_arch_post_irq_routing_update`
- `arch/x86/kvm/x86.c`：`kvm_vcpu_ioctl_interrupt`、`kvm_vcpu_ready_for_interrupt_injection`、`post_kvm_run_save`
- `arch/x86/kvm/lapic.c`：`kvm_ioapic_send_eoi`、`kvm_apic_accept_pic_intr`
- `arch/x86/kvm/irq.c`：`kvm_cpu_has_extint`

**mini-vmm**

- `include/devices/platform/split_irqchip.h`、`src/devices/platform/split_irqchip.c`：接线、加锁、四条通道
- `src/devices/platform/irqchip.c`：`irqchip_set_irq` 在两种模式间分派
- `src/vm.c`：`vcpu_run_loop` 里的 `split_irqchip_pre_run`，`KVM_EXIT_IRQ_WINDOW_OPEN` / `KVM_EXIT_IOAPIC_EOI` 的处理
- `src/reset.c`：split 模式跳过 `KVM_SET_IRQCHIP`
- `tests/e2e/split-irqchip.py`、`tests/vmm_irqchip.sh`、`tests/mutants/split-irqchip.py`

**补充讨论的参考**

- [KVM API 文档](https://docs.kernel.org/virt/kvm/api.html)。
- [2009 年 SVM 注入逻辑重构](https://www.mail-archive.com/kvm-commits%40vger.kernel.org/msg01527.html)。



