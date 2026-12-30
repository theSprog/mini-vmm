# mini-spdk 里程碑

用户态存储有两个可以分开学的问题：怎样直接驱动一块 NVMe 盘，怎样让许多异步请求共用有限的核、队列和内存。前者用模拟控制器观察命令的一生，后者用能控制完成顺序的内存盘观察调度。两者在块设备接口汇合，再把盘交给另一台虚拟机。

贯穿全部里程碑的保证：只在专用测试盘上写入。提交被拒绝时请求仍归调用方；一旦接受，恰好交付一次最终结果。请求的回调已经执行、设备已经停止访问缓冲、数据已经持久化是三件不同的事，各自要有证据。写入结果不确定时不能当作未执行而盲目重试。

## 直接驱动 NVMe

### spdk-admin — 让控制器说出自己的能力

依赖: 无 · 参考: NVM Express Base Specification（Controller Registers、Controller Initialization、Admin Command Set）、NVM Express NVM Command Set Specification

前提: mini-eal 的 eal-dma，提供虚拟 IOMMU 和 NVMe 控制器的实验虚拟机，可用 QEMU 和单独的磁盘镜像。先由 Linux 驱动和 nvme-cli 记录同一块盘的识别信息，再交给 vfio-pci。

- [ ] 读取控制器能力，选择支持的页大小与队列深度，建立管理提交队列和完成队列。按控制器就绪状态推进，超时报告能力、配置和状态寄存器
- [ ] 通过 Identify 找到活动 namespace，核对容量、所用 LBA 格式、最大传输限制与内核驱动读出的结果，按实际块大小计算偏移
- [ ] 提交一条参数不合法的管理命令，核对完成项里的命令标识和错误状态；紧接着的合法命令仍然成功

### spdk-qpair — 一对队列上的并发读写

依赖: spdk-admin · 参考: NVM Express Base Specification（Submission and Completion Queues、Doorbell Registers）、NVM Express NVM Command Set Specification（Read、Write、Flush）

- [ ] 用管理命令创建一对 I/O 队列，从单页内的读写开始。只轮询完成项的 phase tag，写入含 LBA 和代次的图案，经 Flush 后交回内核驱动逐块核对
- [ ] 用很浅的队列反复绕圈，跟踪 SQ 尾、CQ 头、phase、命令标识和空闲槽。队列满时拒绝新请求，回收后能再次提交，未消费的完成项不会被覆盖
- [ ] 用可控的完成源打乱完成顺序，按队列和命令标识找回请求而非按提交顺序猜测；批量敲门铃和逐条敲门铃得到相同的数据和完成集合

### spdk-prp — 一个请求跨过多少页

依赖: spdk-qpair · 参考: NVM Express Base Specification（Physical Region Page Entry and List、Identify Controller）、NVM Express NVM Command Set Specification（Read、Write）

前提: mini-eal 的 eal-memory。

- [ ] 保持磁盘读写按 LBA 对齐，改变内存首地址的页内偏移，覆盖只用第一页、跨到第二页、需要 PRP 列表和列表换页的边界。独立解码器还原出的每段 IOVA 和长度与输入一致
- [ ] 在控制器页与宿主缓冲分配粒度不同、相邻页 IOVA 不连续时读写并核对保护字节。设备传输上限无法触及的列表边界由合成映射测试覆盖
- [ ] 跨过单命令长度上限时拆成多个命令，检查恰好覆盖原范围；中间命令失败、列表页耗尽或队列暂满时，已提交部分仍被回收，调用方只收到一个最终结果

### spdk-reset — 超时之后缓冲还归谁

依赖: spdk-qpair · 参考: NVM Express Base Specification（Controller Reset、Controller Status、Abort、Command Completion）

前提: 可控制完成时机和控制器状态的测试模型，另有可复位的模拟 NVMe 控制器。

- [ ] 分别让完成早于超时、晚于超时和与取消交错，记录每个请求从在途到最终结果的唯一路径。计时器到期本身不能让仍可被 DMA 的内存回池
- [ ] 模拟控制器报告致命错误，停止接单并处置全部在途请求；复位后重建队列，注入旧代次的软件完成事件，验证不会完成同标识的新请求
- [ ] 在模拟设备上带负载复位，恢复后重新读写并核对复位前已成功 Flush 且未被覆盖的块；复位失败时保留诊断状态，不能继续接单

## 让一个核推进很多请求

### spdk-reactor — 逻辑线程不是操作系统线程

依赖: 无 · 参考: SPDK 文档（Event Framework、Message Passing and Concurrency）、`spdk/thread.h`

前提: mini-eal 的 eal-core 和 eal-ring。用内存中的请求和可控时钟驱动实验。

- [ ] 每个工作核运行一个 reactor，同一核轮流推进多个逻辑线程。记录 OS 线程、当前核与逻辑线程标识，断言对象只能由所属逻辑线程修改，跨核只传消息
- [ ] 同时运行持续轮询、定时轮询和消息回调。一个任务持续有活时，其他任务仍在规定的轮次预算内前进；在回调中注销 poller 不会再次调用它
- [ ] 消息环满时发送者保留消息并能让出执行权。双向同时施压再停机，所有已接受的消息都处理完，轮询热路径无共享互斥锁

### spdk-bdev — 让应用只面对异步块设备

依赖: spdk-reactor · 参考: SPDK 文档（Block Device User Guide、Block Device Module Programming Guide）、`spdk/bdev.h`、`spdk/thread.h`

- [ ] 内存盘提供容量、块大小和支持的操作。多个逻辑线程打开同一设备，每个线程持有自己的 I/O channel，完成回到提交线程；越界请求和不支持的操作不会改变数据
- [ ] 用同一份随机读写记录对照字节数组模型，刻意延迟或打乱独立请求的完成。分别制造提交时资源不足和提交后设备报错，验证前者没有回调、后者只有一次回调
- [ ] 请求池耗尽时挂起等待资源的工作，归还时再推动，其他 channel 仍能前进。带在途请求关闭设备，最后一次完成之后才能释放 channel 和设备

### spdk-stack — 在块设备上再叠一层

依赖: spdk-bdev · 参考: SPDK `spdk/bdev_module.h`、`io_uring_setup(2)`、`io_uring_enter(2)`

- [ ] 用异步文件后端替换内存盘，上层使用同一套接口和数据测试。对文件盘成功 Flush 的写入，关闭重开后由独立读者核对；内存盘明确报告其易失性
- [ ] 在盘上划分区，叠加可控的延迟和错误注入。核对父子请求的偏移、长度和结果，分区首尾的相邻块不被改写，延迟一个分区不会阻塞另一个分区
- [ ] 用会丢弃未持久化写入的测试后端模拟掉电。让 Flush 追上被延迟的先前写入，验证上层承诺覆盖的写入全部持久化后才能报告成功，底层失败逐层传回

### spdk-qos — 多个提交线程共享一份磁盘额度

依赖: spdk-bdev · 参考: SPDK 文档（Block Device、`bdev_set_qos_limit`）、`spdk/bdev.h`

- [ ] 两个 I/O channel 共用一个限额，用可控时钟对照独立的派发记录核对 IOPS 和字节预算。增开线程不能使总额度翻倍，超过单轮预算的大请求最终能前进
- [ ] 保持总预算不变，交换两个持续积压租户的权重，核对派发份额；一个租户空闲后另一个可以借用余量。区分排队时间和后端服务时间，不拿完成顺序推断派发顺序
- [ ] 在限额用尽时降额、解除限制或关闭 channel，排队请求只完成一次，已接受的请求不会遗失。Flush 不能越过其承诺覆盖的写，排空后核对内容与资源计数

## 把驱动接入服务

### spdk-nvme — 每个核独占一对 I/O 队列

依赖: spdk-prp, spdk-reset, spdk-bdev · 参考: NVM Express Base Specification（Number of Queues、Create I/O Completion Queue、Create I/O Submission Queue）；实现参考 SPDK `lib/nvme/`、`module/bdev/nvme/`

前提: 模拟控制器能分配多对 I/O 队列。

- [ ] 将 NVMe namespace 注册为块设备，按实际获准的队列数分配工作核。同核 channel 由所属 reactor 推进，跨核请求通过消息交接，任何一对队列都不会被两个核并发操作
- [ ] 多核读写互不重叠的区间，逐块核对数据、提交核和完成线程。请求的核数超过队列数时能看到实际分配和转交路径
- [ ] 负载中复位控制器，所有 channel 一起停止提交，恢复后重新接单。按请求编号核对失败、结果不确定和成功的集合，无重复回调或遗留 DMA 缓冲

### spdk-poll — 轮询完成和绕过块层各省了什么

依赖: spdk-nvme · 参考: `io_uring_setup(2)`、Linux `Documentation/block/blk-mq.rst`、`drivers/nvme/host/pci.c`

前提: 同一测试盘可依次交给 Linux 和用户态驱动；内核支持直接 I/O 和 NVMe 轮询队列时加入 IOPOLL 对照。

- [ ] 在相同块大小、队列深度、核预算和读写序列下，比较内核 NVMe 加 io_uring、io_uring IOPOLL 和用户态 NVMe。核实实际完成路径，区分提交队列轮询 SQPOLL 和完成轮询 IOPOLL
- [ ] 从空闲、单个在途请求到队列饱和，记录吞吐、延迟分布、每次 I/O 的 CPU 时间、VM exit 和空轮询次数。用数据校验判正确，模拟设备上的性能差异只解释该实验路径

### spdk-vhost — 把自己的块设备交给虚拟机

依赖: spdk-stack · 参考: QEMU `docs/interop/vhost-user.rst`、OASIS VirtIO Specification（Split Virtqueues、Block Device）

前提: 后端和 VMM 在同一台 Linux 上运行，mini-vmm 的 vhost-user-blk 与 QEMU 分别作前端，虚拟机内存可共享。使用文件盘即可跑通，避免把嵌套虚拟化和 NVMe 直通作为协议实验的前提。

- [ ] 将一次 guest 读写从共享描述符追到块请求，再追到状态字节、used ring 和通知。逐段检查映射、方向与长度，延迟底层完成时 guest 不会提前看到成功
- [ ] 多队列读写和 Flush 在两种前端都通过，重启虚拟机后已持久化的数据仍然一致。停队列或断开时，旧映射的最后一个使用者退出后才能解除映射
- [ ] 同一文件和相同缓存语义下，与事件驱动的 `build/vhost-user-blk` 对照，改变队列深度和空闲间隔，比较吞吐、尾延迟、CPU 时间与通知次数

### spdk-reconnect — 后端进程退出后怎样继续 I/O

依赖: spdk-vhost · 参考: QEMU `docs/interop/vhost-user.rst`（Inflight I/O Tracking、Ring States）

前提: 自动恢复实验要求前端支持重连，双方协商在途请求跟踪并共享恢复状态。只支持断线报错的前端单独验证故障可见和重新建立会话后的数据。

- [ ] 在请求尚未下发、底层写完但未发布完成、已发布完成三个位置分别终止后端，记录盘上数据、在途记录和 guest 已看到的完成，区分重新执行底层操作和重复向 guest 交付完成
- [ ] 对限定为可安全重放的读写负载，重启后端、重建映射与队列，原 guest 无需重启即可继续 I/O。核对每个请求只交付一次完成，已确认的 Flush 边界不丢失
- [ ] 恢复状态缺失或无法判断重放是否安全时明确失败，不伪造成功。断线报错型前端能观察到故障，另建会话后仍能读回已持久化的数据
