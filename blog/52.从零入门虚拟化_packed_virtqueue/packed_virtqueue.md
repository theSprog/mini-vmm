# 从零入门虚拟化：52. Packed Virtqueue

VirtIO 1.0 使用 split virtqueue，VirtIO 1.1 引入 packed virtqueue。两者传递的是同一种东西：Driver 提供 buffer，Device 取得 buffer 并处理，再把完成信息交还 Driver。

Packed 改变的不是请求的生命周期，而是双方在共享内存中表达提交和完成信息的方式。本章先把它当成一个实际运行的队列，理解指针如何推进，再解释为什么规范需要 AVAIL、USED、wrap counter、Buffer ID 等概念。最后回到 mini-vmm，看这种布局到底节省了什么。



## 1. 一次请求的四次转换

暂且假设每个请求只占一个描述符、按顺序完成，且指针尚未越过环尾。

Driver 和 Device 各自需要记录两个位置：

| 所属 | 本文命名 | 含义 |
| --- | --- | --- |
| Driver | D_avail | 下一个发布可用描述符的位置 |
| Device | V_avail | 下一个读取可用描述符的位置 |
| Device | V_used | 下一个写入完成描述符的位置 |
| Driver | D_used | 下一个读取完成描述符的位置 |

这四个位置是双方各自在私有状态中维护的**逻辑游标**，不是 packed ring 共享内存中的四个 index 字段，也不要求源码中恰好存在四个同名变量。

设四根指针最初都为 0。一次请求的完整生命周期如下：

| 操作 | D_avail | V_avail | V_used | D_used | 请求的逻辑状态 |
| --- | ---: | ---: | ---: | ---: | --- |
| 初始 | 0 | 0 | 0 | 0 | Free |
| Driver 提交 | 1 | 0 | 0 | 0 | Available |
| Device 取走 | 1 | 1 | 0 | 0 | In-flight |
| Device 完成 | 1 | 1 | 1 | 0 | Used |
| Driver 回收 | 1 | 1 | 1 | 1 | Free |

也就是四种状态、四根指针、四次转换：

- D_avail 推进，将 Free 变成 Available。
- V_avail 推进，将 Available 变成 In-flight。
- V_used 推进，将 In-flight 变成 Used。
- D_used 推进，将 Used 变成 Free。

当请求按顺序完成时，可以把队列中的四个区间直接画出来：

![四根游标与环上的四个逻辑区间](./assets/images/four-cursors.svg)

图中 D_used 到 V_used 是等待回收的完成信息，V_used 到 V_avail 是已经取走但尚未完成的请求，V_avail 到 D_avail 是尚未取走的请求，其余是可供 Driver 使用的空间。

这个四状态模型说明了协议的基本运行方式。不过后面引入 descriptor chain、批量完成和乱序完成后，必须进一步区分**环上的槽位**与**槽位最初描述的请求对象**：二者并不是永久绑定的。



### 1.1 什么时候队列满？

假设队列有 N 个描述符槽位。在按槽位计数的意义上：

```text
N = Free + Available + In-flight + Used
```

对 Driver 来说，能否提交新请求只取决于 D_avail 与 D_used 之间尚未回收的槽位数。Device 取走请求并不立即释放槽位，Device 完成但 Driver 尚未回收时也没有释放可用容量。

Linux 维护 `num_free`，开始为 N。若直接描述符链占 k 个槽位，提交前要求 `num_free >= k`，成功提交后减少 k；Driver 回收该请求后才增加 k。

因此：

- 队列满：`num_free == 0`。
- 请求放不下：`num_free < required_descs`，即使队列尚未完全满。
- 间接描述符在主环上只占一个槽位。

Packed 的直接链在环的逻辑顺序上连续，可以跨过数组尾部。如果 N=8，空闲位置依次为 6、7、0、1，那么一个需要三个槽位的请求可以使用 6、7、0；不需要寻找物理数组中另一整块连续空间。



### 1.2 同一个队列上的并发

同一个 virtqueue 的 Driver 内部状态不只是一根生产指针，还包括 `num_free`、Buffer ID 空闲表、待回收请求的记录等。

假如两个 CPU 同时看见剩余四个槽位，一个要提交三个，另一个要提交两个，二者都通过检查，就可能预留重叠位置或超过容量。仅将 `num_free` 改成原子变量，并不能自动使整个提交事务正确。

Linux 的 `virtqueue_add_sgs()` 等 API 要求调用者避免未明确允许的同队列并发操作。例如 virtio-blk 用每个 virtqueue 自己的 spinlock 保护提交和回收；virtqueue API 本身并不为这些操作自动提供通用的多生产者锁。

这不意味着 I/O 必须串行执行。多个请求可以依次进入同一个队列，然后同时处于 In-flight 状态；不同 virtqueue 也可以并行提交。Driver 与 Device 之间则依靠共享内存的所有权、flags 发布和内存序协议协调，不需要共享一把 Guest spinlock。



## 2. Split 和 Packed 到底改变了什么？

Split 的共享内存分成三块：

| 内存区域 | 写入方 | 内容 |
| --- | --- | --- |
| Descriptor Table | Driver | N 个描述符，记录 buffer 地址、长度、访问方向与链 |
| Available Ring | Driver | 描述符链头的下标及 avail.idx |
| Used Ring | Device | 完成的链头下标、写入长度及 used.idx |

Split 也可以用前述四根逻辑指针理解，但 avail.idx 与 used.idx 是可共享读取的生产索引；Driver 和 Device 另有本地消费位置。

Device 取请求时，通常先确定 Available Ring 中是否有新条目，再读取该条目中的描述符下标，再取得 Descriptor Table 中的内容。这些访问存在地址依赖。硬件实现中，它们可能形成多次串行 PCIe 内存读取；软件实现中则涉及更多共享元数据访问和缓存行通信。实际代价取决于预取、批处理及实现，不能将每一步直接等同于一笔独立 DMA 事务。

Packed 将描述 buffer、表示 Available、返回 Used 的信息合并到一张双方读写的 descriptor ring 中。

![相同队列大小下，Split 与 Packed 的元数据布局和大小](./assets/images/layout.svg)

**Split Virtqueue**

```c
/* Descriptor Table — 每项 16 Bytes */
struct vring_desc {
    __virtio64 addr;
    __virtio32 len;
    __virtio16 flags;
    __virtio16 next;
};

/* 
sizeof(struct vring_avail) = 4 Bytes。
N 个环条目 = 2N Bytes。
加上末尾预留的 used_event = 2 Bytes。
*/
struct vring_avail {
    __virtio16 flags;    /* 2 Bytes，固定头部 */
    __virtio16 idx;      /* 2 Bytes，固定头部 */
    __virtio16 ring[];   /* N 个条目，每项 2 Bytes */
};

/* Used Ring Element — 每项 8 Bytes */
struct vring_used_elem {
    __virtio32 id;
    __virtio32 len;
};
```

**Packed Virtqueue**

```c
/* Descriptor Ring — 每项 16 Bytes */
struct vring_packed_desc {
    __le64 addr;
    __le32 len;
    __le16 id;
    __le16 flags;
};
```

忽略固定头部、event 字段及对齐，Split 每个队列槽位约需 16+2+8=26 字节；Packed 约需 16 字节。在相同 N 下，两者最多都管理 N 个主环描述符，并非 Split 有 N 个 avail 和 N 个 used 槽位就能同时容纳 2N 个未回收请求：它们引用同一批描述符资源。

若仅固定队列元数据的内存预算，理论上的描述符容量比例为 26/16=1.625；实际还要受设备允许的队列大小、对齐、环外描述符和其他资源限制。Packed 降低的是元数据冗余与查找开销。



### 2.1 实际描述符格式

```c
/* Split Virtqueue */
struct vring_desc {
    __le64 addr;
    __le32 len;
    __le16 flags;
    __le16 next;
};

/* Packed Virtqueue */
struct vring_packed_desc {
    __le64 addr;
    __le32 len;
    __le16 id;
    __le16 flags;
};
```

两种描述符均为 16 字节。Packed 删除了存放另一个描述符下标的 `next` 字段，增加了 Buffer ID。

| 字段 | Available 描述符 | Used 描述符 |
| --- | --- | --- |
| addr | Device 访问 buffer 的地址（按 transport 与地址转换特性解释） | 不使用 |
| len | buffer 或 indirect table 的长度 | 对应完成信息中的设备写入长度 |
| id | 请求的 Buffer ID，直接链中取自最后一项 | 返回 Buffer ID |
| flags | NEXT、WRITE、INDIRECT 和 AVAIL/USED 等 | 完成状态及规范定义的相关标记 |

Packed 仍然有 NEXT **标志位**，只是没有 NEXT **字段**：

```c
#define VRING_DESC_F_NEXT          1
#define VRING_DESC_F_WRITE         2
#define VRING_DESC_F_INDIRECT      4

#define VRING_PACKED_DESC_F_AVAIL  7
#define VRING_PACKED_DESC_F_USED   15
```

前三个宏是掩码，后两个宏是 bit 位置。Packed 的直接 descriptor chain 在环上连续，NEXT=1 表示还有下一项，下一项的位置就是当前槽位加一（环尾回绕）。NEXT=0 表示链结束。Buffer ID 负责识别请求，不负责决定链的边界。

transport 仍能使用三个地址配置 virtqueue：descriptor area、driver area、device area。Split 对应 Descriptor Table、Available Ring、Used Ring；Packed 对应 Descriptor Ring 和两个 Event Suppression 结构。

Packed 的 Queue Size 最多为 32768，环本身不要求大小是 2 的幂；仍需遵守 transport 和设备的约束。Split 的 16 位共享 idx 与数组取模规则则要求队列大小为 2 的幂。



## 3. 四种逻辑状态，为什么只发布两种？

Available、In-flight、Used、Free 并不是 flags 中四个独立编码。回到第一圈、单描述符、顺序完成的例子：

| 操作 | AVAIL | USED | 谁修改共享描述符？ |
| --- | ---: | ---: | --- |
| 初始化 | 0 | 0 | 初始化过程 |
| Driver 发布 | 1 | 0 | Driver |
| Device 取走 | 1 | 0 | 不修改 |
| Device 完成 | 1 | 1 | Device |
| Driver 回收 | 1 | 1 | 不修改 |

Device 取走请求时只推进自己的 avail 游标；Driver 回收请求时只更新自己的 used 游标、请求账本和空闲计数。没有必要为这两次内部转换额外修改共享 descriptor flags。回收后原来的 bits 仍留在内存，逻辑上该槽位已经可再利用。

这里说的共享信息发布不是 kick 或 interrupt；是否需要产生实际通知，由独立的 Event Suppression 协议决定。

一种朴素替代方案完全可以用两位编码四个状态，代价是每个转换都写共享标记。如果只需要区分提交与完成，并且所有描述符都写回，甚至单 bit 就够：

```text
0: 属于 Driver，空闲或已完成
1: 属于 Device，已提交或正在处理
```

Driver 还要结合自己是否有未回收请求来识别初始或已回收的 0。这不是假想：2017 年 [Packed Ring v2 提案](https://marc.info/?l=linux-virtualization&m=150055600927143&w=1) 中确实采用了 `DESC_HW` 单 bit 表示所有权。

2018 年 2 月，Halil Pasic 在[审阅 v8 规范提案时](https://lists-archive.oasis-open.org/archives/original/virtio/201802/msg00058.html)，提出了两个问题：怎样识别 Free 描述符，以及为什么已有实验代码能用一个 flag 而 Packed 需要 wrap counter。MST 在[回复](https://lists-archive.oasis-open.org/archives/original/virtio/201802/msg00060.html)中说明，如果不支持 scatter-gather 且每项描述符都会写回，一个 flag 足够；要支持 scatter-gather 或 IN_ORDER 中跳过描述符的完成优化，才需要轮次机制。

因此，减少额外共享写入是合理的成本解释，但**历史资料直接确认的关键动机，是让 Device 可以跳过逐项完成写回，又不把旧标记误认成新请求**。没有必要将四次与两次写操作的理论比较说成社区曾做过的独立性能测量。



## 4. Descriptor Chain：提交占多项，完成只占一项

假设一个请求 A 含四个 buffer，正好使用队列长度为 4 的主环。第一圈 Driver 发布的 flags 是：

| 槽位 | flags（十六进制） | AVAIL | USED | NEXT |
| --- | --- | ---: | ---: | ---: |
| 0 | 0x0081 | 1 | 0 | 1 |
| 1 | 0x0081 | 1 | 0 | 1 |
| 2 | 0x0081 | 1 | 0 | 1 |
| 3 | 0x0080 | 1 | 0 | 0 |

假设四个 buffer 都只供 Device 读取，省略其它 flags。最后一个描述符的 Buffer ID=1（规范在链尾提供 ID；Linux 也会在链上的每个描述符中写相同 ID，但不能以此替代 NEXT 判断链结束）。

Driver 在请求私有状态中记录 ID=1 对应的描述符数量为 4。Device 顺序读取四个槽位，通过 NEXT=0 知道链结束，从最后一项取得 ID，将 buffer 地址、长度、ID 和槽位数量保存在请求内部。

于是 D_avail 和 V_avail 都推进了 4 项。

当 A 完成时，Device 不需要分别报告四个 buffer fragment。只在当前 V_used 指向的位置写入一个完成描述符，包含 ID=1 和完成长度，再将 V_used 推进 4 项。

在这个只有一个请求的例子中，完成描述符写在槽位 0。对于只读 buffer，完成长度可以是 0；首圈的完成状态位为 0x8080。其余三个描述符未被改写。

Driver 只从 D_used 位置获取一个 Used 描述符，依据 Buffer ID=1 查出请求 A 占 4 项，回收全部 buffer 资源、释放四个槽位并推进 D_used。Driver 不需要读取链尾残留的状态位来逐项确认完成。

因此，一条长度为 k 的直接链可以描述为：

| 操作 | 推进的逻辑游标 | 推进量 |
| --- | --- | ---: |
| 提交 | D_avail | k |
| 取出 | V_avail | k |
| 完成 | V_used | k |
| 回收 | D_used | k |

**Device 写入的完成描述符个数是 1，used 侧推进的槽位个数是 k。两者不是同一个量。**

该行为由 VirtIO 规范 §2.8.5、§2.8.6 定义，不要求协商 IN_ORDER 才可使用直接链的单项完成信息。这里也只是省略完成元数据写回，Device 仍然必须读取处理所需的描述符并完成实际数据操作。



## 5. Wrap counter：如何安全留下旧标记

继续前面的四槽位示例。A 被回收后，四个槽位的逻辑状态都是 Free，但 AVAIL/USED 仍可能为：

```text
[11] [10] [10] [10]
```

假如只有一个所有权 bit，则类似于：

```text
[0] [1] [1] [1]
```

此时 Driver 开始下一圈，只提交一个新的单描述符请求 B 到位置 0。如果继续用 1 表示 Available，Device 读取 B 后走到位置 1，就无法从那里尚未修改的 1 判断它是上一圈遗留的信息，还是本圈刚发布的新请求。即使 Driver 后来真的向位置 1 写入一个新请求，也可能仍然写相同的 1。

在只依靠该标记轮询的协议下，可以让 Device 或 Driver 逐个清除跳过的槽位，也可以用额外共享元数据协调。Packed 选择给标记增加轮次信息，使得无需逐项清除。



### 5.1 每根逻辑游标带有自身的轮次

将逻辑游标抽象为：

```c
struct cursor {
    uint16_t index;
    bool wrap;
};
```

初始化为 (0,1)。每次跨过环尾：

```c
if (++cursor.index == queue_size) {
    cursor.index = 0;
    cursor.wrap ^= 1;
}
```

wrap 是一位奇偶标记，第一圈为 1，第二圈为 0，第三圈又为 1。不是无限递增的绝对圈数。

四根游标独立推进，因此逻辑上每根都具有轮次信息。规范正式命名的 Driver Ring Wrap Counter 和 Device Ring Wrap Counter 对应双方写入描述符的位置（D_avail 和 V_used）；读取方也必须能识别自己期待的代际，例如实现中用消费指针和相应 wrap，或等价方法。Linux 的具体字段不必与该抽象一一对应：例如 packed Driver 侧的 `next_avail_idx` 与 `avail_wrap_counter`，以及包含位置和轮次的 `last_used_idx`。

### 5.2 两个标志位如何解释？

| 圈 | wrap | Available（A,U） | Used（A,U） |
| --- | ---: | --- | --- |
| 第一圈 | 1 | 10 | 11 |
| 第二圈 | 0 | 01 | 00 |
| 第三圈 | 1 | 10 | 11 |

Driver 发布时，AVAIL 取 D_avail 的 wrap，USED 取其反。Device 完成时，两位取 V_used 的 wrap。

Device 根据 V_avail 的期望轮次判断下一个槽位：

```c
is_avail = (avail == expected_wrap &&
            used  != expected_wrap);
```

Driver 根据 D_used 的期望轮次判断下一个完成槽位：

```c
is_used = (avail == expected_wrap &&
           used  == expected_wrap);
```

仅比较 AVAIL 和 USED 是否相等不是充分条件：初始化的 00 就是反例。必须结合轮次（或实现提供的等价代际判定）。

![单项写回、旧标记以及下一圈的读取判断](./assets/images/wrap-chain.svg)

B 在第二圈的位置 0 发布为 01，Device 取走 B 后来到位置 1，期待的 Available 仍为 01。旧 A 留下的 10 便不符合条件。

这样，跳过的 99 个槽位也可以保留旧内容；当 Driver 真正再次使用它们时，再写入新一圈的标记。协议的容量限制保证 Producer 不会越过尚未安全回收的槽位，因此不需要记录无界的代数。

### 5.3 空与满

从 Driver 的角度看，若 D_avail 与 D_used 的 index 相等：

- wrap 相等：所有已发布槽位已被回收，即空。
- wrap 相反：生产游标领先一整圈，即满。

这里的空指没有未回收描述符，并非 Device 的待处理队列为空。后者由 V_avail 与可用发布状态决定。

Linux 实际维护空闲计数，更方便直接判断多描述符请求是否放得下。

## 6. 乱序完成：Buffer ID 与槽位位置解耦

没有协商 VIRTIO_F_IN_ORDER 时，Device 必须按环上的顺序开始取出请求，但可以乱序完成它们。

例如 Driver 提交三个请求：

| 请求 | Buffer ID | 原始槽位 |
| --- | ---: | --- |
| A | 0 | 0、1 |
| B | 1 | 2 |
| C | 2 | 3 |

Device 已经把三条请求所需的元数据全部取出，随后实际完成顺序为 C、A、B。

![不同长度的请求乱序完成时，Used 信息覆盖哪些位置](./assets/images/out-of-order.svg)

Device 在自己的 V_used 位置写完成记录，而不是原请求首个描述符的位置：

1. C 占 1 项，先完成，写槽位 0（ID=2），V_used 推进到 1。
2. A 占 2 项，后完成，写槽位 1（ID=0），跳过槽位 2，V_used 推进到 3。
3. B 占 1 项，写槽位 3（ID=1），V_used 推进到 4。

Driver 以 D_used 的顺序读取，拿到 ID=2 便回收 C，并释放 1 个主环槽位；拿到 ID=0 便回收 A 并释放 2 个槽位；不需要保留原来的物理映射。

Device 为什么可以覆盖 A 的旧描述符而 A 还在运行？因为 Device 在取走 A 时已取得并保存了随后处理所需的元数据，实际操作的 Buffer 与描述符所在的槽位不是同一个对象。A 的 Buffer 必须保持有效直到 A 完成，但 A 的原始 ring 元数据不必保留。

这就是 Buffer ID 的真正意义。Split 的 Used Ring 可以使用原来仍有效的描述符链头下标作为身份；Packed 的完成位置不是原提交位置，所以必须返回独立的请求 ID。

请特别注意：前面的四个区间是**按序、等长示例中的槽位记账模型**。一旦发生乱序完成，不能把某个原始槽位目前落在哪个区间，当作它最初所属请求的生命周期。用 Buffer ID 管理请求，用累计描述符数量管理 ring 容量。

Device 必须保证用于写回的槽位不覆盖尚未安全取得的提交信息。按消费顺序取走描述符，完成计数不超过已取走的描述符总数，为连续的 used 输出区间提供了基础；具体实现还需保证并发处理和元数据生命周期正确。



### 6.1 IN_ORDER：多个请求也可以合并完成

如果协商 VIRTIO_F_IN_ORDER，Device 承诺按 Driver 发布顺序使用 buffer。这样就可以进一步将多个独立请求的完成合并到一个 Used 描述符中。Device 写入最后一个 buffer 的 ID，然后按整批所占的描述符数量推进；Driver 根据自己记录的顺序和 ID 计算批量完成的范围。

例如提交 A、B、C，Device 可以只写回 C 的 ID 来表示这一批请求完成，Driver 据此回收 A、B、C。规范要求没有独立 Used 描述符的被跳过 buffer 视为完整使用。

这里的普通乱序完成与 IN_ORDER 的对外语义不能混用；协议保证的是 buffer 使用顺序，不宜据此推断设备所有内部执行步骤都绝对串行。

注意两种优化的区别：

- 普通直接 chain：一个请求中的多个描述符，只写回一条完成记录。
- IN_ORDER 批处理：多个按序完成的独立请求也可只写回一条完成记录。

前者不需要 IN_ORDER，后者才依赖其顺序保证。



## 7. Indirect Descriptor：主环容量与 scatter-gather 数量分离

假设一个 virtio-blk 读请求需要三段 buffer：16 字节请求头、4096 字节数据区、1 字节状态区。使用直接链需要三个主环槽位。

协商 VIRTIO_F_INDIRECT_DESC 后，Driver 可以将三项描述符全部存放在环外，再用主环上的一项指向该表。

![一个主环描述符指向环外的三个 buffer 描述符](./assets/images/indirect.svg)

主环描述符：

| 字段 | 值 |
| --- | --- |
| addr | indirect table 的 device-addressable 地址 |
| len | 48，即 3 × 16 字节（不是 payload 长度） |
| id | 该请求的 ID |
| flags | INDIRECT + 对应轮次的 Available 标记 |

Indirect 描述符不能与 NEXT 组合，也不能放入 NEXT 串联的直接链中。间接表内部同样使用 packed descriptor 的 16 字节布局，但只有 WRITE 标志有效；id 与其它标志保留或忽略，由表长度确定项数。表中元素按顺序是整个 buffer 的 scatter-gather 列表，不是循环队列。仍必须满足规范、设备和实现对元素数量、方向、长度的限制。

Device 得到整张表后处理请求；完成时写回主环中的一个 Used 描述符。间接表不会被 Device 改写成 Used ring。

| 操作 | 直接链（3 项） | Indirect（3 项表） |
| --- | ---: | ---: |
| D_avail 推进 | 3 | 1 |
| V_avail 推进 | 3 | 1 |
| V_used 推进 | 3 | 1 |
| D_used 推进 | 3 | 1 |

N=256、每个请求四个描述符时，直接链的最大未回收请求数为 64；使用每个请求一个 Indirect 主环项时，理想容量为 256。假设所有请求长度相同、间接表分配成功且不受其它资源限制。

Indirect 不是凭空减少元数据，而是把 scatter-gather 表从容量有限的 ring 移到环外，付出分配、映射、额外间接内存访问的成本换取有效队列深度。这也意味着 Driver 回收请求前必须保持 indirect table 和所引用 buffer 的有效性。

在 Linux 中，协商了 indirect 且条件合适时，多段请求通常会优先尝试 indirect；失败或不适合时可能回退到直接链，不能把它理解为无条件的强制路径。Split 同样支持 indirect，主要区别在于表项格式和遍历规则。



## 8. 内存序：整条链只有一个发布门槛

Driver 和 Device 可以同时运行。对于单个描述符，先写入地址、长度等内容，再通过适当的写屏障发布 flags；Device 先观察到本圈 Available，再通过对应的读取顺序保证读到正确内容。这与共享内存中的 release/acquire 发布原则一致，但真实设备需要使用适合 transport 和平台的内存屏障，不能简单以 CPU 之间的软件屏障替代 DMA 所需的顺序保证。

对于一条多项直接 chain，如果 Driver 逐项写好后立即发布每项，Device 可能看到链首已经 Available，随后读到尚未初始化的链尾。

解决办法是最后发布首项。Driver 先写整条链的所有数据字段及后续项的 flags，最后执行屏障，再写首项 flags。

![首个描述符作为整条链的发布门槛](./assets/images/publication.svg)

概念伪代码：

```c
/* 概念示例；省略字节序、DMA 映射和错误处理 */
desc[0].addr = addr0;
desc[0].len  = len0;

desc[1].addr  = addr1;
desc[1].len   = len1;
desc[1].flags = flags1;

desc[2].addr  = addr2;
desc[2].len   = len2;
desc[2].id    = buffer_id;
desc[2].flags = flags2;

virtio_wmb(...);
desc[0].flags = flags0;
```

后续项也必须初始化自己的 FLAGS（包括 AVAIL、USED、NEXT、WRITE），因为它们仍然是完整的 packed descriptors。先写入尾部 flags 不意味着将尾部作为独立请求发布；Device 按顺序检查下一条请求的首项，首项不可用时不会越过它。

如果链跨越环尾，尾部项的 AVAIL/USED 应使用对应位置的下一圈 wrap，而不是整条链都使用同一个轮次值。

同一原则可以推广到批量发布：在保证完整性所需的场景下，先安排后续记录，再发布首条记录作为批量可见的门槛。Device 回写完成信息时也必须保证地址访问、结果和长度等在 Used 状态发布前按要求完成。mini-vmm 的 `vq_flush` 使用延迟首个完成标志的方式发布一批结果。



## 9. 双向通知抑制

共有两种通知，但产生通知的不是四根指针中的每一个，而是两根生产指针对应的发布动作：

| 生产行为 | 可能的通知 | 控制结构 | 谁写控制结构 |
| --- | --- | --- | --- |
| D_avail 发布新请求 | Driver → Device kick | Device Event | Device |
| V_used 发布完成信息 | Device → Driver interrupt | Driver Event | Driver |

V_avail 取走、D_used 回收不产生对应请求的完成/提交通知。消费者可以在自己持续轮询时要求暂时抑制对方通知。

Packed 在 Descriptor Ring 之外为每个 virtqueue 保留两个 Event Suppression 结构，各 4 字节：

```c
struct vring_packed_desc_event {
    __le16 off_wrap;
    __le16 flags;
};
```

命名按照写入方：Driver Event 是 Driver 写的，用来控制 completion interrupt；Device Event 是 Device 写的，用来控制 submission kick。两种结构彼此独立。

| flags | 含义 |
| ---: | --- |
| 0 / ENABLE | 请求正常通知 |
| 1 / DISABLE | 抑制通知 |
| 2 / DESC | 当生产者发布指定位置时要求通知，需协商 VIRTIO_F_EVENT_IDX |

`off_wrap` 的低 15 位是 ring offset，高 1 位是该位置所在轮次的 wrap。例如 (3,1) 编码为 0x8003。位置 3 在每一圈都会出现，因此仅给出 offset 不足以区分目标的代际。

通常，Device 将 V_avail 的下一个等待位置写入 Device Event，控制 D_avail；Driver 将 D_used 的下一个等待位置写入 Driver Event，控制 V_used。也可根据合适的协议策略指定其它有效目标（如有意批量消费）。所谓 wrap=1 指目标属于 wrap 为 1 的一圈，不是绝对的第一圈。



### 9.1 DESC 判断的是发布区间，而不是静态大小关系

例如，Device 期待 (3,1) 位置上的新请求。Driver 本次发布位置 3、4，生产指针从 3 推进到 5，那么这次新发布区间为 [3,5)，包含目标 3，需要通知（在其它检查满足的情况下）。

Driver 的下一次发布区间 [5,6) 不再经过目标，不需要重复 kick。相应地，Device 批量返回完成描述符时也要按照实际推进的槽位区间判断目标是否被经过，包括 chain 和批量完成所跳过的空间。

一种适用于 mini-vmm 的计算方法是将两圈映射到一个长度为 2N 的循环坐标上：

```text
position(index, wrap=1) = index
position(index, wrap=0) = N + index
```

设 old 与 new 为上次检查的生产位置和本次新生产位置，event 为目标。在单次发布区间长度已知且不超过一圈的前提下，可用模 2N 的无符号距离表达：

```text
delta = (new   - old + 2N) mod 2N
dist  = (event - old + 2N) mod 2N
need_event = (dist < delta)
```

这只是对半开区间语义的一种直观实现，实际 Linux 源码可能通过 `vring_need_event()` 等等价的回绕变换计算。若本次没有发布，delta=0，不会命中事件。



### 9.2 ENABLE 与 DESC：少的是重复 kick

假设 Device 处理完当前队列，允许 Driver 通知自己，准备等待 Host 调度。

若采用 ENABLE，在 Device 尚未运行并重新抑制 kick 的窗口中，Driver 可能分别提交三个请求并分别检查通知，从而产生三次 kick。若 Device 用 DESC 指定下一个尚未发布的位置，同一窗口内只有第一次发布经过该目标，后续增量不再命中。

这里的“每次”指实际执行一次通知判断的提交或提交批次；批处理、门铃合并及 transport 会改变实际 VM exit 数。DESC 并不保证整个进程永远只发生一次 kick，也不通过修改描述符直接发送通知。

mini-vmm 上能看到这类差异：简单使用 ENABLE 的版本功能正确，但高队列深度下平均每次 I/O 的 exit 和中断计数偏高。



### 9.3 撤销通知抑制时的丢失唤醒

如果消费者先检查队列为空，再启用通知、进入休眠，生产者恰好在检查与启用之间提交工作，并且看见旧的 DISABLE，那么没有人唤醒消费者。

正确的原则是：设置新的通知策略，执行适当内存屏障，再次检查是否已经有能够推进工作的请求；生产者也必须保证工作发布早于检查通知控制结构。这样，要么消费者看到新工作而继续处理，要么生产者看到新的通知策略而通知。不能依赖运气掩盖两个方向的可见性问题。

该问题是一般的生产者—消费者同步问题，Split 和 Packed 都存在。



### 9.4 Rewind：预期的消费位置不总是未来的生产位置

考虑 mini-vmm 网卡收到一个网络帧，需要两个 RX buffer 才能装下。当前只有位置 3 的一个 RX buffer 已经发布，D_avail=4、V_avail=3。为简化示例，所有位置均在同一圈。

Device 取走槽位 3，发现下一槽位 4 尚不可用，且不能完成整个接收操作。若实现选择暂缓该帧、退回所取 buffer，可以将 V_avail 恢复到 3（必要时同时恢复 wrap）。不产生 Used 描述符，不推进 V_used，也不为该 buffer 发送完成中断；Driver 对这次取出再退回的操作并不需要感知。

假如 Device 此时仍用自己的 V_avail 设置 DESC Event=3 并等待新 buffer，就发生了问题：位置 3 早已发布过。Driver 后来形成的新发布区间 [4,5) 不包含 3，因此不会因为该目标而 kick Device。

![回退后的消费位置与未来生产区间错开](./assets/images/rewind-event.svg)

可以类比快递：3 号包裹已经送到，你把它放回架子等待第 4 个包裹，却告诉快递员「送 3 号时给我打电话」。对方下一次送 4 号，自然不会满足这个条件。

解决方法有两种思路：

- mini-vmm 的做法：写 DESC 后复查，若目标描述符本身已经 Available，就恢复 ENABLE。在该条件下，不能只依赖一次已经发生的发布事件去等待后续增加的 buffer。
- 另一种可能的设计：记住 rewind 前遇到的第一个尚不可用位置，例如 4，以它作为正确的 DESC 目标，同时维护好 wrap 与竞争期间的重新检查。这是可以考虑的替代思路，不是本章所声称已在 mini-vmm 中实现的修改。

重新启用通知后依然需要同步与复查；对于需要多个 buffer 的接收操作，复查要能区分“已有一个不足以完成的 buffer”和“已经出现能让处理继续推进的新 buffer”，不能只见到旧 buffer 可用就无条件进入忙等。Driver 能否补充 RX buffer，还取决于其正常 refill 等上层资源机制，通知抑制并不能凭空生成 buffer。

**这是 Device 实现的通知目标错误，不是 Packed 协议自身的缺陷。** Device 将回退后的消费游标错误地视作生产者未来必将经过的位置。在 Split 的 EVENT_IDX 下，类似的游标回退与失效的通知目标同样需要正确处理。



## 10. 它到底节省了什么？

Packed 的优势不能只用“更快”概括。需要区分队列元数据、PCIe 读取的依赖链、缓存行交互，以及真正的应用性能。



### 10.1 一个 cache line 计数模型

这个小模拟采用 mini-vmm 的 virtqueue 设备代码，并在模拟 Driver 侧按 Linux 的方式写环。队列长度 256，每轮批量为 k，每个请求在主环占 1 项（如 indirect），协商 EVENT_IDX，缓存行大小为 64 字节。模型统计一方写过的行之后被另一方读取的次数。

| 每轮请求数 k | Split 每请求的搬运计数 | Packed 每请求的搬运计数 |
| ---: | ---: | ---: |
| 1 | 6.85 | 4.00 |
| 4 | 1.86 | 1.00 |
| 16 | 0.76 | 0.63 |
| 64 | 0.48 | 0.53 |

这些是模型的结果，**不是硬件 PMU 实测的缓存一致性事务次数**。模型没有完整表达具体 CPU 的 cache 状态转换、额外的预取、写合并、替换或各平台 DMA 一致性策略。

小批量时 Split 还要处理分散的索引和 avail/used 条目，再加上 event 字段；Packed 把发布和完成信息收拢在 descriptor ring 上。批量增大，固定开销被摊薄，主要剩下请求自己的元数据：

- Packed：Driver 写 16 字节描述符，Device 对环中完成记录所在的行写入相关字段。注意 Device 仅需改写规定的完成字段，并非每次必须写满 16 字节。
- Split：Driver 写 16 字节描述符、2 字节 avail 条目；Device 写 8 字节 used 条目。

在这个特定模型中，较大批量时 Packed 的双向行访问开销并不总低于 Split。硬件 Device 上更值得关注的是：能够更直接地读取描述符和可用信息，省去 Separate Available Ring 与 Descriptor Table 之间一部分依赖读取，减少实际延迟的可能性。



### 10.2 真实 guest 中的 fio

用以下命令在同一设备上切换 ring layout：

```sh
python3 tests/blk_fio.py --devices virtio-blk-pci \
    --dev-props packed=off --dev-props packed=on \
    --rw randread,randwrite --depths 1,32
```

以下是两轮记录（4 vCPU、4 KiB 随机读写；第一轮 split → packed，第二轮反向）。绝对数值随机器变化，看的是两种布局之间的关系。

| 负载 | 格式 | 每次 I/O 的 kvm_exits | 每次 I/O 的中断 | IOPS（第一轮 / 第二轮） |
| --- | --- | --- | --- | --- |
| randread depth 1 | Split | 2.71 / 2.88 | 1.18 / 1.24 | 12797 / 9978 |
| randread depth 1 | Packed | 2.95 / 2.75 | 1.25 / 1.20 | 9650 / 11087 |
| randread depth 32 | Split | 0.91 / 0.89 | 0.40 / 0.41 | 45416 / 40329 |
| randread depth 32 | Packed | 0.89 / 0.93 | 0.41 / 0.42 | 42666 / 38392 |
| randwrite depth 1 | Split | 2.51 / 2.54 | 1.18 / 1.20 | 12468 / 11632 |
| randwrite depth 1 | Packed | 2.55 / 2.56 | 1.18 / 1.21 | 12149 / 11623 |
| randwrite depth 32 | Split | 0.77 / 0.81 | 0.47 / 0.43 | 69497 / 51766 |
| randwrite depth 32 | Packed | 0.84 / 0.71 | 0.44 / 0.48 | 52219 / 82125 |

观察：

1. `dev_exits` 在原来的记录中均接近 0：ioeventfd 与 irqfd 通道避免了常规通知在 VMM 用户态处理 MMIO/PIO，但不等于所有 KVM exit 都消失。
2. 在最终实现中，两种布局的每 I/O exit 与 interrupt 计数相近，说明两种 event-index 方案在该场景下没有引入大的不同。
3. IOPS 的轮间波动不小，有的工作负载交叉反转，无法由这两轮结果推出 Packed 对软件模拟设备存在稳定的 IOPS 提升。

还有一个更有诊断价值的现象：packed Device 请求 kick 时如果总写 ENABLE，depth 32 时每 I/O 的 KVM exit 约多三成，中断约多两成，功能测试仍然通过。改为适当的 DESC 策略后计数接近 Split。

这说明**吞吐量测试可被后端 I/O、调度和负载噪声掩盖的问题，有时在按操作归一化的结构化计数中更容易看出来**。在优化这类数据平面时，应同时看延迟、exit 次数、kick 次数、中断、队列深度与吞吐，不要仅用 IOPS 判断实现是否正确或高效。



## 11. mini-vmm：为什么设备层无需理解 ring 格式？




### 11.1 抽象接口

设备层与 virtqueue 的交互只有几类动作：

| 接口 | 含义 |
| --- | --- |
| `vq_pop` | 获取一个请求及所需 buffer segments |
| `vq_push` | 返回一个请求及其完成结果 |
| `vq_flush` | 将一批完成结果发布 |
| `vq_should_interrupt` | 判断本次发布是否需要中断 |
| `vq_kick_disable` / `vq_kick_enable` | 暂停或恢复请求通知 |
| `vq_rewind` | 撤销一次尚未完成的取出操作 |

同一组接口可以根据协商的布局选择 Split 或 Packed，具体逻辑分布在各自实现文件中。设备处理网络帧、块 I/O、熵设备请求时不需要感知 desc table、idx 或 wrap 的细节。

不过请求的引用需要扩展：Split 可以用链头下标识别请求，Packed 的完成记录则需要 ID、在 ring 中占用的项数，以及 rewind 所需的取出前位置和轮次。`struct vq_ref` 将这些信息封装为设备层只持有而不解释的凭据。

这与前面建立的抽象模型相对应：设备数据面的职责是处理请求，virtqueue 的职责是管理发布、取出、完成、回收和通知语义。



### 11.2 取请求与返回请求

`vqp_pop` 以 V_avail 为起点，按相应的 wrap 检查 flags。观察到 Available 后按合适的读取语义取得其余字段；直接链以 NEXT 终止，indirect 以表长度决定项数。走过环尾时同步推进 wrap。

Device 必须把处理异步请求、生成 Used 以及 rewind 需要的信息复制到受控私有状态，而不是在请求完成时假设原提交位置仍保存原始元数据。

实现同时检查 guest 地址范围、长度溢出、描述符或分段数量界限、方向约束、chain 截断、INDIRECT 格式等。对于不可信 Driver，不能假设同一共享字段重复读取一定返回相同值；应先获取并验证所需元数据，再依据局部副本操作。无法安全继续的坏队列标为 broken，由诊断与恢复路径处理，而不是无限解析恶意链。

`vqp_push` 从 V_used 写回 ID、len 和完成标记，按引用保存的 ring 项数推进。mini-vmm 延迟一批完成记录的首项标记，并由 `vq_flush` 执行最后发布，遵守接收方顺序观察的语义。具体 flags 以及 WRITE 等完成语义必须符合规范，而不仅是把两位状态设为 Used。



### 11.3 配置与协商

mini-vmm 为软件模拟的 virtio 设备提供 `packed=on|off`，默认 off，打开后额外提供 VIRTIO_F_RING_PACKED（bit 34）。是否实际使用 packed 由双方 feature 协商决定，而不是仅由 VMM 选项决定。

- Queue Size 校验依照已协商布局：packed 可支持非 2 的幂（还需满足 transport 及设备限制）。
- 采用 `vdpa=` 的设备拒绝同时配置 `packed=`，因为 ring 格式由外部 vDPA 数据面及对应特性决定；这是 mini-vmm 的配置策略，不是 virtio 规范禁止 vDPA 使用 packed。
- 不要将 Buffer ID 当成 Device 可直接用来索引 guest 表的可信地址。协议让 Device 回传提供的 ID；Driver 用自身有效的请求账本解释它。



## 12. 测试：验证行为而不只是检查字段

单元测试用一块内存模拟 Guest Driver，覆盖如下边界场景：

| 类别 | 推荐验证点 |
| --- | --- |
| 基本往返 | 空环、单项请求、直接链、完成后按 ID 回收 |
| 环尾与容量 | 非 2 的幂环长、跨尾链、多轮回绕、当前剩余空间不足以提交整链 |
| 旧标记 | 多项直接链只回写一项，下一圈单项提交之后不读取残留尾部 |
| 乱序 | 多个不同链长的请求按不同顺序完成，used 区间与 Buffer ID 不混淆 |
| IN_ORDER | 若实现且协商该特性，检查最后 ID 对应的批量回收边界 |
| Indirect | 表长、项数、WRITE 方向；嵌套或非法 flags 被拒绝 |
| 发布 | 首项未发布时不可消费；跨圈的尾项使用正确 wrap |
| Rewind | 退回后恢复 index 与 wrap；原有标记不被误做完成记录 |
| 通知抑制 | ENABLE / DISABLE / DESC，跨圈事件，批量命中只触发当次应有的事件 |
| Rewind + Event | 已越过的目标不能阻止今后的实际通知 |
| 错误路径 | 不完整的链、长度溢出、队列越界、不可信地址、未协商的 indirect |
| 差分验证 | 同样的合法请求经 Split 和 Packed 输入，设备看见的 buffer segments 与行为一致 |


几类具体测试：

- 使用 Linux 风格的 Guest 写法作为模拟驱动，检查 Device 接口看到的行为。
- 通知抑制测试用与 Linux kick 判断相符的逻辑验证两次提交之间是否产生重复 kick，而不是仅断言 `device_event.flags` 恰好为某个数值。
- fuzz harness 用一位输入选择 Split/Packed，种子加入 direct chain、indirect 和跨环尾。
- 端到端使用未修改 Linux，在 PCI/MMIO transport 上测试 feature 协商、块设备 direct I/O 读写和重启、网卡 TAP 双向数据、参数错误。

变异测试暴露过的盲区：

| 故意修改实现 | 测试原有盲区及改进 |
| --- | --- |
| 接受长度为 0 的队列 | 仅断言启用失败不够，确认失败原因确实是队列大小 |
| rewind 丢掉 wrap | 第一圈恰好使用初值，必须补第二圈回退 |
| 忽略事件 wrap | 同圈用例无法暴露，增加跨尾批量事件 |
| DESC 改回 ENABLE | 检查第一个 buffer 通知、第二个不重复通知的行为 |
| 不执行 rewind 后的恢复策略 | 验证退回后补充的新 buffer 仍能触发必要 kick |

测试关注的不是某个内部选择是否与预期相同，而是 Guest 和 Device 共同观察到的协议语义是否正确。比如整个 RX 请求尚未完成，Device 不应把 rewind 当成一次完成通知。



## 13. 自己动手

### 13.1 确认实际 negotiated feature

在已经具备本项目构建产物的情况下，创建两块测试镜像，并使用不同布局：

```sh
truncate -s 64M p.img
truncate -s 64M s.img
build/vmm --mode linux --mem 512M \
    --drive id=p,file=p.img --drive id=s,file=s.img \
    --device virtio-blk-pci,drive=p,packed=on \
    --device virtio-blk-pci,drive=s \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

在 Guest 中确认 feature bit 34：

```sh
for d in /sys/bus/virtio/devices/*; do
    echo "$d $(cut -c35 "$d/features")"
done
```

Linux features 文件按 bit 0 起始排列，因此第 35 个字符对应 VIRTIO_F_RING_PACKED。具体哪一个设备协商了该特性，以 Guest 可见的协商结果为准。



### 13.2 用计数找问题

用 fio 脚本分别跑 packed=off 和 packed=on，先比较每 I/O 的通知、KVM exit、中断，再比较 IOPS；改变两种布局的测试先后顺序，增加重复次数。

可以在测试版本中故意将 `vqp_kick_enable` 的 DESC 替换为 ENABLE，预期该改变通常不破坏基本功能，但在某些批量/调度场景下会产生更多通知。具体数值以实际测量为准。

进一步查看 rewind 场景：让请求需要多个 RX buffer、暂时只提供一部分，再补足。观察 Device 的消费位置、wrap、Event 目标及 Driver 的新发布区间，判断通知失效究竟来自目标选择错误还是通知重启窗口的竞态，而不是仅凭日志时间相近猜测原因。



## 结语

Packed 并没有改变 virtqueue 的本质。Driver 发布 buffer，Device 取走并完成，Driver 回收。它改变的是如何表达这些信息：共享 descriptor ring、带轮次的游标、独立的 Buffer ID、直接链跳过完成写回，以及更紧凑的双向 Event 结构。

学习这套机制最有用的起点，是四个逻辑指针；最容易出错的地方，则是把环槽位、请求对象、共享 flags 三者混成同一套状态。

如果以后审阅 virtio/vhost patch，可以从几个不变量出发：新请求是否有足够空间并完整发布；Device 是否保护已取走请求的元数据和 buffer 生命周期；完成是否依据正确的 Buffer ID 和 slot 数推进；跨环尾和 rewind 是否同时恢复相关代际；Event 目标是否仍在未来新发布区间中。

这些不变量与实际性能观测相结合，比单纯记忆某个 flag 或 API 更有价值。



## 参考资料

- [OASIS VirtIO 1.3 规范](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)，§2.7（Split）、§2.8（Packed），尤其是 §2.8.1–2.8.2（wrap 与 polling）、§2.8.5–2.8.8（scatter-gather、chain、indirect、IN_ORDER）及 Event Suppression、请求发布部分。
- [2017 Packed Ring v2 历史讨论](https://marc.info/?l=linux-virtualization&m=150055600927143&w=1)：早期 DESC_HW 单 bit 设计。
- [2018 Halil Pasic 对 v8 提案的审阅](https://lists-archive.oasis-open.org/archives/original/virtio/201802/msg00058.html) 及 [MST 回复](https://lists-archive.oasis-open.org/archives/original/virtio/201802/msg00060.html)：单 bit、Free 状态、scatter-gather 和 IN_ORDER 跳过写回的关系。
- [VirtIO TC: add packed ring layout support](https://github.com/oasis-tcs/virtio-spec/issues/3)：提案记录。
- [Linux: include/uapi/linux/virtio_ring.h](https://github.com/torvalds/linux/blob/master/include/uapi/linux/virtio_ring.h)，`vring_packed_desc`、`vring_packed_desc_event` 及 flags。
- [Linux: drivers/virtio/virtio_ring.c](https://github.com/torvalds/linux/blob/master/drivers/virtio/virtio_ring.c)，packed 的 add/get/kick、间接描述符、空闲计数，以及 API 的并发约定；内核实现会随版本演进，函数命名与抽象游标不必严格一一对应。
- [Linux: drivers/block/virtio_blk.c](https://github.com/torvalds/linux/blob/master/drivers/block/virtio_blk.c)，每 VQ 锁与提交/回收的调用者同步。
