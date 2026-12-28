# 46 · 从零入门虚拟化：Virtio-blk 磁盘

## 1. 为什么已经有 AHCI，还要实现 virtio-blk？

我们已经有一个能够工作的 AHCI 控制器。两种设备最终都访问同一个 `blockdev`，磁盘后端没有变。那么优化空间在哪里？在 **Guest 与设备之间的通信成本**。

![同一次 4 KiB 直读的寄存器访问](./assets/images/registers.svg)

图中是一次 NCQ AHCI 直读和一次使用 MSI-X 的 virtio-blk 直读：AHCI 有 8 次到用户态的设备 MMIO exit，virtio-blk 只有 1 次 doorbell。AHCI 要通过寄存器提交命令、查询和清除中断状态；virtio-blk 将请求及完成信息放在共享内存里。

AHCI 也使用内存中的命令表与数据描述符，并不是所有数据都靠寄存器传输；差别在于控制路径。Virtio 则让 MMIO 在正常 I/O 路径上主要承担通知职责，且通知本身可以被抑制。

**先建立边界：Virtqueue 是通用传输机制，virtio-blk 是建立在其上的磁盘协议。** 本章不是重新实现一遍 virtqueue，而是回答设备拿到一条 chain 之后应该做什么。

QEMU 还可用 `KVM_IOEVENTFD` 将 doorbell 转成内核中的 eventfd 信号，避免此次 MMIO 导致 `KVM_RUN` 返回用户态；这并不等同于没有硬件 VM exit。

## 2. 从一次磁盘读取推导请求协议

### 2.1 请求需要表达什么？

假设 Guest 要从第 1024 个扇区开始读取 4096 字节。设备至少需要知道操作类型、磁盘位置、输出数据存放的位置，以及向何处报告结果。

Virtio-blk 的设计将这些信息分成请求头、数据区和状态区：

```c
struct virtio_blk_outhdr {
    __le32 type;
    __le32 ioprio;
    __le64 sector;
};
```

Header 固定为 16 字节。`sector` 的单位是 512 字节，不因设备的逻辑块大小改变。数据长度由描述符提供，不需要在 Header 再存一份。普通读写最后有一个 1 字节状态：`OK=0`、`IOERR=1`、`UNSUPP=2`。

示例的磁盘偏移为 `1024 * 512 = 524288`，长度为 4096 字节（8 个扇区）；若数据散布在多个内存段，mini-vmm 使用 `preadv()` 或 `pwritev()`。`desc.addr` 是设备可访问的内存地址，`hdr.sector` 是磁盘逻辑地址，切勿混淆。

### 2.2 为什么磁盘 READ 的 descriptor 要设置 WRITE？

`VRING_DESC_F_WRITE` 描述的是 **Device 对整段内存的访问方向**，不是 Guest 对磁盘的操作方向。

![READ 和 WRITE 的缓冲区方向](./assets/images/directions.svg)

在软件设备中 Device 就是 VMM；`WRITE=0` 表示设备可读，`WRITE=1` 表示设备可写。Linux 的 `out_sgs` 和 `in_sgs` 则以 Driver 的数据流方向命名。

一个直接 descriptor 不能同时描述两种访问方向。因此普通读写至少需要两个实际描述符：READ 可以合并 Data 与 Status；WRITE 可以合并 Header 与 Data。前提是被合并的区域在设备地址空间连续。间接描述符协商成功后，多个实际描述符可以只占主表一个槽位，但不会消除访问方向约束。

### 2.3 一条 chain 就是一个请求，不是一个字段

一条 virtio-blk chain 对应一个业务请求与一个完成结果。同一条 virtqueue 可以同时容纳多个 chain。一个 DISCARD 请求可以携带多个范围，但这些范围不是独立完成的请求。

![描述符边界与协议字段边界](./assets/images/request.svg)

驱动可以切分 Header，也可以将 Status 与读数据放在同一段。设备必须按逻辑字节范围解析，不能假设 `desc[0]` 是完整 Header 或 `desc[2]` 是 Status。

对普通读写，先按访问方向划分逻辑字节流：可读前 16 字节是 Header，可写最后 1 字节是 Status。READ 的数据长度为 `in_len - 1`，WRITE 的数据长度为 `out_len - 16`，还要验证方向、长度、容量和相应的命令约束。

mini-vmm 用 `slice()` 将逻辑范围转换为 iovec，不需要把分散的数据全部拼接起来：

```c
static int slice(struct iovec *iov, const struct vq_seg *s, unsigned n,
                 uint64_t skip, uint64_t len);
```

单元测试将同一请求切成十种形式，含零长度段、逐字节拆分 Header、合并 Data/Status，验证结果一致。

**QEMU 对照**：`virtio_blk_handle_request()` 使用 `iov_to_buf()` 取得 Header，并用 iovec 裁剪辅助函数处理边界；该版本还检查最后一个输入 iovec 是否能放下状态结构。不要把 QEMU 的具体检查习惯误当成协议规定的三描述符布局。

## 3. 从正确输入走向不可信输入

### 3.1 先拷贝，再检查，再使用

即使正常 Linux Driver 遵守 buffer ownership，Guest 仍可以运行修改过的内核，故意在设备处理请求时改动共享内存。VMM 不能把 Driver 守约当作 Host 的安全保证。

![TOCTOU：校验与使用必须针对同一份数据](./assets/images/toctou.svg)

若先读取共享内存中的 `sector` 做范围检查，再重新读取它计算偏移，Guest 就可能在两次访问之间修改它。解决方式是将控制信息拷入私有内存，再对副本进行检查与使用。

```c
/* 示意：省略 iovec 解析和字节序转换 */
copy_header(&hdr, guest_buffers);
barrier();
if (sector > capacity || nr > capacity - sector)
    return IOERR;
/* sector 和 nr 均来自已固定、校验过的信息 */
```

上例的减法式检查避免 `sector + nr` 回绕。实际代码还必须验证地址映射、长度运算以及字节偏移的表示范围。拷贝不必是对整个 Header 的原子快照；即使得到混合值，也要保证使用的值就是后来被完整校验的值。编译器屏障不是线程锁，也不能代替 virtqueue 发布所需的内存顺序。

为什么不复制 1 MiB 的磁盘写入数据？因为在这一简单后端中，普通 payload 的字节内容不决定 Host 访问哪块资源。只要地址、长度、生命周期等已受约束，Guest 擅自改 payload 主要破坏自己的数据。反过来，DISCARD 的 Data 区中装的是 range 元数据，必须复制并校验。

QEMU 也将请求头读取到 `req->out`，将 DISCARD/WRITE ZEROES 范围读取到本地结构体。这个观察并不等于对其所有内存安全路径作了完整审计。

### 3.2 哪些错误应该连累整个设备？

| 情况 | mini-vmm 的处理 |
| --- | --- |
| 越界、数据长度非法、只读盘写入、普通后端 I/O 失败 | `IOERR`，归还请求 |
| 不支持的操作或标志 | `UNSUPP`，归还请求 |
| 可读总长度不足 16 B，或可写总长度不足 1 B | 停止该队列，设置 `DEVICE_NEEDS_RESET` |

不要把“第一个 descriptor 只有 8 字节”直接视为 Header 损坏：如果后面还有设备可读的 8 字节，就可以组成完整 Header。也不要把“没有独立 Status descriptor”当作错误，只要可写区域能容纳状态即可。

`used.id` 指向原 chain；`used.len` 是通用传输层信息，不表示磁盘成功或失败。若无法写入状态，简单地归还 `len=0` 不能表达 virtio-blk 的 `IOERR`。直接丢掉 chain 则可能让驱动永远等待。mini-vmm 因此选择设备级恢复，而非假定后续请求的结构也已损坏。

现代 Virtio 设备设置 `DEVICE_NEEDS_RESET` 时，若 `DRIVER_OK` 已设置，还须发送配置变化通知。驱动可以通过写设备状态为 0 发起复位；是否自动恢复取决于驱动实现。

**QEMU 对照**：结构解析失败时，`virtio_blk_handle_request()` 调用 `virtio_error()`，后者设置现代设备的 NEEDS_RESET 并标记整个 `VirtIODevice` 为 broken。普通 I/O 错误还受 QEMU 的 Block Layer 错误策略影响（如报告、停止、忽略）。错误请求的 Host 资源可 detach/free，不等于已经向 Guest 正常完成。已经在途的 I/O 也不必然立即终止。

### 3.3 used.len 为什么不是“实际写了几个字节”？

假设 READ 4 KiB 失败，后端没有写入任何数据，设备却需要在最后一个字节写 `IOERR`。

![used.len 与连续已写入的前缀](./assets/images/used-length.svg)

Virtio 1.3 §2.7.8.2 要求发布 `used.idx` 前，从第一个设备可写 buffer 起至少写入 `len` 字节。因此只写最后的 Status 时，`len=1` 不能把最后一个字节变成有效的第一个字节；`len=4097` 也不能虚报未写过的 Data。mini-vmm 的做法是在失败时先清零 Data，再写状态，最后报告 4097。普通 WRITE 的可写区域只有 Status，正常完成时 `used.len=1`。

QEMU 的 `virtio_blk_req_complete()` 写入状态，再以 `req->in_len` 调用 `virtqueue_push()`。该完成函数没有显式清零 Data。要判断特定错误路径是否符合规范，还必须核对具体后端是否已经填充相应缓冲区；这里不据此认定所有 QEMU 错误路径违规。

## 4. 存储语义：写完成何时才算持久化？

### 4.1 Completion 不等于 Durability

`pwritev()` 返回成功，可能只意味着数据已进入 Host 页缓存。Guest 应用要求的 `fsync()` 却需要端到端的持久化保证（假设后端与物理设备正确实现同步语义）。

![回写缓存与直写模式的完成时序](./assets/images/durability.svg)

mini-vmm 不提供 `VIRTIO_BLK_F_CONFIG_WCE`，因此其缓存模式如下：

| 协商结果 | 普通 WRITE 返回 OK 前 | Guest 如何要求持久化 |
| --- | --- | --- |
| 接受 `VIRTIO_BLK_F_FLUSH` | 可以只写入缓存 | 需要时发送 FLUSH，后端执行 `fdatasync()` |
| 不接受 `VIRTIO_BLK_F_FLUSH` | 必须先稳定写入 | 设备在成功完成写请求之前保证 |

不接受 feature 是选择了另一种合法契约，而不是违反协议。若仍然使用回写缓存却不提供 FLUSH 能力，Guest 就可能把未持久化的数据误认为已经稳定。

实现：

```c
static uint8_t write_done(struct virtio_blk *b, struct blk_req *r)
{
    return accepted(b, VIRTIO_BLK_F_FLUSH) ? VIRTIO_BLK_S_OK : do_flush(b, r);
}
```

WRITE ZEROES 也经过 `write_done()`；DISCARD 不要求同样的持久化保证。FLUSH 保证此前已完成、符合相关顺序约束的写稳定，而不是无条件等待所有未来或尚未完成的任意请求。

**QEMU 对照**：`virtio_blk_set_status()` 和 `virtio_blk_set_config()` 将缓存模式传给 BlockBackend；支持 `CONFIG_WCE` 时驱动可配置 writeback 字段。`virtio_blk_handle_flush()` 通过 `blk_aio_flush()` 异步同步后端，由完成回调结束请求。QEMU 的缓存选项及错误策略也会影响实际保证，不能将 mini-vmm 的 `fdatasync` 路径逐字套用。

### 4.2 如何测一个时序契约？

错误实现即使提前发布 used，再执行 `fdatasync()`，普通写后读也可能通过，因为数据已在页缓存里。测试的对象应当是“不接受 FLUSH 时，持久化成功先于发布成功完成”。

单元测试用替身记录 `fdatasync()` 执行时的 `used.idx`，确认请求未提前发布；测试还应验证同步确实被调用以及最终正常完成。若扩展到异步实现，应观察成功返回到完成发布之间的顺序，并测试同步失败不返回 OK。这里的 Mock 验证的是 VMM 的调用契约，不是真实断电后的介质行为。

## 5. 空间管理：DISCARD 与 WRITE ZEROES

### 5.1 删除文件为什么还需要 DISCARD？

Guest 文件系统知道哪些块已经空闲，但 VMM 只看到普通磁盘读写，不理解 Guest 的 bitmap。同样，真实 SSD 也不知道 ext4 已经删除某个文件：它的 FTL 只维护 LBA 到 NAND 位置的映射。

不发送 DISCARD，SSD 仍可正常覆盖写入，旧映射在覆盖时失效。但 GC 可能在此之前搬运不再需要的数据，增加写放大。对于稀疏文件或 thin provisioning，不发送 DISCARD 则可能长期占用下层已经不再需要的空间，甚至耗尽 Host 存储。

![Guest 释放逻辑块与 Host 文件打洞](./assets/images/hole.svg)

在 Guest 执行 `fstrim` 时，用户态通过 `FITRIM` 让文件系统查找空闲范围；文件系统通过 Block Layer 的 `REQ_OP_DISCARD` 交给 virtio-blk driver，driver 将范围编码为 `VIRTIO_BLK_T_DISCARD`。VMM 将虚拟 sector 转换为镜像偏移，然后由 Host 文件系统打洞。Host SSD 是否实际收到 TRIM 取决于 Host 自己的 discard 策略；打洞本身不等于擦除 NAND。

```c
fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
          offset, length);
```

可以把打洞理解成 `rm --partial`，但文件的逻辑长度与后续偏移均保持不变。洞读出来是零；释放底层块的数量取决于对齐、文件系统及是否共享分配等条件。

### 5.2 两种操作的不同契约

```c
struct virtio_blk_discard_write_zeroes {
    __le64 sector;
    __le32 num_sectors;
    __le32 flags;
};
```

一条请求可携带若干个 16 字节 range；实际范围在 Data 区，而不是普通读写 Header 的 sector。

| | DISCARD | WRITE ZEROES |
| --- | --- | --- |
| 含义 | 不再需要这些数据 | 这些位置以后必须读到零（直到被再次写入等） |
| 后续读值 | 协议不保证为零 | 必须为零 |
| 能否忽略 | 可以不实际回收 | 若未实现零值效果，不可返回成功 |
| 是否允许释放分配 | 是 | 取决于 UNMAP 标志等约束 |

mini-vmm 在后端不支持打洞时为 DISCARD 返回 UNSUPP。WRITE ZEROES 则依次尝试：允许 UNMAP 时打洞；否则尝试 `FALLOC_FL_ZERO_RANGE`；再不支持就复用一个固定大小的零缓冲区循环写入。`ZERO_RANGE` 可由支持的文件系统通过 unwritten extent 等方式实现，不必真正写满零数据。

如果在 VMM 中另行维护 zero range 映射，也可实现读零语义，但要修改每次读写、处理并发与持久化；简单 raw 文件后端没有必要重造文件系统已有的能力。

### 5.3 多 range、能力上限与 QEMU 的取舍

mini-vmm 的 `do_ranges()` 先复制并验证全部 range，再执行。这样可提前发现的非法请求不会产生部分存储副作用，但不能保证后端运行时失败时的原子性。Virtio 规范也不提供多 range 的部分成功索引，IOERR 时驱动不能推断某一 range 的结果。

QEMU v9.0.0-rc2 将 `max_discard_seg` 和 `max_write_zeroes_seg` 均设为 1。超过一个 range 的请求返回 UNSUPP；短到无法提取完整 range 的请求则走 `virtio_error()`。mini-vmm 在这一局部支持的功能确实更多，但 QEMU 选择了更简单的请求边界。

QEMU 使用 `blk_aio_pdiscard()` / `blk_aio_pwrite_zeroes()` 交给异步 Block Layer，根据 raw、qcow2 或物理设备等不同 Block Driver 完成操作。Raw 文件可打洞；物理块设备可以走 `BLKDISCARD`；qcow2 通过分配映射管理空间。Block Layer 也可依据配置忽略 DISCARD。

mini-vmm 配置字段为 DISCARD 提供较大的范围上限，为可能真正写零的 WRITE ZEROES 设较小上限，以免长期占住 I/O 线程；`discard_sector_alignment` 根据镜像的 `st_blksize` 提示驱动对齐，这是实现选取的近似粒度而非所有文件系统的精确分配保证。配置空间长度固定为 60 字节，而不是随编译环境中的 `sizeof(struct virtio_blk_config)` 变化，以保持稳定的设备 ABI。

## 6. 并发架构：多队列为什么不等于并行 I/O？

### 6.1 一条 Virtqueue 是什么？

一条 split virtqueue 包含 Descriptor Table、Avail Ring 和 Used Ring。Avail 与 Used 并不是两条独立 Virtqueue；每增加一条 Virtqueue，就增加一整套独立结构。

`VIRTIO_BLK_F_MQ` 协商后，设备用 `num_queues` 声明请求队列数。mini-vmm 默认取 vCPU 数。Linux 通过 blk-mq 将 CPU 映射到队列，可以减少共享队列的锁竞争；队列与 CPU 不一定严格一一对应，实际映射看 `/sys/block/vda/mq/N/cpu_list`，中断亲和性也不是绝对保证。

![多 Virtqueue 与 Host 执行架构](./assets/images/multiqueue.svg)

图中四条队列仍然访问同一块磁盘。mini-vmm 默认用一个 I/O 线程依次执行所有队列的同步 `preadv()` / `pwritev()`，所以 Guest 可以并发提交，但一个慢请求会阻塞同线程上的其他 I/O。每条队列有自己的锁，加上 `--iothread id=io0` 和设备的 `iothreads=io0`，队列就可以搬到别的线程上处理。

### 6.2 如何避免某条队列独占 I/O 线程？

若 `blk_handle_queue()` 一直处理到队列为空，Guest 提交速度足够快时可能长期占住锁。mini-vmm 引入处理预算，每次 16 个额度：

| 处理内容 | 预算扣除 |
| --- | --- |
| 每个请求 | 1 |
| 每满 64 KiB 数据 | 额外 1 |
| 执行过 `fdatasync()` | 耗尽剩余预算 |

用尽预算就退出本轮，`virtio.c` 让出锁并重新安排该队列的处理。这是协作式公平调度，不是抢占。它只能限制一轮的工作量，不能限制一次已经阻塞的同步 syscall 的耗时。

### 6.3 QEMU：异步后端与 IOThread 映射

QEMU 可使用 `blk_aio_preadv()` / `blk_aio_pwritev()` 等异步接口，在提交请求后继续处理队列。QEMU 9.0 增加了 `iothread-vq-mapping`，支持同一设备的不同 Virtqueue 由不同 IOThread 处理：`virtio_blk_vq_aio_context_init()` 建立 `vq_aio_context` 映射，`virtio_blk_ioeventfd_attach()` 将 notifier 绑定到对应 AioContext。

| 优化维度 | mini-vmm | QEMU 9.0 |
| --- | --- | --- |
| 多 Virtqueue | 支持 | 支持 |
| 多个在途后端 I/O | 同步单线程限制 | 异步后端可支持 |
| 单设备多 IOThread | 不支持 | 可配置 |

前端多队列、后端异步 I/O 和多线程是三个不同的维度。即使只有一条 Virtqueue，也可以有多个在途 I/O。异步请求需要保留来源队列、chain 身份、缓冲区映射与生命周期：**在哪条队列取得的请求，就归还到哪条队列**；未协商 IN_ORDER 等额外顺序约束时，不必按提交顺序完成。后端未结束访问之前，不得提前发布 used 让 Guest 回收内存。


## 7. 完成发布与通知：两个独立的优化维度

后端 I/O 完成以后，设备写入 Data/Status 和 used entry，更新 `used.idx` 使 Guest 可见，再判断是否需要通知。发布与中断不是同一件事。

对比两种策略：

```c
/* 批量发布 */
while (pop(&e))
    handle(&e);
vq_flush(q);
notify();
```

```c
/* 逐请求发布 */
while (pop(&e)) {
    handle(&e);
    vq_flush(q);
    notify();
}
```

![逐请求发布与批量发布的延迟差别](./assets/images/completion.svg)

假设前 15 个 READ 很快完成，最后一个 FLUSH 却需要几十毫秒。批量发布让前 15 个已完成的请求陪着 FLUSH 等待；逐请求发布可以尽早归还结果。fio 实验中，单 job、QD=32 时批量发布吞吐略高，QD=1 时差别不明显。mini-vmm 最终选择逐请求发布，以减少这类额外延迟。

但每次发布不意味着每次都要注入中断。协商 `EVENT_IDX` 时，Guest 设置 `used_event`，设备依据阈值和索引变化决定是否发中断；Guest 可以在一次中断中收割多个完成项。设备仍然要实现抑制判断，协议不是一个独立替 VMM 工作的组件。

**QEMU 对照**：`virtio_blk_req_complete()` 每次写状态后调用 `virtqueue_push()` 和 `virtio_notify()`；通常的 split ring 路径是逐请求发布。`virtio_should_notify()` 判断通知条件，适用的路径还可以借助 `defer_call` 合并通知。异步后端也使后续慢请求未必阻塞之前的完成回调。

## 8. 性能：快了多少，为什么？

### 8.1 怎样比较才有意义？

`tests/blk_fio.py` 分别启动相同 Guest，根盘固定 AHCI，切换被测数据盘为 AHCI 或 virtio-blk，保持 fio 负载及后端条件一致。每段负载前后读取 monitor 的 exit 计数，使用差值排除启动阶段开销：

`exits_per_io = (exit_after - exit_before) / io_count`

`dev_exits` 是设备相关的用户态 exit 指标，与 KVM 层总 exit 不同。

### 8.2 越忙，为什么每个 I/O 越便宜？

![队列排空与通知抑制](./assets/images/busy.svg)

单个 job 提交速度跟不上 I/O 线程时，队列经常排空，设备恢复通知、休眠，然后被下一个 doorbell 唤醒。多个 job 持续提交时，设备通常能直接从共享内存发现新请求，不必每次经历唤醒与用户态 MMIO 往返。

需要注意恢复通知与休眠之间的竞态：若 Guest 在通知关闭时发布新请求，而设备不重新检查队列就休眠，可能丢失唤醒。因此恢复通知后还需按协议的内存顺序重新检查队列。QEMU `virtio_blk_handle_vq()` 的循环体现了这个机制，并可用 IOThread 自适应 polling 等进一步减少唤醒。

### 8.3 结论与适用范围

| 指标 | AHCI | Virtio-blk |
| --- | --- | --- |
| 单次 4 KiB 直读设备 MMIO trace | 8 次 | 1 次 |
| 高负载 dev_exits / I/O | 降低，但仍需寄存器操作 | 四 job 实验中接近 0 |
| 吞吐 | 相对较低 | 相对较高，四 job 时优势扩大 |

8 次变成 1 次，意味着该次跟踪的设备 MMIO exit 数量减少 87.5%，**不是 IOPS 提高八倍**。吞吐还受调度、内存拷贝、磁盘、队列深度等成本影响。测试的镜像主要命中 Host Page Cache，因此前端成本占比高；真正缓慢的磁盘上，相对优势可能缩小。

AHCI 本身也支持 scatter-gather、NCQ 等优化，不应将其作为 virtio-blk 独有的优势。这里主要收益是共享内存控制路径与双向通知抑制；多队列减少 Guest 侧锁竞争，但本文的 mini-vmm 尚未实现 Host 并行 I/O。

## 9. 正确性：测试应该验证什么？

不要从“写一个测试”开始，而从协议和实现的不变量出发。

| 不变量 | 验证方式 |
| --- | --- |
| 消息分帧独立于 descriptor 边界 | 同请求十种切分；状态与内容一致 |
| 请求正常归还一次 | 检查 used 项数量、len、段间哨兵 |
| Writethrough 不提前成功完成 | Mock `fdatasync()`，观察 used.idx |
| 前端不能将越界请求交给后端 | mutant + 后端错误计数为 0 |
| 普通后端错误不应使整盘停摆 | 运行中截短镜像，检查 Guest I/O error 后仍可读 |
| DISCARD 不破坏仍在使用的数据 | Host `du`、`e2fsck` 与保留文件内容校验 |
| CPU 队列映射符合实际配置 | 读取 `/sys/block/vda/mq/*/cpu_list`，对照中断计数 |

### 9.1 为什么两个正确性防线可能让测试失效？

![Mutation test：观察是哪一道防线拒绝了请求](./assets/images/mutant.svg)

mutant `capacity-in-512-ignored` 将前端边界检查改成容易溢出的 `sector + nr > capacity`。只看状态的测试发现不了：后端也检查范围，最终仍返回 IOERR。只断言状态，无法区别哪道防线挡住了请求；再断言后端错误计数为 0，才发现前端被绕过。

这就是 reviewer 应关注的内容：错误结果相同，不代表错误路径遵守了相同的不变量。

`virtio_blk_test` 链接真实 `blk.c`、`virtio.c`、`virtqueue.c` 和 `blockdev.c`，以 transport 与事件循环桩模拟 Guest；e2e 使用真实 Linux Driver，并由 Host `debugfs` 独立验证 Guest 写入的镜像内容。两种 IRQCHIP 路径都可运行测试。QEMU 对照部分用于理解工程实现，本章不声称已经核对 QEMU 的完整测试覆盖率。

## 10. 自己动手：按问题组织实验

使用新建的测试镜像，**切勿对真实数据盘执行 mkfs、打洞或截短实验**。

### 实验 A：验证多队列与通知路径

在 Host 启动新测试磁盘：

```sh
truncate -s 64M disk.img
build/vmm --mode linux --smp 4 --mem 512M --drive id=d0,file=disk.img \
    --device virtio-blk-pci,drive=d0 --trace-mmio mmio.txt \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

在 Guest 检查（确认 `/dev/vda` 为新建的测试磁盘）：

```sh
grep virtio0 /proc/interrupts
cat /sys/block/vda/mq/*/cpu_list
cat /sys/block/vda/serial
```

重启时加 `num-queues=1` 对比请求中断向量数；加 `--append pci=nomsi` 对比 ISR 读。关机后在 Host 检查 MMIO trace：

```sh
python3 tools/trace_decode.py mmio.txt --dev virtio-blk-pci.bar0
```

将设备改为 `ahci,drive=d0`，重复相同直读，比较设备 MMIO 次数。

### 实验 B：验证空间回收而非只验证返回状态

Guest 中（以下会格式化测试磁盘）：

```sh
mkfs.ext2 /dev/vda && mkdir -p /m && mount -t ext2 /dev/vda /m
dd if=/dev/urandom of=/m/big bs=1M count=40; sync
```

先在 Host 运行 `du -h disk.img`，再在 Guest 执行 `rm /m/big; sync; fstrim -v /m`，最后回 Host 再次运行 `du -h disk.img`。比较实际占用而非 `ls -lh` 的逻辑大小。

WRITE ZEROES 可使用 `tools/guest/blkzero.c`，通过块设备 `fallocate()` 触发；`zero` 要求保留分配，`punch` 允许释放。BusyBox 环境没有对应现成命令。

### 实验 C：测量吞吐、通知与队列深度

```sh
tools/build_arch_image.sh          # 第一次需要联网
tests/blk_fio.py | column -t -s $'\t'
tests/blk_fio.py --jobs 4 --ios 262144 --depths 32 --rw randread | column -t -s $'\t'
```

重点观察吞吐与 `dev_exits / I/O` 是否同时变化，并将 fio 请求数与 VMM 的后端操作计数交叉核验。若想比较批量发布，将 `blk_handle_queue()` 中的 `vq_flush` 与 `virtio_queue_notify` 移至内层循环之后，另行编译后用 `tests/blk_fio.py --vmm` 指定二进制。单元及端到端测试还可使用 `IRQCHIP=split make test virtio-blk`。

## 11. 本章收束：从传输机制到设备语义

Virtio-blk 本身不是一套全新的存储系统，它是在通用共享队列上表达磁盘操作。

- 协议：一条 chain 对应一条请求，按字节流及设备访问方向解析，而不是按 descriptor 序号解析。
- 正确性：控制信息先固定后检查；状态可报告的错误不必升级为设备故障；used.len、持久化和生命周期都有独立不变量。
- 性能：多队列、异步后端、逐请求发布与通知抑制分别解决不同问题。共享内存控制路径是本章 mini-vmm 相对 AHCI 的主要收益。

**自检**：能否从一次 4 KiB READ 推导 descriptor 的访问方向？能否解释读失败时为什么不能随意设置 used.len？能否区分 WRITE 完成与持久化、DISCARD 与 WRITE ZEROES、多队列与异步 I/O、完成发布与中断？如果可以，本章的主线已经掌握。

## 源码导航与参考资料

| mini-vmm 路径 | 阅读重点 |
| --- | --- |
| `include/virtio/blk.h` | 配置、能力和上限 |
| `src/virtio/blk.c` | `handle_elem`、`slice`、`write_done`、`do_ranges`、`blk_handle_queue` |
| `include/block/blockdev.h`、`src/block/blockdev.c` | `blk_flush`、`blk_discard`、`blk_write_zeroes` |
| `tests/unit/virtio_blk_test.c`、`tests/e2e/virtio-blk.py`、`tests/blk_fio.py` | 不变量、e2e 与性能实验 |
| `drivers/block/virtio_blk.c`（Linux） | `virtblk_add_req`、`virtblk_setup_cmd`、`virtblk_done`、`virtblk_map_queues` |
| `drivers/ata/libahci.c`（Linux） | `ahci_qc_issue`、`ahci_handle_port_intr` |
| `block/fops.c`、`include/uapi/linux/virtio_blk.h`（Linux） | `blkdev_fallocate`、协议结构及 feature |

- [OASIS Virtio 1.3](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)：§2.1 Device Status、§2.7 Split Virtqueues、§5.2 Block Device。
- [QEMU v9.0.0-rc2: hw/block/virtio-blk.c](https://fuchsia.googlesource.com/third_party/qemu/+/refs/tags/v9.0.0-rc2/hw/block/virtio-blk.c)：请求解析、缓存、完成、范围操作及队列映射。
- [QEMU virtio core](https://github.com/qemu/qemu/blob/v9.0.0/hw/virtio/virtio.c)：`virtio_error`、`virtqueue_push`、`virtio_should_notify`；[POSIX block backend](https://github.com/qemu/qemu/blob/v9.0.0/block/file-posix.c)；[Block Layer I/O](https://github.com/qemu/qemu/blob/v9.0.0/block/io.c)。
- [QEMU 9.0 IOThread Virtqueue Mapping 介绍](https://developers.redhat.com/articles/2024/09/05/scaling-virtio-blk-disk-io-iothread-virtqueue-mapping)。
- [Linux virtio-blk](https://github.com/torvalds/linux/blob/master/drivers/block/virtio_blk.c)、[ext4 allocator](https://github.com/torvalds/linux/blob/master/fs/ext4/mballoc.c)、[fallocate(2)](https://man7.org/linux/man-pages/man2/fallocate.2.html)。

