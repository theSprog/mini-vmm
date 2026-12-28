# 从零入门虚拟化：VirtIO 实现篇

VirtIO 的规范描述的是两个守规矩的参与者怎样协作。写 VMM 的人面对的却是另一个问题：环在 Guest 内存里，内容由 Guest 决定，而且我们读它的时候 Guest 还能继续改它。驱动可能有 bug，可能正在崩溃，也可能就是想看看 VMM 会不会越界。

所以这一篇有两条线。第一条是让没改过的 Linux 驱动绑上来，从 `/dev/hwrng` 读到数据；第二条是让一个处处违反规范的驱动也伤不到 VMM，并且在它写 0 复位之后，设备还能恢复正常。第一条线的工作量比想象中小，第二条线决定了代码为什么长成现在这个样子。

实现的范围是 VirtIO 1.x 的 modern PCI transport、split virtqueue，加上一个 virtio-rng 设备。选 rng 是因为它只有一条队列、只有设备往 Guest 写这一个方向，没有自己的配置字段，transport 和队列的问题不会和业务逻辑混在一起。

## 一、代码怎么分层？

先想一个反面的写法：把一切写进 `virtio-rng-pci.c`。寄存器的 switch、队列的遍历、`getrandom()` 都在一个文件里，几百行就能跑通。接下来写 virtio-blk 时，前两部分要原样抄一遍；以后支持 virtio-mmio 时，第一部分又要再写一遍，每个设备一份。

这几部分变化的原因不同，所以按变化的原因切开：

![四层代码各自回答的问题](./assets/images/layers.svg)

| 文件 | 换成什么时它才需要改 |
|---|---|
| `src/virtio/pci_transport.c` | 换一种接入方式，例如 MMIO |
| `src/virtio/virtio.c` | 状态机或 feature 协商的规则变了 |
| `src/virtio/rng.c` | 换一种设备 |
| `src/virtio/virtqueue.c` | 换一种环的格式，例如 packed |

`virtqueue.c` 最底层，也最独立：它不知道 PCI，不知道锁，连 GPA 怎么变成 HVA 都是调用方给的一个函数指针（`struct vq_mem`）。这样做的直接收益是单元测试可以拿一块普通数组冒充 Guest 内存，由测试代码扮演驱动，不需要 KVM；fuzz 也能直接喂它。

上下两个方向的调用不对称。往下是普通函数调用，往上都经过函数指针：`virtio.c` 要发通知时调 `vd->transport->notify_queue()`，它不知道背后是 MSI-X 还是 INTx。

## 二、怎样让 Linux 认出它？

### 2.1 一张 PCI 身份证

Linux 的 `virtio_pci` 驱动按 vendor ID `0x1AF4` 匹配，device ID 是 `0x1040` 加上 virtio 设备类型。熵设备的类型是 4，所以是 `0x1044`。

有两个字段容易漏：revision 填 1，subsystem device ID 填 `0x40`。规范建议 non-transitional 设备的 revision 至少为 1、subsystem device ID 至少为 `0x40`，这样只认识旧接口的驱动不会误绑上来。class code 填 `0xFF`（未定义类），因为 virtio 驱动从不看它。

### 2.2 capability：告诉驱动寄存器在哪里

BAR0 有 16 KiB，分成四页：

```text
BAR0（MMIO）
  0x0000  common configuration    status、feature、队列参数
  0x1000  ISR status              读即清零
  0x2000  device-specific config  rng 没有，留一个空窗口
  0x3000  notification            队列 i 的 doorbell 在 0x3000 + 4 * i
BAR1（MMIO）
  MSI-X table 和 PBA
```

四个结构加起来不到 100 字节，为什么各占一页？因为以后会想对某一块单独做事，例如把 doorbell 交给 `ioeventfd`，或者把某个结构直接映射给 Guest。映射的粒度是页，挤在同一页里的寄存器会被一起带出去。

Guest 里把配置空间打出来，能看到完整的 capability 链：

```text
00: f4 1a 44 10 06 04 10 00 01 00 00 ff 00 00 00 00
10: 00 00 00 c0 00 40 00 c0 00 00 00 00 00 00 00 00
20: 00 00 00 00 00 00 00 00 00 00 00 00 34 12 40 00
30: 00 00 00 00 40 00 00 00 00 00 00 00 ff 01 00 00
40: 11 4c 01 80 01 00 00 00 01 08 00 00 09 5c 10 01
50: 00 00 00 00 00 00 00 00 38 00 00 00 09 6c 10 03
60: 00 00 00 00 00 10 00 00 04 00 00 00 09 7c 10 04
70: 00 00 00 00 00 20 00 00 04 00 00 00 09 90 14 02
80: 00 00 00 00 00 30 00 00 04 00 00 00 04 00 00 00
90: 09 00 14 05 00 00 00 00 00 00 00 00 00 00 00 00
```

从 `0x34` 处的指针 `0x40` 开始走：

| 位置 | 类型 | BAR | offset | length | 备注 |
|---|---|---|---|---|---|
| `0x40` | MSI-X（ID `0x11`） | 1 | 0 | | 两个表项，PBA 在 BAR1+`0x800` |
| `0x4c` | COMMON（1） | 0 | 0 | `0x38` | `sizeof(struct virtio_pci_common_cfg)` |
| `0x5c` | ISR（3） | 0 | `0x1000` | 4 | |
| `0x6c` | DEVICE（4） | 0 | `0x2000` | 4 | 没有配置也给一个 dword |
| `0x7c` | NOTIFY（2） | 0 | `0x3000` | 4 | 末尾多 4 字节 multiplier = 4 |
| `0x90` | PCI_CFG（5） | 由驱动填写 | 由驱动填写 | 由驱动填写 | 链尾 |

COMMON 的长度是 `0x38`，刚好盖住实现了的字段。`queue_notify_data`、`queue_reset` 这些更晚加入的字段排在 `0x38` 之后，对应的 feature 没有提供，也就没有它们。规范允许长度里包含填充，写成整页同样合法（QEMU 就是这样），字段能不能用由 feature 决定；这里取精确值，驱动访问到没实现的位置时会留下一条「不是寄存器访问」的诊断，容易发现。

multiplier 取 4 而不是 2：每条队列的 doorbell 地址不同，将来交给 `ioeventfd` 时可以按地址区分；4 又是能容纳 `VIRTIO_F_NOTIFICATION_DATA` 那种 32 位写的最小值，以后打开那个 feature 不必改布局。

### 2.3 PCI_CFG：给还没有 BAR 的人用的窗口

最后一个 capability 很特别。它的 `bar`、`offset`、`length` 由驱动写，写好之后读写 `pci_cfg_data` 就等于读写那个 BAR 的对应位置。固件在 MMIO 映射好之前可以靠它访问设备。

实现它要碰到 PCI 核心：配置空间读写原本只是访问一块数组，现在某 4 个字节有了副作用。`struct pci_device` 因此多了两个钩子 `cfg_read` 和 `cfg_written`，transport 在里面检查访问是否碰到 `pci_cfg_data`，碰到就转发给 BAR0 的同一套处理函数。

坑在于 `lspci -xxx` 这类工具会把 256 字节全读一遍，它并没有在使用这个窗口。如果 `length` 为 0 时也转发，一次无害的查看就变成一次寄存器访问，而 ISR 是读清零的，读一次可能弄丢一个中断。所以 `window_target()` 只接受 `length` 为 1、2、4，offset 对齐并落在 BAR0 里的设置，其余情况什么都不做。

## 三、一次真实的握手

设备写好以后，用 `--trace-mmio` 记录 Linux 启动时的每一次 MMIO。下面是 BAR0 上的全部访问，地址已减去 BAR 基址，MSI-X 表（BAR1）的访问略去，右边是标注：

```text
014 W1 00          写 status = 0，请求复位
014 R1 00          读回 0，复位已完成
014 R1 00
014 W1 01          ACKNOWLEDGE
014 R1 01
014 W1 03          | DRIVER

000 W4 0  004 R4 30000000    设备提供的 feature，第 0 个 32 位
000 W4 1  004 R4 00000001    第 1 个 32 位
000 W4 2  004 R4 00000000    第 2、3 个 32 位，设备一位都不提供
000 W4 3  004 R4 00000000
008 W4 0  00c W4 30000000    驱动接受的 feature
008 W4 1  00c W4 00000001
008 W4 2  00c W4 00000000
008 W4 3  00c W4 00000000

014 R1 03
014 W1 0b          | FEATURES_OK
014 R1 0b          读回确认设备接受了

010 W2 0000        配置变更中断用 MSI-X 向量 0
010 R2 0000        读回确认映射成功
012 R2 0001        num_queues
016 W2 0000  018 R2 0040     选队列 0，最大 64 项
016 W2 0000  01c R2 0000     还没有启用
016 W2 0000  018 W2 0040     队列大小定为 64
016 W2 0000  020 W4 045c1000  024 W4 0    描述符表
             028 W4 045c1400  02c W4 0    avail ring
             030 W4 045c14c0  034 W4 0    used ring
016 W2 0000  01a W2 0001     队列 0 用向量 1
             01a R2 0001     读回确认
016 W2 0000  01e R2 0000     queue_notify_off
016 W2 0000  01c W2 0001     启用

014 R1 0b
014 W1 0f          | DRIVER_OK
3000 W2 0000       第一次 kick
014 R1 0f
```

几处细节值得停一下。

**feature 读了四段。** 现在的 Linux 用 128 位保存 feature，所以会选到第 2、3 段。规范要求对不存在的段返回 0，实现里就是 `sel < 2` 之外一律返回 0。反过来，驱动如果在这些段写了非 0 值，说明它接受了设备没提供的东西，`driver_features_high` 记下这件事，FEATURES_OK 时拒绝。

**「读回确认」出现了三次。** FEATURES_OK、配置向量、队列向量。设备不接受时，并不是报错，而是让写入不生效，驱动靠读回发现。所以向量越界时 `vector_accept()` 返回的是 `VIRTIO_MSI_NO_VECTOR`，Linux 读到它就知道这个方案行不通，改用下一种中断分配方式。

**每个队列寄存器之前都重新写了一次 `queue_select`。** Linux 的每个访问函数都先选队列再访问，不依赖上一次选的是谁，代价只是初始化时多几次 exit。

**最后那次 `R1 0f` 是谁读的？** `virtio_rng` 的 probe 为了能在 probe 里就提交第一个请求，自己提前调了 `virtio_device_ready()`。之后公共代码 `virtio_dev_probe()` 读 status，看到 DRIVER_OK 已经置上，就不再重复设置。

**三块环的地址对得上大小。** 描述符表 `64 × 16 = 0x400`，所以 avail 从 `0x1400` 开始。avail 有 `4 + 64 × 2 + 2 = 134` 字节，结束在 `0x1486`，向上对齐到 64 就是 `0x14c0`，正是 used 的地址。

### 3.1 状态机只在两处把关

`virtio_set_status()` 的规则很少：

- 写 0 就是复位。
- 其他写入只能增加位，不能清除。想清掉已有的位，保留原值并记一条诊断。
- 要置 FEATURES_OK，驱动接受的位必须是设备提供的子集，并且包含 `VIRTIO_F_VERSION_1`（没有 legacy 接口，这一位不能少）。
- 要置 DRIVER_OK，必须已经有 FEATURES_OK。

```c
add = val & ~old & DRIVER_STATUS_BITS;

if ((add & VIRTIO_CONFIG_S_FEATURES_OK) && !features_acceptable(vd))
    add &= (uint8_t)~VIRTIO_CONFIG_S_FEATURES_OK;
if ((add & VIRTIO_CONFIG_S_DRIVER_OK) &&
    !((old | add) & VIRTIO_CONFIG_S_FEATURES_OK))
    add &= (uint8_t)~VIRTIO_CONFIG_S_DRIVER_OK;
vd->status |= add;
```

驱动不按顺序来时，规范大多没有规定设备该怎么反应。这里统一选择忽略并记诊断：DRIVER_OK 之前的 kick 忽略，队列启用之后再改大小、改地址忽略，FEATURES_OK 之后再改 feature 忽略。选忽略的理由是，设备的内部状态因此只会经过合法的迁移，后面的代码不必考虑「队列已经映射好、大小却变了」这种组合。忽略 DRIVER_OK 之前的 kick 不会漏掉请求：驱动写 DRIVER_OK 时，设备主动把每个队列看一遍。Linux 的 virtio_balloon 就是在 DRIVER_OK 之前通知、之后不再通知。

## 四、从不可信的内存里取一个请求

队列启用以后，后端要做的第一件事是 `vq_pop()`：取出一条描述符链，变成一组 HVA。

### 4.1 检查过的值，必须就是使用的值

先看一段看上去没问题的代码：

```c
/* 错误示范 */
if (desc[i].len > MAX_LEN)
    return -1;
memcpy(buf, hva, desc[i].len);
```

检查和使用各读了一次 `desc[i].len`，而它在 Guest 内存里。另一个 vCPU 在两次读取之间把 64 改成 `0xFFFFFFFF`，检查就白做了。即使源码里只写了一次读取，编译器也有权在寄存器不够用时重新读原地址。

所以 `load_desc()` 把整条描述符拷进局部变量，随后加一道编译器屏障，之后只使用局部副本：

```c
static void load_desc(struct vq_ring_desc *d, const unsigned char *src)
{
    memcpy(d, src, sizeof(*d));
    barrier();
    ...
}
```

源地址的类型是 `unsigned char *` 而不是 `struct vq_ring_desc *`，这也有原因。主描述符表要求 16 字节对齐，间接描述符表的地址规范却没有要求对齐，拿未对齐的地址当结构体指针用是未定义行为，UBSan 会报。

`avail.idx` 用 acquire 读。驱动先写描述符和 avail 表项，再发布 idx；我们读到新的 idx 以后，acquire 保证后面读到的描述符内容不早于它。

### 4.2 拒绝什么

一条链从 head 走到没有 `NEXT` 为止，每一步都可能出错：

| Guest 写了什么 | 不检查的后果 |
|---|---|
| `avail.idx` 比取走的进度多出超过队列大小 | 把没写过的 avail 表项当请求处理 |
| head 或 `next` 越界 | 读描述符表之外的内存 |
| 链首尾相接 | 死循环 |
| buffer 不在 RAM、跨出 memslot、`addr + len` 回绕 | 写坏 VMM 自己的内存 |
| 设备只读段排在可写段之后 | 按「先读段、后写段」划分的数组对不上，读写方向弄反 |
| INDIRECT 没协商、和 NEXT 同时出现、嵌套、长度不是 16 的倍数 | 按协商外的格式解释内存 |
| 段数超过设备准备的数组 | 堆溢出 |
| 各段长度之和超过 32 位 | used 表项的 `len` 装不下 |

检测环不需要记录访问过哪些下标。一张 N 项的表，不重复的链最多走 N 步，走到第 N+1 步必然成环。对间接描述符表，这个上限是它自己的项数。

这里藏着一个容易漏的问题。间接描述符表的长度是驱动声明的，`len` 有 32 位，可以声明成接近 4 GiB，也就是两亿多项。再让描述符的长度为 0、`next` 指向自己，每一步都合法，既不占段、也不增加总长度，我们要走完两亿多步才能判定它成环，其间一直持有设备锁。解法来自格式本身：`next` 只有 16 位，65536 项之后的描述符根本走不到，所以步数上限截到 65536，不会影响任何合法的链。

### 4.3 坏了以后怎么办

发现一条坏链，直觉是跳过它，处理下一个。但跳过需要把它还给驱动，也就是在 used ring 里写上它的 head，而坏掉的可能正是 head 本身。驱动等不到这个请求，就会永远占着那些描述符。更何况能写出这种内容的驱动，环里其余的内容也不可信，继续处理只是把错误推到更晚、更难查的地方。

因此任何一处违规都让整条队列进入 broken，直到复位。`virtio.c` 看到 broken 就置 `DEVICE_NEEDS_RESET`，并发一次配置变更通知，这是规范给设备准备的求救信号。

诊断在这一刻打印，内容要能直接定位到出错的描述符：

```text
virtqueue 0: descriptor chain loops or is longer than its table: head 3, direct desc 3 addr 0x1100000 len 64 flags 0x3 next 3
virtio-rng-pci: device needs reset: a virtqueue is broken
```

这些诊断全部由 Guest 触发，Guest 可以在循环里「出错、复位、再出错」，把 Host 的日志写满。`vmm_guest_warn` 让每个调用点的前 16 次照常打印，之后只在次数到达 2 的幂时打印并带上次数。计数必须按调用点分开：共用一个计数的话，一种错误刷满额度之后，另一种错误第一次出现也看不见。描述符的报错函数 `bad_desc` 之所以写成宏，就是为了让每种错误各有自己的调用点。

## 五、一次请求经过哪些线程

![从 kick 到中断](./assets/images/request-path.svg)

vCPU 线程处理 doorbell 的 MMIO exit 时只做检查，然后写这条队列的 `eventfd`，马上回到 Guest。真正的处理在 I/O 线程上，由 epoll 唤醒。这样随机数生成再慢，也不占用 vCPU 的时间。

两个线程都会碰设备状态，所以都在 `vm->io_lock` 下运行。`virtqueue.c` 自己没有锁，因为一条队列同一时刻只有一个线程在处理它。

`rng.c` 处理队列的骨架是：

```c
do {
    vq_kick_disable(q);
    while (left && vq_pop(q, &e) == VQ_GOT) {
        ...检查方向...
        written = fill(&e);
        vq_push(q, &e, written);
        left--;
    }
    vq_flush(q);
    virtio_queue_notify(vd, qi);
    if (!left)
        return true;
} while (vq_kick_enable(q));
return false;
```

`vq_push()` 只写 used 表项，不发布；`vq_flush()` 才用 release 写 `used.idx`。一批请求于是只发布一次，也最多产生一次中断。

循环条件 `vq_kick_enable()` 做两件事：请驱动重新开始 kick，然后隔一道全屏障再读一次 `avail.idx`。少了这次复查，驱动在关闭通知期间放进来的请求就没人处理：驱动看到「不用 kick」就没有敲门，我们以为队列空了就去睡觉。

`vq_should_interrupt()` 里有一道方向相反的全屏障：先发布 `used.idx`，再读驱动写的 `used_event`。两处屏障约束的都是「先写后读」，x86 恰恰允许这种重排，所以在 x86 上这两道屏障也不能省。

有一种情况设备不能直接处理：kick 之后、I/O 线程拿到锁之前，驱动可能已经复位了设备，甚至已经用新的环重新初始化。`eventfd` 里的计数是旧的，但回调不看计数，它重新检查设备是否处于 DRIVER_OK、队列是否启用，再去看环。环才是事实，通知只是提示，所以一次过期的通知最多造成一次空转，复位时也就不必去清 `eventfd`。

## 六、中断：MSI-X 与 INTx

设备给每条队列准备一个 MSI-X 表项，配置变更另占一个，所以 rng 有两个。驱动通过 `msix_config` 和 `queue_msix_vector` 决定哪个事件走哪个表项，写 `0xFFFF` 表示不要通知。

Guest 加上 `pci=nomsi` 启动时，没有 MSI-X 可用，退回一根 INTx 线。多个事件共用一根线，驱动需要知道是谁触发的，这就是 ISR 寄存器的作用：bit 0 表示队列完成，bit 1 表示配置变更，读它一次就清零，同时撤下中断线。实现里 INTx 的电平直接定义为 `ISR != 0`，不另外维护状态。

同样读十次随机数，两种模式的 MMIO 访问差别很直观：

```text
MSI-X                      INTx
3000 W2 0000   kick        3000 W2 0000   kick
3000 W2 0000   kick        1000 R1 01     读 ISR，队列完成
3000 W2 0000   kick        3000 W2 0000   kick
...                        1000 R1 01
                           ...
```

INTx 每次完成多一次 ISR 读取，也就是多一次 VM exit 到用户态。

ISR 有一处反直觉的规定。MSI-X 打开时队列完成不置 bit 0，配置变更却仍然要置 bit 1。只按「MSI-X 时不用 ISR」来写，Linux 上看不出问题，因为它在 MSI-X 模式下不读 ISR。

## 七、复位：写返回时，设备必须已经停手

驱动写 `status = 0`，读回 0 之后就会释放环和 buffer。如果设备此后再写一个字节，写坏的就是 Guest 里已经分配给别人的内存。

要兑现这个承诺，最直接的办法是让复位和请求处理互斥。写 status 的 vCPU 线程持有 `io_lock`，I/O 线程处理队列时也持有它，所以轮到复位时一定没有请求正在处理。复位把队列标为停用，后到的回调看一眼设备状态就返回。没有异步状态，也就不需要「等后端停下来」的协议。代价是请求必须在持锁期间同步做完，对生成几 KiB 随机数是合适的，换成慢速磁盘就要另想办法。

复位还要撤掉中断一侧的痕迹：ISR 清零、INTx 撤下、向量映射全部回到 `NO_VECTOR`。最容易漏的是 MSI-X 的 pending 位。表项被屏蔽期间产生的中断会记在 PBA 里，解除屏蔽时补发。如果复位不清它，驱动重新初始化、解除屏蔽的那一刻就会收到上一世的中断，而规范禁止复位之后再发通知。

Bus Master 也是一道开关。驱动关掉它之后，设备不能再访问内存。环是在启用队列时映射的，HVA 一直有效，所以处理队列之前要单独检查一次，不能依赖映射时的那次检查。

## 八、锁放开了，为什么别人还是拿不到？

持锁处理请求带来一个新问题：请求的数量和大小由 Guest 决定。放几个 4 GiB 的 buffer，I/O 线程就会持着锁生成很久的随机数，别的 vCPU 访问任何设备都得等，monitor 也没有反应。

所以加了两个上限：每个请求最多写 4096 字节（规范允许熵设备只写一部分），每次回调最多处理 16 个请求。没处理完时回调返回 `true`，`virtio.c` 重新写 `eventfd`，放开锁，下一轮再来。

看上去，批与批之间锁是空闲的，等着的 vCPU 应该能插进来。为了验证这一点，测试里写了一个用例：填满队列，kick，等设备处理了几个请求就立刻写 `status = 0`，检查复位是否打在处理中途。结果绝大多数复位都落在整条队列处理完之后，也就是说 vCPU 一直等到了最后。

![只放锁与主动让出的区别](./assets/images/lock-handoff.svg)

原因在 `pthread_mutex` 的语义：它不保证先来先得。I/O 线程放锁时，vCPU 线程还睡在 futex 里，需要内核唤醒、调度、再去抢锁。而 I/O 线程放锁之后几条指令就绕回来重新加锁，几乎每次都赢。如果另一个 vCPU 不停补充请求，这个等待就没有上限。

解决办法是让 I/O 线程在批与批之间主动礼让。vCPU 在加锁之前先登记，`lock_yield()` 看到有人登记，就睡在条件变量上，直到至少一个 vCPU 用过锁：

```c
void lock_yield(struct ranked_lock *l)
{
    uint64_t seen = l->served;

    if (atomic_load(&l->waiting) == 0)
        return;
    l->yielding++;
    while (l->served == seen)
        pthread_cond_wait(&l->served_cond, &l->mutex);
    l->yielding--;
}
```

等待一定会结束：登记计数不为 0，说明某个 vCPU 正在拿锁或即将拿锁，它必然会走到解锁的地方并增加 `served`。加上让出之后，同一个用例里的复位几乎全部打在处理中途。

为什么不把 `io_lock` 换成先来先得的锁？那样每次争用都必然切换线程，多个 vCPU 同时访问设备时，最慢的路径会变成常态。而长时间反复持锁的只有 I/O 线程的回调，让出的责任放在它身上就够了。

这个问题在功能测试里看不见。Linux 的 rng 驱动一次只放一个请求，永远不会出现第二批。

## 九、和 QEMU 对照

让同一个 Guest 内核分别在 mini-vmm 和 QEMU（`virtio-rng-pci,disable-legacy=on`）上启动，做同样的事，可以用一个成熟的实现检查自己的：

| 观察点 | QEMU | mini-vmm |
|---|---|---|
| status 的变化 | 0、1、3、11、15 | 相同 |
| MSI-X 向量 | 0 = config，1 = input | 相同 |
| 启动后、读 10 次 64 字节之后的中断计数 | 2、12 | 相同 |
| 队列最大项数 | 8 | 64 |
| 协商结果 | bit 28、29、32、40 | bit 28、29、32 |
| BAR | common 等在 BAR4，64 位可预取 | BAR0，32 位 |

前三行相同，说明驱动走了同样的路径：启动时预取产生两次请求，之后每读完 64 字节补一次。后三行不同，驱动仍然照常工作，因为队列大小、feature 集合、BAR 位置都是规范让设备自己声明的东西。

bit 40 是 `VIRTIO_F_RING_RESET`，允许单独复位一条队列。mini-vmm 没有提供它，因为它的用处是在不影响其他队列的情况下重建某一条，rng 只有一条队列，直接复位整个设备就是同一件事。

## 十、怎么证明它经得起折腾？

Linux 驱动能工作，只覆盖了驱动守规矩的情况。剩下的情况用四种工具补：

- **单元测试。** `virtqueue_test` 用一块合成内存扮演驱动。`virtio_pci_test` 链接真实的 PCI 核心和 transport，只把中断注入和事件循环换成桩，I/O 线程的回调由测试在想要的时刻调用，所以「kick 之后、处理之前复位」可以确定地摆出来，不靠碰运气。
- **会犯错的驱动。** `tools/payload/virtio/bad_driver.c` 是一个不依赖操作系统的裸 payload，每个用例做一件违反规范的事，检查设备的反应，然后复位、重新初始化、要一次随机数。最后这一步是关键：拒绝错误很容易，难的是拒绝之后还能恢复。
- **Guest 侧 fuzz。** `tools/payload/virtio/fuzz.c` 随机写寄存器、配置空间、MSI-X 表和队列，VMM 用 ASan 和 UBSan 构建。
- **mutant。** 故意把源码改坏一处，例如不清 pending、忽略 Bus Master、段数上限差一，要求至少有一个测试变红。它检查的是测试本身。

fuzz 的第一版几乎什么都没测到，这件事值得单独说。每次写入都有固定的较高概率非法，而任何一处非法都会让队列坏到下次复位，于是绝大多数轮次在第一个请求就结束了，环回绕、分批、通知抑制都走不到。改法是每轮随机选一个非法的密度，有的轮次大半非法，有的轮次几乎全部合法。

mutant 又揭出第二个漏洞：去掉段数上限的检查，fuzz 依然通过。随机生成的链太短，碰不到 64 段。专门加了一个构造长链的动作之后，同一个 mutant 立刻被 ASan 报成 heap-buffer-overflow。**fuzz 没有报告，可能是代码没有问题，也可能是它没有走到。** 把代码改坏再跑一遍，才能分清这两种情况。

## 十一、自己动手

先编译，再准备 Guest 内核和 initramfs：

```sh
make
tools/build_guest_kernel.sh --src ~/linux-guest    # 检出在脚本里 KERNEL_COMMIT 上的内核源码树
tools/build_initramfs.sh                           # 需要静态 busybox
```

启动并记录全部 MMIO：

```sh
build/vmm -v --mode linux --mem 512M --device virtio-rng-pci \
    --trace-mmio mmio.txt --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

`-v` 会打印每次 status 迁移和队列启用时的三块环地址。在 Guest 里：

```sh
cat /sys/bus/virtio/devices/virtio0/status
cat /sys/bus/virtio/devices/virtio0/features
grep virtio /proc/interrupts
dd if=/dev/hwrng of=/dev/null bs=64 count=10
grep virtio /proc/interrupts
od -An -tx1 -w16 -v /sys/bus/pci/devices/0000:00:01.0/config | head -10
```

关机之后在 Host 上看 trace：

```sh
python3 tools/trace_decode.py mmio.txt --dev virtio-rng-pci.bar0
```

再做几个对照：

1. 加 `--append pci=nomsi` 重跑，比较 ISR（BAR0+`0x1000`）的读取次数和 kick 次数。
2. 跑会犯错的驱动，逐条对照 VMM 的诊断和 payload 里的用例。`--initrd` 只是为了满足 `--mode linux` 的要求，内容用不到：

```sh
make build/virtio_bad_driver.elf
build/vmm --mode linux --device virtio-rng-pci \
    --initrd build/initramfs.cpio.gz build/virtio_bad_driver.elf
```

3. 把 `queue_on_kick()` 里的 `lock_yield()` 换成空语句，重新编译再跑一次，看 `reset_midway` 打印的数字怎么变。看完记得改回来。

## 参考资料

规范：OASIS [Virtual I/O Device (VIRTIO) Version 1.3](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)，重点是 Device Status Field、Feature Bits、Device Reset、Split Virtqueues、Virtio Over PCI Bus、Entropy Device。

mini-vmm 源码：

| 路径 | 重点 |
|---|---|
| `include/virtio/virtio.h`、`src/virtio/virtio.c` | `virtio_set_status`、`virtio_queue_enable`、`queue_run`、`virtio_reset` |
| `include/virtio/pci_transport.h`、`src/virtio/pci_transport.c` | `caps_setup`、`common_read`、`common_write`、`window_target`、`vp_reset` |
| `include/virtio/virtqueue.h`、`src/virtio/virtqueue.c` | `read_chain`、`enter_indirect`、`add_seg`、`vq_should_interrupt`、`vq_kick_enable` |
| `include/virtio/rng.h`、`src/virtio/rng.c` | `rng_handle_queue`、`fill` |
| `include/lock.h`、`src/lock.c` | `lock_take`、`lock_yield` |
| `tools/payload/virtio/` | `bad_driver.c`、`fuzz.c` |

Linux 源码：

| 路径 | 重点 |
|---|---|
| `drivers/virtio/virtio_pci_modern_dev.c` | `vp_modern_probe`、`vp_modern_map_capability` |
| `drivers/virtio/virtio_pci_modern.c` | `setup_vq`、`vp_active_vq`、`vp_modern_find_vqs`、`vp_reset` |
| `drivers/virtio/virtio_pci_common.c` | `vp_find_vqs`、`vp_interrupt` |
| `drivers/virtio/virtio.c` | `virtio_dev_probe`、`virtio_features_ok` |
| `drivers/char/hw_random/virtio-rng.c` | `probe_common`、`request_entropy` |
