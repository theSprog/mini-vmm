# 从零入门虚拟化：VirtIO 原理篇

VMM 能运行 Guest、模拟 MMIO 和中断之后，我们不急着读 VirtIO 的寄存器手册，而是从一个更基本的问题出发：如果让我们给 MiniVMM 设计一套 I/O 设备接口，它应该长什么样？

我们会先把一套可以工作的协议设计出来，再逐步解决资源管理、并发、通知、兼容性和设备生命周期的问题。最后回到 Linux 和 QEMU，看看真实的 VirtIO 实现如何兑现这些设计。

本文以 **VirtIO 1.3、modern PCI transport、普通 split virtqueue** 为主线，选择 `virtio-rng-pci` 作为观察对象：随机数设备只有一条队列，业务语义简单，没有设备专属的功能位与配置字段。除非另有说明，讨论中的 Device 是 QEMU 软件设备，地址转换假设没有虚拟 IOMMU，队列不使用 `IN_ORDER` 等改变完成项处理方式的可选机制。

## 一、先不谈 VirtIO：如何给 Guest 提供随机数？

Guest 需要 64 字节随机数，Host 有能力产生它们。最简单的办法是模拟一个 MMIO 数据寄存器，Guest 每读一次，VMM 返回 4 字节。

这样完全能工作。不过，假定每次 MMIO 读取都导致 VM exit 并返回 VMM，那么取 64 字节就要经历 16 次这样的往返。

![寄存器传输与共享内存传输](./assets/images/io-path.svg)

现实中的 e1000、AHCI 等传统设备早已使用 DMA 和描述符队列，并不是 VirtIO 发明了这种思路。但模拟真实设备还得遵守芯片本来的寄存器协议、EEPROM 时序、PHY 自协商、中断原因寄存器读清零以及各种硬件特性。即便这些行为对虚拟机没有价值，VMM 也可能为了兼容现成驱动而不得不模拟它们。

既然可以为虚拟机定义新的设备接口，为什么不利用一个现成的事实：**VMM 本来就能够访问 Guest 的内存。**

Guest 分配一块 64 字节缓冲区，把它的地址和长度告诉 VMM；VMM 直接写入数据，再通知 Guest。这一次实际的数据搬运不必经过 MMIO 寄存器。寄存器只负责控制，内存负责传输。

这种设计也适用于磁盘、网络、控制台、气球内存等设备。它们提供的服务不同，但「如何描述内存、如何提交请求、如何通知完成」是共通的。VirtIO 的价值就是将这些公共机制规范化，而不要求 Guest 驱动理解每种 VMM 私有的协议。

## 二、如何描述一个请求？

### 2.1 从一个缓冲区到 Descriptor

如果只告诉设备一个地址，它不知道缓冲区多大，更不知道应该读它还是写它。我们至少需要三个字段：`addr`、`len`、`flags`。

但是一次磁盘读请求可能涉及三块不连续的内存：请求头、数据缓冲区和状态字节。我们不希望为了构造连续内存而额外复制数据，于是再增加一个 `next` 字段，把多个缓冲区串起来。

这就得到了 Linux `include/uapi/linux/virtio_ring.h` 中的 split ring 描述符：

```c
struct vring_desc {
    __virtio64 addr;
    __virtio32 len;
    __virtio16 flags;
    __virtio16 next;
};
```

每项 16 字节。常用的 flag 是 `VRING_DESC_F_NEXT`（1）、`VRING_DESC_F_WRITE`（2）、`VRING_DESC_F_INDIRECT`（4）。`WRITE` 是从**设备**视角出发的：设备读请求头、写数据区；对于随机数设备，Guest 想读随机数，因此描述符反而带 `WRITE`。

### 2.2 为什么是一张 Table？

假定我们给一条队列准备 8 个描述符：

```c
struct vring_desc desc[8];
```

这是普通数组，不是 ring。我们可以用任意空闲的元素，例如 2、5、0，把 `next` 设置为数组下标。设备从 2 出发，沿 `NEXT` 指示的链找到 5 和 0。

![用数组实现的描述符链](./assets/images/descriptor-chain.svg)

链的末尾由 `NEXT` 位是否设置决定，而不是 `next` 是否为 0。0 本身就是一个有效的描述符编号。没有 `NEXT` 时，即使 `next` 仍保留旧值也不应跟随。普通描述符链中，设备可读的段在设备可写的段之前。

`INDIRECT` 是另一种形式：一个主表描述符可以引用单独的间接描述符表，从而减少主表占用。它需要先协商对应的功能位，本文先不展开。

## 三、如果不想等上一个请求完成呢？

### 3.1 请求队列与完成队列

让 Guest 一次只提交一个请求，等待 VMM 完成后再提交下一个，吞吐量通常不理想。我们需要支持多个未完成请求。

可以让 Guest 把准备好的描述符链头部排进一个 FIFO 队列，VMM 依次取走。设备完成后，再把完成信息写进另一条队列，让 Guest 知道哪些请求已经归还。

这就是 **Available Ring** 与 **Used Ring**。从 Client/Server 的视角看，Guest 是提交工作的 Client，设备后端是 Server；avail 类似 Request Queue，used 类似 Completion Queue。后者存放的是完成信息，而不是实际 response payload。

![Split virtqueue 的三块结构](./assets/images/split-architecture.svg)

假设磁盘请求 A 使用 2→5→0 三个描述符，请求 B 使用 3→7，请求 C 只使用 6。avail ring 只需写入 `[2, 3, 6]`。设备完成 A 时，在 used ring 记录 `id=2` 及实际写入的字节数。具体的请求头、数据和状态仍在描述符指向的缓冲区里。

### 3.2 是否真的需要独立的 Descriptor Table？

一个请求不论包含多少描述符，在 avail 中都只占一个 slot。不过这并没有让描述符的空间开销消失，只是将它转移到了独立的表中。

完全可以设计另一种协议：把描述符直接排进环形队列，用 `NEXT` 标识相邻段是否属于同一个请求。它少了一层索引，却需要处理描述符位置、环的复用及请求完成顺序之间的关系。

![Split 和 Packed 的设计取舍](./assets/images/split-packed.svg)

如果 A 请求很慢，B、C 已经完成，split 可以回收 B、C 的描述符并立即用它们构造新的请求；一个朴素的连续 FIFO 描述符环则可能受到前面未完成请求的阻碍。VirtIO 1.1 引入的 Packed Virtqueue 确实将描述符放进同一个环，但它并非这个朴素 FIFO 的简单实现：它有自己的可用/已用状态、回绕计数和 Buffer ID，能够支持乱序完成。不能把朴素 FIFO 的限制直接套到 Packed 上。

两种格式说明了一个设计事实：**如何描述一个请求，与如何管理未完成的请求，是两个问题。** 采用独立表是 Split 的选择，不是实现 VirtIO 的必要条件。

### 3.3 Split 的实际结构

在理解三个角色之后，再看结构就容易了。以下以 Linux UAPI 定义为基础，省略与本文无关的辅助声明：

```c
struct vring_avail {
    __virtio16 flags;
    __virtio16 idx;
    __virtio16 ring[];  /* N 个描述符链头下标 */
    /* 尾部还有 used_event */
};

struct vring_used_elem {
    __virtio32 id;     /* 完成的描述符链头 */
    __virtio32 len;    /* 设备写入的字节数 */
};

struct vring_used {
    __virtio16 flags;
    __virtio16 idx;
    struct vring_used_elem ring[]; /* N 项 */
    /* 尾部还有 avail_event */
};
```

描述符表、avail 和 used 都在 Guest 内存中，由驱动分配。对于一条队列，avail 由驱动一侧生产，used 由设备一侧生产。这个单写者约束减少了跨端同步的复杂度，但不代表驱动内部多个 CPU 可以无锁地同时向同一条队列提交请求；同一侧的并发仍需调用者或实现负责串行化。

## 四、队列怎样不断复用？

### 4.1 四个 index：没有消失的 head 和 tail

为什么两个 ring 的共享结构里都只有 `idx`，却没有同时保存 head 和 tail？因为共享的 `idx` 只负责发布生产进度，消费者可以在自己的私有状态中记录消费进度。

| 变量 | 维护者 | 存放位置 | 含义 |
|---|---|---|---|
| `avail.idx` | Guest | 共享内存 | 累计提交的请求数（模 2¹⁶） |
| `last_avail_idx` | Device | 后端私有状态 | 累计取走的请求数 |
| `used.idx` | Device | 共享内存 | 累计发布的完成项数 |
| `last_used_idx` | Guest | 驱动私有状态 | 累计回收的请求数 |

Linux 的 `drivers/virtio/virtio_ring.c` 有 `last_used_idx`；Host 内核的 vhost 后端也会维护 `last_avail_idx`。所以这些变量属于 Guest 还是 Host，并不是由「内核/用户态」决定的，而是由代码扮演 Driver 还是 Device 决定的。

### 4.2 第一次怎样找空闲的描述符？

设备不会替驱动分配描述符。Linux 的 split ring 实现使用 Free List，而不是每次遍历整张描述符表。

驱动维护 `free_head`、空闲数量 `vq->vq.num_free` 以及私有的 `vq->split.desc_extra[]`。其中 `desc_extra[i].next` 是驱动自身的管理信息，与设备能读到的共享 `desc[i].next` 要区分开来。

初始化时，Free List 是 `0→1→2→…→7`。A 需要三个描述符，直接从头部摘下 0、1、2，将 `free_head` 移到 3；B 再摘下 3、4，剩下 5、6、7。分配一个描述符是 O(1)，构造 k 项普通描述符链需要 O(k) 的工作。

### 4.3 一次真正包含复用的完整流转

我们刻意不采用永远顺序完成的例子。假设 A 需要三个描述符，B 需要两个，但 B 比 A 更早完成。

![请求 A、B 以及新请求 C 的资源循环](./assets/images/lifecycle-reuse.svg)

| 阶段 | avail.idx | last_avail_idx | used.idx | last_used_idx | Free List |
|---|---:|---:|---:|---:|---|
| 初始 | 0 | 0 | 0 | 0 | 0→1→2→3→4→5→6→7 |
| 提交 A：`avail[0]=0` | 1 | 0 | 0 | 0 | 3→4→5→6→7 |
| 提交 B：`avail[1]=3` | 2 | 0 | 0 | 0 | 5→6→7 |
| Device 取走 A、B | 2 | 2 | 0 | 0 | 5→6→7 |
| B 完成：`used[0].id=3` | 2 | 2 | 1 | 0 | 5→6→7 |
| Guest 回收 B | 2 | 2 | 1 | 1 | 3→4→5→6→7 |
| 提交 C：`avail[2]=3` | 3 | 2 | 1 | 1 | 5→6→7 |

表里的 index 是逻辑上的一致快照，实际并发读取不同端的变量不一定得到一致快照。

VMM 消费 avail，只是取走请求；它可能仍在异步处理，所以描述符尚不能回收。Guest 消费 used 才把描述符链还给 Free List。业务 buffer 后续由上层驱动处理，回收描述符不等同于释放 buffer。

在 Linux 的普通 split 实现中，`virtqueue_add_split()` 分配描述符，`detach_buf_split()` 在完成后回收。回收采用头插：

```c
/* head 是待回收链头，i 是链尾；省略其他清理逻辑 */
vq->split.desc_extra[i].next = vq->free_head;
vq->free_head = head;
```

![Free List 的头插回收](./assets/images/free-list.svg)

头插不必另外维护 `free_tail`。找到链尾之后，拼接只需两处修改；完整回收仍需要遍历相关描述符、解除映射等。最近用过的项也可能具有更好的缓存局部性，但这只是合理的工程推断，不是已考证的作者动机。空闲项没有先来后到的要求，这个资源池自然可以采用 LIFO。

最后，B 和 C 使用了相同的描述符编号 3、4，却位于不同的 avail slot。旧的 avail、used 内容不必清零：只要消费进度已经越过它们，它们就不再是有效条目。

### 4.4 为什么不同 ring 的 index 可以相减？

它们不是数组位置，而是同一批请求在不同阶段的累计数量。假定提交了 10 个，设备取走了 8 个，完成了 5 个，Guest 回收了 3 个：

![四个计数器与三个未完成阶段](./assets/images/index-accounting.svg)

```c
/* 用一致的逻辑快照计算；所有差值均按 u16 取模 */
u16 waiting    = (u16)(avail_idx - last_avail_idx); // 2
u16 processing = (u16)(last_avail_idx - used_idx);  // 3
u16 completed  = (u16)(used_idx - last_used_idx);   // 2
u16 outstanding = (u16)(avail_idx - last_used_idx); // 7
```

即使乱序完成，数量关系也仍然成立：完成队列记录具体的描述符头，计数器只表示数量。`outstanding` 在这里指已提交但还没有被 Guest 回收的请求，包含已完成但未回收的部分。Device 未必能直接读取 Guest 的私有消费进度，反之亦然。这些差值不是建议双方直接跨端读取私有变量，而是帮助我们推导资源不变量。

### 4.5 如果 index 先回绕了呢？

假设队列有 32 个 slot。`idx` 可以等于 38，此时下一次生产使用 `38 % 32 = 6`。它不会到 31 就归零，而是在 16 位计数器的 65535 处自然回绕。

真正值得检查的是跨越边界的情况。假设四个计数器起初都等于 65534，Guest 提交 4 项，VMM 尚未处理任何一项。

![跨越 65535 的四个请求](./assets/images/index-wrap.svg)

```c
u16 avail_idx = 2;
u16 last_used_idx = 65534;

int wrong = avail_idx - last_used_idx;             // -65532
u16 outstanding = (u16)(avail_idx - last_used_idx); // 4
```

在常见 Linux 平台上，两个 `u16` 会先发生整数提升，直接相减可能得到负的 `int`。转换回 `u16` 后，结果按模 65536 计算，因此 `-65532 + 65536 = 4`。不能直接用 `idx > last_idx` 来判断有没有新工作。

但取模无法区分相差 0 和相差 65536。为什么不担心生产者绕一整圈追过消费者？因为描述符表本身就是有限的资源池：

**未回收的请求数 ≤ 已分配的主表描述符数 ≤ queue_size。**

每个未回收请求至少占用一个主表描述符，即便使用 indirect 也是如此。Split 的队列长度上限为 32768，且必须为 2 的幂，所以合法运行时不会存在 65536 个未回收请求。生产者可以刚好追上消费者的物理 slot（队列满），但不能越过它覆盖仍有效的记录。对长度为 8 的队列，生产计数 8、消费计数 0 表示满，二者均为 0 才表示空。

2 的幂还有一个好处：它整除 65536，整数回绕后，`idx % N` 仍然沿着环连续前进。Linux 的 `vring_alloc_queue_split()` 会检查队列长度，遇到非法值报 `Bad virtqueue length`。

这套证明依赖双方遵守协议。设备实现仍需检查从不可信 Guest 读取的队列状态、链和长度是否合法，不能把正常路径的不变量当作输入已经被验证的证据。

## 五、怎样让这套协议正确地工作？

之前的代码中，我们默认对方看到 `idx` 更新时，描述符和缓冲区已经准备好。但这个假设需要证明。

### 5.1 发布顺序不是观察顺序

先暂时离开 VirtIO，讨论两个 CPU。初始 `data=0, ready=0`：

```c
/* CPU 0: Publisher */
WRITE_ONCE(data, 42);
smp_wmb();
WRITE_ONCE(ready, 1);
```

`wmb()` 保证写入 data 排在发布 ready 之前。可是另一个 CPU 如果提前读取 data，随后读到 `ready=1`，仍可能拿到旧值 0。发布者约束了自己的写入，不能替接收者约束读取顺序。

![只有 wmb 时的反例以及 wmb 与 rmb 配对](./assets/images/memory-publication.svg)

```c
/* CPU 1: Receiver */
if (READ_ONCE(ready) == 1) {
    smp_rmb();
    value = READ_ONCE(data);
}
```

这里 `rmb()` 约束两次读取的观察顺序。对允许 Load→Load 重排的架构，`if` 产生的控制依赖本身并不足以替代读屏障；分支预测、推测执行可以帮助理解这种现象，但真正的正确性依据是内存模型，而不是猜测某颗 CPU 的内部执行流水线。

在消息发布模型中，`wmb()` 与 `rmb()` 是同一件事的上下半场：一个保证先准备内容再发布，一个保证先观察发布再读取内容。如果接收者没有看到新 ready，屏障不会替它等待，也不是一种强制刷新 cache 的机制。

### 5.2 回到 Virtqueue

```c
/* Driver: publish a request (pseudocode) */
desc[3].addr = buf_dma_addr;
desc[3].len = 64;
desc[3].flags = VRING_DESC_F_WRITE;
avail.ring[0] = 3;
virtio_wmb();
avail.idx = 1;
```

```c
/* Device: consume a request (pseudocode) */
if (read_avail_idx() != last_avail_idx) {
    read_barrier();
    head = avail.ring[last_avail_idx % N];
    /* Validate and read descriptor chain; then consume. */
}
```

`idx` 就是此前的 ready。反方向同样如此：Device 先写业务 buffer 和 used elem，再通过写屏障发布 `used.idx`；Guest 观察到新的 used.idx 后，以对应的读取顺序访问完成项。

![从发布到回收的所有权转移](./assets/images/ownership-publication.svg)

发布 avail 之后，驱动不得再修改设备正在使用的描述符或以不符合协议的方式访问相应缓冲区；发布 used 之后，设备不能继续使用已经归还的缓冲区。Guest 观察完成并执行回收操作后，才能把对应描述符重新分配给其他请求。这里的「所有权」是协议上的访问约束，不是 CPU 页表权限真的发生了改变。

Linux 使用 `virtio_wmb()`、`virtio_rmb()` 和 `virtio_mb()`，`weak_barriers` 为真时使用相应的轻量/SMP 或 virt 屏障路径，具体取决于架构和 transport；否则使用更强的设备访问屏障。QEMU 使用自己的内存屏障及访问辅助函数。上面的代码仅展示需要的顺序关系，并不是可直接用于真实设备的完整实现。

## 六、设备如何知道有工作？

### 6.1 从轮询到 Kick

到目前为止，双方轮询各自的生产计数器就能完成通信。可是没必要让每个消费者在没有请求时一直消耗 CPU。

我们给设备增加一个通知：Guest 发布 avail 后可以 Kick，Device 完成并发布 used 后可以发中断。通知本身不携带请求的全部内容，甚至不必携带请求数量。

![一次通知可以覆盖多个请求](./assets/images/batching.svg)

连续提交十个请求，只 Kick 一次，VMM 仍然能够根据 ring 发现这十个请求。它也可以继续消费在这一次处理期间新提交的工作。这和 NAPI 在收到中断后轮询一批包的思想很相近：**Ring 是事实，Notification 是提示。**

### 6.2 Guest 运行时，VMM 怎么还在工作？

最简单的 MiniVMM 可能只有一个 vCPU 线程：`KVM_RUN` 返回、同步处理 MMIO、再调用 `KVM_RUN`。如果设备工作也全部同步发生在这一个线程中，Guest 与这段设备逻辑确实不能同时执行。

实际 VMM 可以把设备工作交给事件循环或独立 I/O Worker。vCPU 线程处理 Kick 时唤醒后端，然后重新进入 Guest，后端可以继续工作。其他 vCPU 也可能同时运行；即使只有一个物理 CPU，线程仍可以交错调度。

![vCPU 与 I/O 后端可以并行运行](./assets/images/vcpu-worker.svg)

**VM entry 和 VM exit 针对的是单个 vCPU，不是整个 VMM。** 这也是 Virtqueue 必须考虑真正的共享内存并发的原因。

### 6.3 通知抑制与 Lost Wakeup

既然 VMM 已经在工作，Guest 为什么还要不停敲门？未协商 EVENT_IDX 时，split ring 有两个通知抑制标志：

| 标志 | 谁写 | 用途 |
|---|---|---|
| `VRING_USED_F_NO_NOTIFY`（used.flags bit 0） | Device | 建议 Guest 暂时不要 Kick |
| `VRING_AVAIL_F_NO_INTERRUPT`（avail.flags bit 0） | Driver | 建议 Device 暂时不要发完成中断 |

它们是提示，而不是硬性禁止；额外的通知必须能够被正确处理。下面只讨论 Guest→Device，反方向可以作类似分析。

假设 Device 正在 drain queue，设 `NO_NOTIFY=1`。随后它检查队列为空，准备停止工作。此时 Guest 提交新请求，读到 `NO_NOTIFY=1`，所以不发 Kick。如果 Device 接着直接睡眠，队列里明明有请求，却没有人来处理。

![错误的休眠顺序与正确的二次检查](./assets/images/lost-wakeup.svg)

正确的做法是：先恢复通知，再检查一次队列。Guest 则必须先发布请求，再决定是否 Kick。

```c
/* Device side, pseudocode */
for (;;) {
    disable_notification();
    drain_queue();
    enable_notification();
    full_barrier();
    if (queue_empty())
        break; /* May stop processing this queue. */
}
```

为什么这可以容忍 TOCTOU？如果 Guest 读到 0 后 Device 又关闭通知，只会多发一次 Kick；如果 Guest 读到 1 后 Device 恢复通知，Guest 已经发布的请求必须由 Device 的二次检查覆盖。若二次检查之后才产生新请求，生产者应该观察到通知已恢复并 Kick。底层事件投递与休眠机制也必须可靠。

注意，Guest 不能先读标志，再发布请求；否则 Device 可以在这两步之间恢复通知、二次检查并退出。此时 Guest 拿着过期标志不发 Kick，仍然会漏掉唤醒。

这不是让 `NO_NOTIFY` 永远保持不变，也不是用它做互斥。它允许状态过时，但借助协议让过时状态不会造成双方都不负责处理请求的结果。

### 6.4 为什么这里用 mb，而不是 wmb + rmb？

即使源码中的执行顺序正确，双方仍可能同时读到旧状态。设 `avail_idx=0, no_notify=1`：

```c
/* Guest */                        /* Device */
WRITE_ONCE(avail_idx, 1);          WRITE_ONCE(no_notify, 0);
smp_mb();                          smp_mb();
r0 = READ_ONCE(no_notify);         r1 = READ_ONCE(avail_idx);
```

要禁止的是 `r0==1 && r1==0`。Guest 以为不需要通知，Device 以为没有请求。

![发布协议和唤醒协议的屏障差异](./assets/images/barrier-types.svg)

| 屏障（按 API 最低语义） | R→R | W→W | R→W | W→R |
|---|---|---|---|---|
| `rmb()` | ✓ | — | — | — |
| `wmb()` | — | ✓ | — | — |
| `wmb()` + `rmb()` | ✓ | ✓ | — | — |
| `mb()` | ✓ | ✓ | ✓ | ✓ |

此处必须约束的是 Write→Read；单纯将两个窄屏障拼在一起并不保证这个顺序。这与保护描述符内容的 Write→Write/Read→Read 是不同的并发问题。

真实源码中，Linux 的 `virtqueue_kick_prepare_split()` 在读取通知抑制信息前执行 `virtio_mb(vq->weak_barriers)`；QEMU 的 `virtio_queue_split_set_notification()` 恢复通知时使用全屏障。以 QEMU virtio-net 的 `virtio_net_tx_bh()` 为例，恢复通知后会再次执行 `virtio_net_flush_tx()`；若还有工作则重新安排处理。这是具体设备路径的例子，不代表所有 VirtIO 设备采用相同的调度策略。

## 七、EVENT_IDX：已有通知抑制，为什么还要一个 Feature？

### 7.1 一个开关的局限

设 Device 已允许通知，Guest 连续提交三次请求，每次都判断是否 Kick，而设备后端尚未被调度运行。

普通 `NO_NOTIFY` 的值一直是 0，于是三次提交可能产生三次 Kick。因为关掉通知的动作需要 Device 真正运行起来。能不能在第一次通知之后，就自动抑制后续重复通知？

![开关与进度触发器的差别](./assets/images/event-idx.svg)

2011 年，Michael S. Tsirkin（MST）在 [virtio: event index interface](https://lkml.rescloud.iu.edu/1105.2/02481.html) 中提出借鉴 Xen 的 event index，取代简单的通知开关。消费者设置一个进度阈值，生产者跨过它时通知。阈值没有改变且没有发生计数周期回绕时，同一阈值不会因后续提交而被重复触发。

### 7.2 两个 event 字段和一个公式

在协商 `VIRTIO_RING_F_EVENT_IDX`（bit 29）后，两个 ring 尾部的 16 位字段用于通知阈值：

| 字段 | 所在位置 | 写者 | 意义 |
|---|---|---|---|
| `used_event` | avail 的 N 项之后（`avail.ring[N]` 处） | Guest | 完成哪一项时通知 Guest |
| `avail_event` | used 的 N 项之后（`used.ring[N]` 起始处） | Device | 提交哪一项时 Kick Device |

![两条 ring 的尾部事件字段](./assets/images/event-layout.svg)

如果 `avail_event=13`，意味着写入逻辑下标 13 的请求时需要通知，即 `avail.idx` 跨过 13 并到达 14（也可能批量跨过 14）。这里说的是逻辑计数，不是物理 slot 13。

不能用 `new_idx == event_idx + 1`，因为生产者可能一次发布多项，直接从 10 跳到 16。Linux 的 `vring_need_event()` 判断本次推进是否跨过该阈值：

```c
return (__u16)(new_idx - event_idx - 1) < (__u16)(new_idx - old);
```

左边是从触发边界 `event_idx+1` 到新计数的模距离，右边是本次推进的长度。若触发边界位于本次推进覆盖的 `(old, new]` 区间中，则条件成立。

| old | new | event | 左边 | 右边 | 是否通知 |
|---:|---:|---:|---:|---:|---|
| 10 | 16 | 13 | 2 | 6 | 是 |
| 14 | 16 | 13 | 2 | 2 | 否，已在此前跨过 |
| 65534 | 3 | 0 | 2 | 5 | 是，跨回绕边界 |

这个判断依赖正确的 old/new 批次管理以及有限的模计数距离。并不是任意两次不相关的 index 都可以拿来计算。

### 7.3 如果等待的事件永远不来呢？

假设队列为空，Device 已经休眠，却要求 Guest 攒够 4 个请求再唤醒。万一 Guest 只提交了 3 个，或者它必须等待第一个请求完成才能生成第二个，那么系统就可能永久等待。

所以 EVENT_IDX 提供的是阈值表达能力，**不是要求消费者等待未来业务事件才能继续工作。** 设置未来阈值必须有额外进展保证，例如继续轮询、定时唤醒等；单凭这个字段并不会产生超时。

QEMU 的 split 通知恢复实现中会调用 `vring_set_avail_event(vq, vring_avail_idx(vq))`，关闭通知时不再推进 event。在空队列、`avail.idx=10` 的例子中，设备设 `avail_event=10`，第一个请求到达就能触发 Kick；后续请求跨过的是其他位置，不必重复触发同一阈值。重新恢复通知时仍需执行二次检查及内存屏障。

“不再推进”并不等于“关闭”。设备刚写下 `avail_event=10`，二次检查时发现有活，或者决定改为轮询，于是关闭通知；如果 Driver 还没有发布下标 10 的请求，这个阈值仍然有效，下一次发布照样 Kick。处理一次多余的 Kick 对结果没有影响（spec 要求设备能承受多余的通知），但正在轮询的设备会为它白白付出一次 VM exit 和一次唤醒。要真正关闭，就得把 `avail_event` 移到 Driver 短期内不会越过的位置，例如 `avail.idx + 0x8000`：队列最多 32768 项，一次发布不可能越过它。

MST 同一时期的 [virtio_net: delay TX callbacks](https://lkml.rescloud.iu.edu/hypermail/linux/kernel/1105.0/01768.html) 给出了更具实际意义的用法：TX ring 满时延迟完成回调，让另一侧多处理一些已提交的请求再唤醒驱动。早期 `virtqueue_enable_cb_delayed()` 使用约四分之三的 outstanding 进度计算阈值；具体 off-by-one 需按 event 的定义判断。此处等的是已经提交的工作，不是尚未产生的包，当然仍依赖设备能够取得进展。

当年 [v2 补丁系列的性能说明](https://lwn.net/Articles/443936/) 中，模拟测试的运行时间从约 649 ms 降至约 169 ms（开启 event index）。这是历史模拟器数据，不代表今天所有真实设备都有同样收益。

如果自己实现 MiniVMM，先用普通通知机制跑通功能完全合理；等到实际存在重复通知的瓶颈，再考虑启用 EVENT_IDX。

## 八、Kick 与 Interrupt 如何穿过 Guest/Host 边界？

### 8.1 最直接的 MMIO 路径

给设备一个 Doorbell 寄存器。Guest 通过 MMIO 写入队列通知值，KVM 处理 VM exit；若需要用户态模拟，`KVM_RUN` 返回 `KVM_EXIT_MMIO`，VMM 判断是哪条队列，再安排后端工作。

然而 Doorbell 地址和后端处理者在初始化时就已确定，何必每次让 vCPU 线程回到 QEMU 用户态转发？

### 8.2 ioeventfd 与 irqfd：提前接线

`eventfd` 是 Linux 内核提供的计数型通知对象，用户态可以通过 `poll`/`epoll` 等机制等待它可读。QEMU 可以通过 `KVM_IOEVENTFD` 预先把特定 I/O 地址（可选匹配写入值）与一个 eventfd 绑定。

![传统通知转发与 eventfd 快速路径](./assets/images/eventfd-fastpath.svg)

Guest 写入匹配的 Doorbell 后，KVM 在内核中 signal eventfd；QEMU 的事件循环或后端监听者收到通知，检查队列。vCPU 无需因为这次通知返回 QEMU 用户态。eventfd 计数也不等于 Virtqueue 请求数，真正的工作数量仍由 ring 决定。

反方向的 `KVM_IRQFD` 将 eventfd 信号接入 KVM 的 Guest 中断路由。后端完成请求后 signal eventfd，KVM 根据配置的路由代为注入中断。具体设备和运行模式可以选择是否使用这条路径，并非所有 QEMU 设备通知都经 irqfd。

这就像在电路板上预先接线：QEMU 从每次通知的中间人，变成线路的配置者。但 `ioeventfd` 并没有消除模拟 MMIO 本身产生的硬件 VM exit，`irqfd` 也不等于所有中断都能无退出地投递。它们是软件快速路径，而不是硬件直通。VFIO、IOMMU、SR-IOV 和硬件 Posted Interrupt 等技术能够进一步让部分常规 I/O 避开 Host 软件处理，不过建立和管理通道仍需要 Host 的参与。

至此我们已经设计了数据通道与通知通道，但还有个问题：Guest 动态分配的那些内存和 Doorbell 地址，设备到底如何得知？

## 九、建立控制通道：从地址到 Transport

### 9.1 Guest 交给设备的是 GVA 还是 GPA？

Guest 驱动使用的 buffer 指针通常是 GVA，但设备应该收到的是设备可访问的 DMA 地址。在本文普通 QEMU、无虚拟 IOMMU 的场景下，可以将其理解为 GPA，而不是要求 VMM 遍历 Guest 的页表来寻找 GVA。

![Guest、Host 与设备地址的关系](./assets/images/address-translation.svg)

回忆 MiniVMM 的 `KVM_SET_USER_MEMORY_REGION`：

```c
struct kvm_userspace_memory_region {
    __u32 slot;
    __u32 flags;
    __u64 guest_phys_addr;
    __u64 memory_size;
    __u64 userspace_addr;
};
```

如果 VMM 将 512 MiB RAM 映射到 `userspace_addr=0x7f0000000000`，对应 GPA 从 0 开始，那么设备收到 GPA `0x10000` 时，理论上可以通过 `base + (gpa - region_start)` 找到 HVA `0x7f0000010000`。真实实现必须检查映射范围、访问长度等，不能对任意 GPA 直接加基地址。QEMU 使用 AddressSpace、MemoryRegion、DMA 映射等机制处理实际地址空间。

这与 Guest CPU 自己使用 Guest 页表和 EPT/NPT 的地址转换是两条不同路径。如果协商 `VIRTIO_F_ACCESS_PLATFORM`，设备地址可能是 IOVA，需经过相应的 DMA/IOMMU 转换；不能无条件把 `vring_desc.addr` 或队列地址解释为 GPA。

### 9.2 怎样把三块队列的地址告诉设备？

不能通过 Virtqueue 本身，因为这时队列尚未建立。最自然的是再提供一个控制通道，让 Guest 写入 `queue_desc`、`queue_avail`、`queue_used`、`queue_size` 等寄存器。设备得到地址后，才能访问数据通道。

控制通道可以放在 PCI BAR，也可以是设备树描述的 MMIO 区域，s390 则使用 Channel I/O。这些接入方式并不改变队列协议，因此有必要将它们抽象为 **Transport**。

![设备语义、Virtqueue 与 Transport 的分层](./assets/images/virtio-layers.svg)

Device Type 定义业务语义（virtio-blk 的请求头、数据、状态；virtio-rng 的可写 buffer）；Virtqueue 定义请求和完成的交换机制；Transport 解决发现、配置和通知的底层接入问题。x86 通常采用 PCI，嵌入式及 microVM 常采用 MMIO。

Linux 中，`drivers/virtio/virtio_pci_*.c` 实现 PCI transport，`virtio_ring.c` 实现公共队列，`virtio.c` 实现总线与公共初始化，`virtio-rng.c`、`virtio_blk.c` 等负责业务。设备驱动可以调用 `virtqueue_add_inbuf()`、`virtqueue_kick()`、`virtqueue_get_buf()`，无需直接理解 PCI 寄存器。

## 十、为什么 Linux 有两级 probe？

### 10.1 一次 probe 不是不能工作

假设只支持 PCI 的 virtio-blk，完全可以注册一个 `pci_driver`，在 probe 中解析 BAR、配置中断、建立 Virtqueue，然后注册磁盘。可是接下来还要支持 MMIO，代码会出现另一套 platform probe。virtio-net、virtio-rng 等又要重复接入两种 transport。

```c
/* Hypothetical one-level binding; error handling omitted. */
static int blk_pci_probe(struct pci_dev *pdev, ...)
{
    struct my_device *dev = init_pci_transport(pdev);
    return blk_setup(dev);
}

static int blk_mmio_probe(struct platform_device *pdev)
{
    struct my_device *dev = init_mmio_transport(pdev);
    return blk_setup(dev);
}
```

可以抽公共函数，但仍然存在设备类型和接入方式的笛卡尔积。若把传输层统一为 ops，再让 transport 内部按设备 ID 进行 `switch` 分发，也能工作，只是新增设备类型就要修改 transport 的分发表；模块晚加载、解绑、移除、生命周期都需要再实现一套管理机制。

```c
/* Hypothetical manual dispatch. */
switch (vdev->id.device) {
case VIRTIO_ID_BLOCK:
    return virtblk_probe(vdev);
case VIRTIO_ID_NET:
    return virtnet_probe(vdev);
/* Every new device type would affect this layer. */
}
```

程序员实际上在重新实现 Linux Driver Core。

### 10.2 VirtIO Bus 不是另一条硬件总线

Linux 的 Bus 是设备与驱动的匹配和生命周期管理抽象，不要求存在物理总线。Platform Bus、Auxiliary Bus 都能帮助理解这种逻辑总线。

`drivers/virtio/virtio.c` 中注册了一个 `struct bus_type`，其名称为 `virtio`，拥有自己的 match、probe、remove 回调。Transport driver 负责构造 `virtio_device`，绑定相应的 `virtio_config_ops`，然后注册到 VirtIO Bus。

```c
/* Schematic transport probe, not complete Linux source. */
vdev = create_virtio_device(...);
vdev->config = &pci_ops;
return register_virtio_device(vdev);
```

业务驱动独立注册 `virtio_driver`，其 `id_table` 用 VirtIO device type 匹配设备。例如 `virtio-blk` 的 `.probe = virtblk_probe`，而 `virtio-net` 的 `.probe = virtnet_probe`。

![一次物理接入 probe 和一次业务驱动 probe](./assets/images/two-probes.svg)

第一次 probe 回答「怎么访问这个设备」；第二次 probe 回答「这个设备提供什么服务」。`virtio_find_vqs()` 等公共接口调用 transport 的 ops，业务代码不必知道 BAR 的具体布局。

如果一个 Guest 同时支持 M 种设备、N 种 transport，独立组织它们就将绑定入口的组合从 M×N 降到了 M+N（并不意味着测试组合也能因此消失）。新增一个设备类型通常只需新增业务驱动，新增一种 transport 通常不必改所有业务驱动。这里解释的是架构收益，不是断言作者历史上一定按这个过程设计。

在 Guest 中可以直接看到这层父子关系：

```console
$ ls /sys/bus/virtio/devices/
$ ls /sys/bus/virtio/drivers/
$ readlink -f /sys/bus/virtio/devices/virtio0
/sys/devices/pci0000:00/0000:00:03.0/virtio0
```

最后一行只是示例路径，实际编号随机器变化。

**ops 解决接口解耦，Bus 解决动态绑定和生命周期管理。** 抽象的价值不是多造一层，而是让变化止于适当的边界。一个局部需求不应无故迫使公共层为它承担复杂性；反过来，如果公共抽象本身有缺陷，就应在公共层修复，而不是要求所有调用者重复绕过它。

## 十一、Guest 如何发现 PCI 上的 VirtIO 设备？

### 11.1 先找到设备，再识别设备类型

VirtIO PCI Vendor ID 为 `0x1af4`。现代设备的 Device ID 为 `0x1040 + VirtIO device ID`。例如 net 为 `0x1041`，blk 为 `0x1042`，rng 为 `0x1044`，gpu 为 `0x1050`。transitional 设备使用 `0x1000` 到 `0x103f` 的旧编号，用 subsystem device ID 表示 VirtIO 类型；rng 对应 `0x1005`。

QEMU 上读到的结果：

```text
# -device virtio-rng-pci
PCI 0000:00:03.0 0x1af4 0x1005 0x00ff00
# -device virtio-rng-pci,disable-legacy=on
PCI 0000:00:03.0 0x1af4 0x1044 0x00ff00
```

三列为 vendor、device、class。QEMU 在该实验中默认提供 transitional 设备，指定 `disable-legacy=on` 得到纯 modern 设备；实际默认行为也可能受机器类型和 QEMU 版本影响。class code `0x00ff00` 是设备的分类，不是 VirtIO 业务驱动匹配的依据。Linux `vp_modern_probe()` 根据 ID 范围决定如何得到 `VIRTIO_ID_RNG`（4），VirtIO Bus 再据此匹配 `virtio_rng`。

### 11.2 Capability 是目录，不是寄存器本身

知道了设备类型，为什么不直接规定 Common CFG 在 BAR0+0、Notify 在 BAR0+0x1000？完全可以，Legacy 接口便采用固定布局。不过，固定布局给扩展留下的空间有限。例如 Common CFG 增加字段时，若后续结构紧邻它，旧版驱动所使用的偏移就可能失效。预留空间可以缓解这个问题，但另一种方法是让设备自己公布各块区域的位置。

![固定布局与可发现布局](./assets/images/capability-layout.svg)

MST 在 2011 年的 [flexible configuration layout RFC](https://lists.openwall.net/linux-kernel/2011/11/08/519) 中讨论过这种灵活配置布局。除了扩展空间，还涉及 PIO/MMIO、功能位扩展、Legacy 布局随 MSI-X 配置变化等问题。其解析成本主要发生在初始化阶段。采用 Capability 后，已有结构内部的 ABI 仍需保持兼容，并不是可以随意移动字段。

现代 VirtIO PCI 设备使用 vendor-specific capability（PCI capability ID `0x09`），其结构定义在 `include/uapi/linux/virtio_pci.h`：

```c
struct virtio_pci_cap {
    __u8 cap_vndr;
    __u8 cap_next;
    __u8 cap_len;
    __u8 cfg_type;
    __u8 bar;
    __u8 id;
    __u8 padding[2];
    __le32 offset;
    __le32 length;
};
```

| cfg_type | 宏（省略 `VIRTIO_PCI_CAP_`） | 用途 |
|---:|---|---|
| 1 | `COMMON_CFG` | 功能、状态、队列配置 |
| 2 | `NOTIFY_CFG` | Doorbell 区域 |
| 3 | `ISR_CFG` | 中断原因状态，常用于 INTx |
| 4 | `DEVICE_CFG` | MAC、容量等设备专属配置 |
| 5 | `PCI_CFG` | 通过 PCI 配置空间间接访问 VirtIO 结构的窗口 |

这是本文涉及的基本类型，并非规范所有扩展 capability 的完整列表。`bar`、`offset`、`length` 定位的是 BAR 地址空间中的结构。`PCI_CFG` 还提供一种通过配置空间访问的替代方式，例如固件尚未映射 BAR 时。

### 11.3 实验：沿着 Capability 链走一遍

`virtio-rng-pci,disable-legacy=on` 在 Guest 中的 PCI config dump：

```text
00: f4 1a 44 10 07 05 10 00 01 00 ff 00 00 00 00 00
10: 00 00 00 00 00 50 bd fe 00 00 00 00 00 00 00 00
20: 0c 00 00 fe 00 00 00 00 00 00 00 00 f4 1a 00 11
30: 00 00 00 00 98 00 00 00 00 00 00 00 0b 01 00 00
40: 09 00 10 01 04 00 00 00 00 00 00 00 00 10 00 00
50: 09 40 10 03 04 00 00 00 00 10 00 00 00 10 00 00
60: 09 50 10 04 04 00 00 00 00 20 00 00 00 10 00 00
70: 09 60 14 02 04 00 00 00 00 30 00 00 00 10 00 00
80: 04 00 00 00 09 70 14 05 00 00 00 00 00 00 00 00
90: 00 00 00 00 00 00 00 00 11 84 01 80 01 00 00 00
```

从 offset `0x34` 得到 capability 指针 `0x98`，然后沿 cap_next 行走：

| 位置 | 内容 |
|---|---|
| `0x98` | MSI-X，2 项、已启用，Table 在 BAR1 offset 0；PBA 在 BAR1 offset `0x800` |
| `0x84` | PCI_CFG 窗口 |
| `0x70` | Notify，BAR4+`0x3000`，长度 `0x1000`，`notify_off_multiplier=4` |
| `0x60` | Device，BAR4+`0x2000`，长度 `0x1000` |
| `0x50` | ISR，BAR4+`0x1000`，长度 `0x1000` |
| `0x40` | Common，BAR4+0，长度 `0x1000`，next=0，链结束 |

![实验中 PCI Capability 对 BAR 区域的索引](./assets/images/pci-capability-map.svg)

MSI-X 的 PBA 字段在 `0xa0`，不在这段 dump 里。BAR1 是配置空间 offset `0x14` 的 32 位 memory BAR，实验地址 `0xfebd5000`；BAR4 从 offset `0x20` 开始，为 64 位可预取 memory BAR（低位属性 `0x0c`），地址 `0xfe000000`。BAR1 为 4 KiB；尺寸要由 BAR sizing 或资源信息得到，从地址读数看不出来。BAR 地址与区域布局可以因实现和运行环境而异。

Linux `vp_modern_probe()` 用 `virtio_pci_find_capability()` 寻找对应结构，再通过 `vp_modern_map_capability()` 映射相应 BAR 区间。它依赖 capability，而不是 QEMU 在这个实验中的固定地址。

## 十二、Common CFG：怎样配置多个队列？

### 12.1 选择器与寄存器窗口

如果设备有多个队列，每个队列需要自己的地址、大小、中断向量等配置。直接为每条队列暴露一套寄存器可以工作，但 VirtIO PCI 选择让所有队列共用一组配置窗口：先写 `queue_select`，后续访问就指向被选中的队列。

![Indexed register 与两个独立队列](./assets/images/queue-select.svg)

| 字段 | 作用 |
|---|---|
| `num_queues` | 设备提供的队列数量 |
| `queue_select` | 选择当前队列 |
| `queue_size` | 读取设备给出的上限、设置实际队列大小 |
| `queue_desc` / `queue_avail` / `queue_used` | 三块队列内存的设备可访问地址 |
| `queue_msix_vector` | 当前队列的 MSI-X 向量 |
| `queue_notify_off` | 当前队列的通知偏移 |
| `queue_enable` | 置 1 启用已配置好的队列 |
| `msix_config` | 配置变更事件的 MSI-X 向量 |
| `device_status` / `config_generation` | 设备状态 / 检查配置读取的一致性 |

配置空间使用的实际结构为 `struct virtio_pci_common_cfg` 等；规范中 `queue_driver`、`queue_device` 分别对应 split 的 avail、used 区域。设备支持 packed 时，这两个地址的含义相应改变。`config_generation` 可用于检测多次配置读取期间配置是否变化。

假定队列 0 是 RX，队列 1 是 TX。配置完队列 0，再选择队列 1 并写入另一组地址。同一个寄存器窗口不意味着两条队列共享底层内存。地址的 64 位字段在具体实现中需要遵守 PCI VirtIO 的访问宽度要求，示意图不是可以直接执行的寄存器写序列。

### 12.2 最好的并发是没有不必要的并发

如果 CPU0 写入 `queue_select=0`，CPU1 紧接着写 `queue_select=1`，然后 CPU0 再写 `queue_desc=addr_A`，CPU0 实际操作的是队列 1。设备并没有拒绝写入，它只是根据当前的选择器执行了一次完全合法的、但对象错误的写入。

![选择器的交错访问](./assets/images/selector-race.svg)

内存屏障无法禁止这种交错；如果确实存在并发，就要用互斥等机制把选择和访问作为一个整体。但队列配置通常不在高频 I/O 路径，第一件事不应是找一把锁，而是检查调用路径是否本来就串行、是否真的需要并发。单线程 probe 的串行性不能自动证明运行时 reset、队列重建和查询也串行。需要对这些路径逐一确认。

### 12.3 门铃地址怎样确定？

每条队列的通知地址由 Notify capability 和队列专属字段计算：

```text
notify_addr = notify_cap.bar_base + notify_cap.offset
            + queue_notify_off * notify_off_multiplier
```

在没有协商 `VIRTIO_F_NOTIFICATION_DATA` 和其他改变通知值语义的可选特性时，驱动通常写一个 16 位队列号，Linux `vp_notify()` 即执行 `iowrite16(vq->index, ...)`。如果协商了 notification data 等功能，写入格式可能改变，不能把 16 位队列号当作所有情况的规则。

这个设备的 Notify 区位于 BAR4+`0x3000`，multiplier=4，唯一的队列 0 的偏移为 0，所以地址就是 BAR4+`0x3000`。multiplier 可以为 0（多个队列共享通知地址，通过通知值识别），也可以使各队列的 doorbell 分布到不同页，以便交给独立处理者。

## 十三、双方如何确定要使用哪一种协议？

### 13.1 Feature Negotiation 并不只是取交集

现在我们已经认识 EVENT_IDX、INDIRECT_DESC、Packed Ring 等可选能力。新 Guest 遇到旧 VMM 时，不能擅自使用后者不支持的协议。最自然的方式是设备公布 feature bitmap，驱动选择自己支持且愿意使用的子集。

PCI Common CFG 使用 `device_feature_select/device_feature` 和 `driver_feature_select/driver_feature` 两个窗口（Linux 结构中后者也称 `guest_feature_select/guest_feature`），每次读写 32 位，用 select 选择分段。

但支持 A、B 不意味着支持所有子集。例如 B 依赖 A，驱动就不能单独选择 B。真实的 virtio-net 依赖关系包括 `HOST_TSO4` 依赖 `CSUM`、`GUEST_TSO4` 依赖 `GUEST_CSUM`、`MQ` 和 `RSS` 依赖 `CTRL_VQ` 等。依赖关系由规范约束，不应指望设备猜测驱动的意图。某些能力还是正确运行的前提；例如 QEMU 的 `virtio_validate_features()` 可以拒绝已提供但未接受 ACCESS_PLATFORM（旧代码名 IOMMU_PLATFORM）的组合。

![Feature 协商、验证和提交](./assets/images/feature-negotiation.svg)

驱动写完选择的功能位，设置 `FEATURES_OK`，然后**读回确认**。如果设备不接受，可能不让该位生效，驱动必须按失败路径处理，而不能继续按尚未建立的协议配置队列。

Linux `virtio_features_ok()` 的核心检查如下：

```c
virtio_add_status(dev, VIRTIO_CONFIG_S_FEATURES_OK);
status = dev->config->get_status(dev);
if (!(status & VIRTIO_CONFIG_S_FEATURES_OK)) {
    dev_err(&dev->dev, "virtio: device refuses features: %x\n", status);
    return -ENODEV;
}
```

这相当于协议的 commit：协商成功后不能在正常运行期间单方面增加 feature。否则一端按照 split 解释内存，另一端按照 packed 解释内存，整个协议就不再成立。

### 13.2 实验：为什么 virtio-rng 没有业务 Feature，却有协商结果？

按 VirtIO 1.3 的编号规则，0–23 位主要由设备类型定义，24–41 位为公共/保留机制范围；更高位的分配以规范的 Reserved Feature Bits 为准。Linux transport 的筛选范围不等同于规范的整个公共位范围。

QEMU 的 `info virtio-status` 列出了以下 Host features：

| 位 | 名称 | Guest 接受？ |
|---:|---|---|
| 24 | `VIRTIO_F_NOTIFY_ON_EMPTY` | 否 |
| 27 | `VIRTIO_F_ANY_LAYOUT` | 否 |
| 28 | `VIRTIO_RING_F_INDIRECT_DESC` | 是 |
| 29 | `VIRTIO_RING_F_EVENT_IDX` | 是 |
| 30 | `VHOST_USER_F_PROTOCOL_FEATURES` | 否 |
| 32 | `VIRTIO_F_VERSION_1` | 是 |
| 40 | `VIRTIO_F_RING_RESET` | 是 |

`/sys/bus/virtio/devices/virtio0/features` 是从 bit 0 开始的字符串（节选）：

```text
00000000000000000000000000001100100000001000...
```

`virtio_dev_probe()` 先处理设备驱动 `feature_table` 与 Host feature 的交集；rng 没有设备专属 feature。公共 transport 位区间 `[28,42)` 中设备提供的位会被补回，再由 transport 等公共实现筛选。24/27 是 Legacy 相关能力，本实验未选；30 是 QEMU vhost-user 内部协议位，并非 Guest 可用的标准 transport feature，被 `vring_transport_features()` 筛掉；40 由 PCI 的 `vp_transport_features()` 处理，因为单队列 reset 需要 transport 实现。实际 feature 集合和筛选代码随版本而变，应以所用源码为准。

## 十四、设备何时可以工作，何时必须停止？

### 14.1 初始化是逐步建立资源和协议

写完一个地址不代表队列全部配置完成，写完 feature 也不代表设备已经同意。VirtIO 用一个状态字节表示双方走到了哪里。

| 位值 | Linux 宏（省略 `VIRTIO_CONFIG_S_`） | 含义 |
|---:|---|---|
| 1 | `ACKNOWLEDGE` | 驱动识别到设备 |
| 2 | `DRIVER` | 找到并准备驱动设备 |
| 8 | `FEATURES_OK` | 功能组合已提交，需读回确认 |
| 4 | `DRIVER_OK` | 驱动已准备好，设备可以正常工作 |
| 0x40 | `NEEDS_RESET` | 设备报告需要复位 |
| 0x80 | `FAILED` | 驱动报告失败 |

状态是累计位图，不是依次替换的枚举；设备可能拒绝 FEATURES_OK，设备状态的异常位也需单独处理。驱动通过写 0 请求复位，而不是随意清除某个已有状态位。FEATURES_OK 数值大于 DRIVER_OK，却在后者之前设置，源于协议历史演进。

![设备初始化状态机](./assets/images/device-status.svg)

按规范的初始化顺序：Reset 并确认、ACKNOWLEDGE、DRIVER、读写 feature、FEATURES_OK 并读回、配置队列和设备资源、DRIVER_OK。设备在 DRIVER_OK 前不得消费缓冲区，驱动在此之前也不得发送可用缓冲区通知。`queue_enable` 表示某个队列的配置已经启用，不等同于整个设备已可运行。

Linux 中初始 reset 和 ACKNOWLEDGE 涉及 `register_virtio_device()`，`virtio_dev_probe()` 负责 DRIVER 和协商等步骤；`virtio_features_ok()` 确认功能；具体驱动 probe 建队列（rng 通过 `virtio_find_single_vq()`）。驱动或公共 probe 流程通过 `virtio_device_ready()` 设置 DRIVER_OK。具体驱动可能需要在 probe 内提前完成这一动作，再提交首个请求。

QEMU 的 `virtio_set_status` trace：

```text
virtio_set_status ... val 0
virtio_set_status ... val 1
virtio_set_status ... val 3
virtio_set_status ... val 11
virtio_set_status ... val 15
```

Guest sysfs 读到 `0x0000000f` 即最后的 15。启动及关机时还可能观察到多次写 0，例如整机复位中的 QEMU `virtio_reset()`。

### 14.2 Reset 等待的是停止访问，而不是所有业务成功

正常关闭可以先停止提交新请求，等待所有 outstanding 请求完成，再释放资源。但是 Reset 可能发生在设备已经无法完成请求时。如果必须等所有请求进入 used ring，Reset 本身就可能永远无法完成。

因此真正的契约是：**设备必须停止对队列及已暴露缓冲区的访问，之后驱动才能安全回收它们。** 设备可以取消未完成的业务，而不是一定交付正常结果。

![正常关闭与复位的不同等待条件](./assets/images/reset-contract.svg)

对于 modern PCI，写 `device_status=0` 是请求复位，读到 0 才表示确认完成。VirtIO 1.3 的 Device Reset 要求设备在报告 reset 完成后，在驱动重新初始化之前不得继续使用队列或发送相关通知。Linux `vp_reset()` 的典型路径是：

```c
vp_modern_set_status(mdev, 0);
while (vp_modern_get_status(mdev))
    msleep(1);
vp_synchronize_vectors(vdev);
```

最后还要处理 Guest 侧可能尚未结束的中断回调。真实设备后端如何停止 worker、取消异步 I/O 是实现责任，不能从一个状态变量写入动作推断已经安全。协商 `RING_RESET` 时还可以单独复位队列，但同样需要确认该队列已停止访问才能复用其资源。

### 14.3 如果 Reset 的确认永远不来呢？

这不是一个纯理论问题。Radu Rendec 在 2026 年 9 月的 [RFC: virtio: avoid hanging forever in reset](https://lists.openwall.net/linux-kernel/2026/09/02/151) 中报告，在特定 QEMU 与 Guest PCI 控制器驱动的兼容性问题下，`vp_modern_get_status()` 持续返回 `0xff`，`vp_reset()` 无法返回，probe 卡住，进而阻碍 Guest 启动。他提出超时退出并让 probe 失败。

MST 的 [回复](https://lists.openwall.net/linux-kernel/2026/09/02/974) 指出，如果设备未复位，清理阶段原本只是阻塞，现在却可能破坏内存。为什么？

![Reset 超时后错误释放资源导致内存破坏](./assets/images/reset-uaf.svg)

设 Guest 将一块 DMA buffer 交给 Device。Device 仍持有地址；Reset 超时后，Guest 如果继续执行旧清理路径，将 buffer 还给内存分配器，其他内核对象就可能复用同一块内存。当 Device 的旧请求继续写入时，写入落到另一个内核对象上。这是跨设备边界的 use-after-free 风险。队列内存自身也可能遭遇同样的问题。

这里的时序是说明风险的假想反例，不是声称 RFC 报告的现场已经发生 UAF。原接口 `virtio_reset_device()` 的返回隐含「复位完成、可以继续安全清理」的契约。如果将其改为可返回失败的接口，就必须审查所有调用者，不能只检查 probe 的错误路径。该邮件是 RFC 与评审讨论，不应当成已合入的解决方案。

超时只能证明等待失败，不能证明访问权限已经撤销。若不能可靠停止设备，就只能保留相关资源并隔离故障，或通过受信任且能真正完成访问撤销的机制（例如适当的 IOMMU/设备隔离与同步）确保旧访问不再可能发生后回收。不能简单地把解除映射等同于所有在途访问已经结束。普通 Guest 并不能强制恶意 VMM 放弃整个 Guest RAM 的访问权；这里讨论的是设备故障下的隔离与生命周期设计。

## 十五、用 QEMU 实验把整个模型串起来

下面看一组观察数据。先看共享内存，再看事件、最后把它们和设备初始化联系起来。

### 15.1 直接查看队列内存

QMP `x-query-virtio-queue-status` 可以读出队列地址、大小和后端进度，HMP 的 `xp` 可以查看 Guest 物理内存。启动完成后的样本：

```text
vring-num 8
vring-desc  0x1a13000
vring-avail 0x1a13080
vring-used  0x1a130c0

描述符表（xp /16xg 0x1a13000）
01a13000: 0x0000000001a12b10 0x0001000200000040
01a13010: 0x0000000000000000 0x0000000000000000
...

avail ring（xp /11xh 0x1a13080）
01a13080: 0x0000 0x0002 0x0000 0x0000 0x0000 0x0000 0x0000 0x0000
01a13090: 0x0000 0x0000 0x0002

used ring（xp /19xh 0x1a130c0）
01a130c0: 0x0000 0x0002 0x0000 0x0000 0x0040 0x0000 0x0000 0x0000
01a130d0: 0x0040 0x0000 0x0000 0x0000 0x0000 0x0000 0x0000 0x0000
01a130e0: 0x0000 0x0000 0x0000
```

![实验中的队列内存地址布局](./assets/images/memory-dump.svg)

- QEMU 的 `hw/virtio/virtio-rng.c` 使用 `virtio_add_queue(vdev, 8, handle_input)` 创建队列，本实验大小为 8。
- `desc[0]` 的地址 `0x1a12b10`，长度 `0x40=64`，flags=`WRITE`，next=1。因为 NEXT 未置位，不能继续跟踪 next。这个 next 是空闲描述符链表留下的残留值。64 字节对应 rng 驱动 `struct virtrng_info` 的 `data[SMP_CACHE_BYTES]`（该环境下）。
- avail.idx=2，两个已发布的历史项都是 0；后面未发布的零值不是额外的请求。末尾 `used_event=2`，表示下一项完成时通知。
- used.idx=2，可见的前两条完成记录均为 id=0、len=64。

地址关系也很直观：描述符表 `8×16=128` 字节，avail 从 `0x1a13080` 开始，大小 `4+8×2+2=22` 字节，结束于 `0x1a13096`。used 从向上对齐后的 `0x1a130c0` 开始。PCI transport 建队列时传入了 `SMP_CACHE_BYTES=64`，使两边频繁写入的区域避免落在同一 cache line，减少 false sharing。Modern 接口允许三块内存分别配置，并不要求这种连续布局或 64 字节对齐方案是所有实现的固定规则。

为什么应用还没读 `/dev/hwrng` 就有两个请求？因为驱动会预取：`probe_common()` 建队列并准备设备后调用 `request_entropy()`，`hwrng_fillfn` 可能消费首个 buffer 去填充熵池，`copy_data()` 在读空后再次提交。第二个 buffer 完成后，数据留在驱动内部等待后续读者。预取和填充线程的实际行为与时间点有关。

### 15.2 再读 10 次，观察 ring 的复用

```console
$ dd if=/dev/hwrng of=/dev/null bs=64 count=10
```

后续读数如下：

```text
avail ring
01a13080: 0x0000 0x000c 0x0000 0x0000 0x0000 0x0000 0x0000 0x0000
01a13090: 0x0000 0x0000 0x000c

used ring
01a130c0: 0x0000 0x000c 0x0000 0x0000 0x0040 0x0000 0x0000 0x0000
01a130d0: 0x0040 0x0000 0x0000 0x0000 0x0040 0x0000 0x0000 0x0000
01a130e0: 0x0040 0x0000 0x0000
```

avail.idx 与 used.idx 从 2 增加至 12（`0x000c`），显然大于 ring 容量 8；下一次写入 slot 4。如果从 0 连续推进十二次，会覆盖全部 8 个 slot，最后一次写 slot 3。重复出现的描述符 id=0 正好展示 Free List 头插带来的快速复用。

**读数的边界：** 上面的 `xp /19xh` 只读取了 used ring 的前 19 个 halfword，而 8 项的完整 used ring（含尾部 event 字段）共有 35 个 halfword。因此不能由这段截取确定后四项或 `avail_event` 的值，也不能把未显示的项解释为仍为空。如果要验证全部完成记录，请改用 `xp /35xh`，并在稳定快照中逐项解码。`used_event=0x000c` 与完成进度对应，说明驱动要求下一项完成时通知自己。

QMP 中 `last-avail-idx` 是后端取走的进度，`used-idx` 是后端发布的进度，`inuse` 是后端持有的未归还项数。稳定读数中两者与 avail.idx 相同，`inuse=0`；这只说明采样时没有未归还请求，不意味着 rng 后端在所有时刻都不会异步等待数据或受到速率限制。

### 15.3 把 trace 对应到一次请求生命周期

QEMU trace（省略指针值）：

```text
virtio_queue_notify   n 0
virtio_rng_request    64 bytes requested
virtqueue_pop         in_num 1 out_num 0
virtio_rng_popped     elem popped
virtqueue_fill        len 64 idx 0
virtqueue_flush       count 1
virtio_rng_pushed     64 bytes pushed
virtio_notify
```

![随机数请求的完整往返](./assets/images/rng-trace.svg)

Guest 通过 `request_entropy()` 提交一个 64 字节的可写 buffer。`virtqueue_pop()` 找到一段 in（数据流入 Guest，Device 写入），没有 out；QEMU 写入随机数，`virtqueue_fill()` 填完成项，`virtqueue_flush()` 发布 used 进度，然后在需要时通知。Guest 的 callback 通过 `virtqueue_get_buf()` 获得完成 buffer 和长度，回收描述符。`random_recv_done()` 保存长度到 `data_avail`，`copy_data()` 使用时还会做边界处理。不能假设设备总会写满 buffer，也不能无条件信任设备提供的长度。

特别注意：在该预取模式下，`dd` 消费的可能是上一次准备好的随机数，读空后才触发下一次提交。不能只凭 trace 的邻近性把某次用户读取和某个请求当成同一事件。

### 15.4 比较 ioeventfd 开与关

对 `virtio_pci_notify_write` trace 做对照，结果如下：

```text
ioeventfd=on   virtio_pci_notify_write 一次都没有
ioeventfd=off  virtio_pci_notify_write 0x0 = 0x0 (2)   每次敲门一行
```

`0x0 = 0x0 (2)` 指通知区域 offset 0、值 0、宽度 2 字节。两种模式下都能看到 `virtio_queue_notify`，因为 QEMU 的 `virtio_queue_notify()` 与 `virtio_queue_notify_vq()` 路径会产生同名 trace，最终安排队列处理。区别在于 `ioeventfd=off` 的普通 MMIO 路径返回 QEMU 处理，`ioeventfd=on` 可以让 vCPU 不因这次通知回到用户态。

### 15.5 观察 Device → Guest 的 MSI-X

Common CFG 中 `msix_config` 选择配置变更向量，`queue_msix_vector` 为各队列选择完成向量。`/proc/interrupts` 里看到的是：

```text
 24:   0  PCI-MSIX-0000:00:03.0  0-edge  virtio0-config
 25:  12  PCI-MSIX-0000:00:03.0  1-edge  virtio0-input
```

这个设备有两个向量：配置变化和 queue 0（名为 input）。rng 不需要可变的设备专属配置，配置中断计数为 0。队列中断计数与 used.idx 同步增长，符合其单 buffer 预取及逐项通知策略，不应推广为所有 VirtIO 设备中断数都等于完成数。

若使用 INTx，配置和队列事件共用中断线，ISR 字节的 bit 0 表示队列事件、bit 1 表示配置变更，读取时清除状态。Linux `vp_interrupt()` 使用 ISR 区分原因；MSI-X 有独立向量，通常可避免这次 ISR 读取及相应模拟访问开销。

## 十六、自己动手复现

准备支持 `CONFIG_VIRTIO_PCI` 和 `CONFIG_HW_RANDOM_VIRTIO` 的 Guest 内核以及 BusyBox initramfs。若驱动编为模块，需确保 Guest 可以加载。下面是一份可保存为 `run-rng.sh` 的 host 脚本（依赖当前目录的 `bzImage`、`initramfs.cpio.gz`）。

```bash
#!/usr/bin/env bash
set -euo pipefail

cat > events <<'EVENTS'
virtio_set_status
virtqueue_pop
virtqueue_fill
virtqueue_flush
virtio_queue_notify
virtio_notify
virtio_rng_*
virtio_pci_notify_write
EVENTS

qemu-system-x86_64 -enable-kvm -cpu host -m 512 -smp 1 -machine q35 -nographic \
    -device virtio-rng-pci,id=rng0,disable-legacy=on \
    -monitor unix:mon.sock,server,nowait \
    -trace events=events -D trace.log \
    -kernel bzImage -initrd initramfs.cpio.gz -append console=ttyS0
```

Guest 中先找到设备：

```sh
for d in /sys/bus/pci/devices/*; do
    echo "$d $(cat "$d/vendor") $(cat "$d/device")"
done
```

以下是交互式命令，设备编号按实际环境替换。先查看 PCI、设备状态和功能协商，再读取随机数并观察中断。

```sh
od -An -tx1 -w16 -v /sys/bus/pci/devices/0000:00:03.0/config | head -12
cat /sys/bus/virtio/devices/virtio0/status
cat /sys/bus/virtio/devices/virtio0/features
cat /sys/devices/virtual/misc/hw_random/rng_current
grep virtio /proc/interrupts
dd if=/dev/hwrng bs=16 count=1 2>/dev/null | od -An -tx1
grep virtio /proc/interrupts
```

Host 另开终端连接 HMP：

```sh
socat - UNIX-CONNECT:mon.sock
```

在 monitor 中执行（按 `info virtio` 输出确定设备路径，将 `<...>` 替换为队列实际地址）：

```text
info virtio
info virtio-queue-status /machine/peripheral/rng0/virtio-backend 0
info virtio-queue-element /machine/peripheral/rng0/virtio-backend 0
xp /16xg <vring-desc>
xp /11xh <vring-avail>
xp /35xh <vring-used>
info virtio-status /machine/peripheral/rng0/virtio-backend
```

这些读取数量对应实验的 N=8：desc=8×16 字节，avail=22 字节，used=70 字节。若队列大小不同，读数需调整。对照读前读后 `avail.idx`、`last-avail-idx`、`used-idx`、`inuse` 和中断计数，尝试解释每一个字段，而不是只记命令输出。

然后关闭 QEMU，将启动命令的设备改为 `virtio-rng-pci,id=rng0,disable-legacy=on,ioeventfd=off`，另存第一轮 trace 后重新运行，比较 `virtio_pci_notify_write` 的行数和队列通知记录。不同 QEMU 版本、加速模式及 event 配置可能影响可用 trace。

兼容性提示：部分 QEMU 版本执行 `info virtio-status`（或 QMP `x-query-virtio-status`）可能因 `backend-features` 为空而断言退出；对应修复提交标题是 *qapi/virtio: Restore backend features in x-query-virtio-status*。可检查所用版本 `hw/virtio/virtio-qmp.c` 的 `qmp_x_query_virtio_status()` 是否初始化了 `status->backend_features`。

## 十七、Legacy 与 Modern：把历史兼容性放在最后

VirtIO 1.0 之前的接口被称为 Legacy。Transitional 设备可以提供 Legacy 和 Modern 两种接口，由驱动选择适用的方式。Legacy 使用 split ring；Modern 除 split 外还可协商其他队列格式，如 packed。主要区别如下：

| 项目 | Legacy PCI | Modern PCI |
|---|---|---|
| 寄存器 | 固定布局，传统为 I/O BAR | Vendor capability 描述 BAR 内区域 |
| feature | 32 位 | 32 位窗口，可访问更宽的 feature 集合 |
| 队列地址 | `VIRTIO_PCI_QUEUE_PFN`，页号，三块连续布局，used 按 4096 对齐 | 分别配置三个 64 位地址 |
| 字节序 | 队列及设备专属配置涉及 Guest 本机字节序规则 | 现代公共结构使用小端 |
| FEATURES_OK | 无此握手步骤 | 置位并读回确认 |

QMP 中的 `vring-align=4096` 来自 Legacy 的 `VIRTIO_PCI_VRING_ALIGN` 规则；对纯 Modern 实验的实际布局没有约束作用，之前的 dump 已展示 Linux 按 64 字节对齐 used 的实例。Legacy 具体字段和字节序例外应查规范，不应直接将 Modern 驱动的读写方式照搬过去。

## 十八、从设计者的角度回看 VirtIO

VirtIO 的设计不是一组碰巧拼在一起的数据结构，而是一系列有明确约束的问题的答案：共享内存避免搬运路径上的多余模拟；描述符描述不连续 buffer；队列使提交与完成解耦；Free List 和有限容量保证资源循环；内存屏障建立发布协议；通知抑制降低重复唤醒；Transport 和 Bus 分离接入方式与设备语义；Feature 和状态机确保双方使用同一协议并在安全边界开始或停止工作。

![从数据通道到设备生命周期的完整模型](./assets/images/final-model.svg)

把这些机制用于 Review 时，可以保留下面这组问题：

| 原则 | 需要证明什么 |
|---|---|
| 生命周期 | 资源何时移交、何时归还？错误路径是否仍安全？ |
| 状态不变量 | 队列容量、计数回绕、协商结果等约束是否成立？ |
| 活性 | 等待的事件永远不发生时，系统还能推进吗？ |
| 变化的局部性 | 为什么局部需求要修改公共层？公共层是否真的有缺陷？ |
| 并发的必要性 | 是否已经串行？是否真的必须支持并发？ |
| 竞态容忍 | 是否可以允许过时状态，但禁止危险结果？ |
| 接口契约 | 改变返回语义后，所有调用者依赖的保证是否仍成立？ |
| 设计成本 | 新增机制解决了什么已有问题？有没有实际证据？ |

学习 VirtIO 的下一步不是立即实现全部 feature，而是让 MiniVMM 的 modern PCI + split virtqueue + virtio-rng 跑通 Linux 原生驱动，在真实路径中检查我们推导出的不变量。Packed、间接描述符、通知优化、vhost 可以等基础实现验证之后再展开。

## 参考资料与源码导航

规范：OASIS [Virtual I/O Device (VIRTIO) Version 1.3](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)，重点查阅 Device Status Field、Device Reset、Feature Bits、Device Initialization、Split Virtqueues、Packed Virtqueues、通知抑制、Virtio Over PCI Bus、Reserved Feature Bits 及 Legacy Interface。

Linux 源码（以下链接是源码导航，具体行为请对应实验内核版本）：

| 路径 | 重点 |
|---|---|
| [`include/uapi/linux/virtio_ring.h`](https://github.com/torvalds/linux/blob/master/include/uapi/linux/virtio_ring.h) | `vring_desc` / `vring_avail` / `vring_used`、flags、`vring_need_event` |
| [`drivers/virtio/virtio_ring.c`](https://github.com/torvalds/linux/blob/master/drivers/virtio/virtio_ring.c) | `virtqueue_add_split`、`detach_buf_split`、`virtqueue_kick_prepare_split`、`vring_alloc_queue_split`、`vring_transport_features` |
| [`drivers/virtio/virtio.c`](https://github.com/torvalds/linux/blob/master/drivers/virtio/virtio.c) | Bus、`register_virtio_device`、`virtio_dev_probe`、`virtio_features_ok` |
| [`include/uapi/linux/virtio_config.h`](https://github.com/torvalds/linux/blob/master/include/uapi/linux/virtio_config.h) | 状态位、公共 feature、transport 范围 |
| [`include/uapi/linux/virtio_ids.h`](https://github.com/torvalds/linux/blob/master/include/uapi/linux/virtio_ids.h) | 设备类型 ID |
| [`include/uapi/linux/virtio_pci.h`](https://github.com/torvalds/linux/blob/master/include/uapi/linux/virtio_pci.h) | Capability、Common CFG、Notify CFG、Legacy PFN/alignment |
| [`drivers/virtio/virtio_pci_modern_dev.c`](https://github.com/torvalds/linux/blob/master/drivers/virtio/virtio_pci_modern_dev.c) | `vp_modern_probe`、capability 查找/映射 |
| [`drivers/virtio/virtio_pci_modern.c`](https://github.com/torvalds/linux/blob/master/drivers/virtio/virtio_pci_modern.c) | `setup_vq`、`vp_transport_features`、`vp_reset` |
| [`drivers/virtio/virtio_pci_common.c`](https://github.com/torvalds/linux/blob/master/drivers/virtio/virtio_pci_common.c) | `vp_notify`、`vp_interrupt`、PCI 绑定 |
| [`drivers/char/hw_random/virtio-rng.c`](https://github.com/torvalds/linux/blob/master/drivers/char/hw_random/virtio-rng.c) | `virtrng_info`、`request_entropy`、`random_recv_done`、`copy_data` |
| [`drivers/vhost/vhost.h`](https://github.com/torvalds/linux/blob/master/drivers/vhost/vhost.h) | Host backend 的私有消费状态 |
| [Linux kernel memory barriers](https://docs.kernel.org/core-api/wrappers/memory-barriers.html) | 屏障配对、控制依赖、内存访问顺序 |
| [KVM API](https://docs.kernel.org/virt/kvm/api.html) | `KVM_IOEVENTFD`、`KVM_IRQFD`、内存区域 |

QEMU 源码：

| 路径 | 重点 |
|---|---|
| [`hw/virtio/virtio.c`](https://github.com/qemu/qemu/blob/master/hw/virtio/virtio.c) | `virtio_set_status`、`virtio_reset`、`virtio_validate_features`、`virtqueue_pop/fill/flush`、`virtio_notify`、`virtio_queue_split_set_notification` |
| [`hw/virtio/virtio-pci.c`](https://github.com/qemu/qemu/blob/master/hw/virtio/virtio-pci.c) | `virtio_pci_notify_write`、PCI transport |
| [`hw/virtio/virtio-rng.c`](https://github.com/qemu/qemu/blob/master/hw/virtio/virtio-rng.c) | `virtio_rng_device_realize`、随机数队列 |
| [`hw/virtio/virtio-qmp.c`](https://github.com/qemu/qemu/blob/master/hw/virtio/virtio-qmp.c) | `qmp_x_query_virtio_status`、队列观测 |
| [`hw/net/virtio-net.c`](https://github.com/qemu/qemu/blob/master/hw/net/virtio-net.c) | `virtio_net_tx_bh`、重新开启通知后的检查 |

历史邮件：

- [2011-05-04: virtio and vhost-net performance enhancements](https://lkml.rescloud.iu.edu/hypermail/linux/kernel/1105.0/01755.html)
- [2011-05-19: virtio: event index interface](https://lkml.rescloud.iu.edu/1105.2/02481.html)
- [2011-05-04: virtio_net: delay TX callbacks](https://lkml.rescloud.iu.edu/hypermail/linux/kernel/1105.0/01768.html)
- [2011: v2 performance results / series](https://lwn.net/Articles/443936/)
- [2011-11-08: virtio-spec: flexible configuration layout](https://lists.openwall.net/linux-kernel/2011/11/08/519)
- [2026-09: virtio: avoid hanging forever in reset (RFC)](https://lists.openwall.net/linux-kernel/2026/09/02/151) 与 [MST 的回复](https://lists.openwall.net/linux-kernel/2026/09/02/974)
