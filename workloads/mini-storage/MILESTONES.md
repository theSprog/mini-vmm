# mini-storage 里程碑

容器的卷：一个用户态实现的块设备，先是一块普通的盘，然后有快照，然后有多个副本。块设备的承诺很少，但必须严格：写完成之后读到新数据，flush 完成之后断电也不丢。其余功能都不能破坏这两条。

贯穿全部里程碑的保证用一个检查器来判断：它记录每个写和 flush 的开始与完成，断电恢复之后逐块检查内容，凡是 flush 之前完成的写必须在，其余的块只能是某一个曾经写过的版本，不能是混在一起的内容。

### ublk-disk — 用户态的块设备

依赖: 无 · 参考: Linux `Documentation/block/ublk.rst`、`linux/ublk_cmd.h`、`io_uring(7)`

- [ ] 用 ublk 驱动提供一个 `/dev/ublkbN`，数据放在一个普通文件里，读、写、flush、FUA、discard、write zeroes 语义正确
- [ ] 每个队列一个线程和一个 io_uring，多队列并发；上面建 ext4 和 xfs，解压内核源码并校验
- [ ] 服务进程被杀之后请求不会永远挂起；开启恢复功能时重新启动服务，上面的文件系统继续工作
- [ ] 与直接访问底层文件的 loop 设备比较吞吐、时延和 CPU 时间

### volume-crash — 断电之后的数据

依赖: ublk-disk · 参考: Linux `Documentation/admin-guide/device-mapper/log-writes.rst`、`Documentation/block/writeback_cache_control.rst`

- [ ] 检查器能记录一段工作负载的全部写和 flush，并在任意位置“断电”；故意去掉一次 flush 时它必须报错
- [ ] 在随机位置杀掉整台虚拟机，恢复之后检查器通过，文件系统检查干净，`fsync` 过的文件都在
- [ ] 底层返回写错误时，错误到达应用的 `fsync`，不会只丢一次就当作成功

### nbd-volume — 把卷交给另一台机器

依赖: volume-crash · 参考: NBD 协议规范（NetworkBlockDevice 项目的 `doc/proto.md`）、`linux/nbd.h`、`linux/nbd-netlink.h`、Linux `drivers/block/nbd.c`

前提: 两台网络互通的虚拟机，客户端一侧的内核启用 nbd 驱动

ublk 让内核把块请求交给本机的进程，NBD 让内核把块请求写进一个 socket，处理它的进程可以在另一台机器上。两者共用同一个存储后端，差别只在请求怎样送达，以及对端消失时怎么办。

- [ ] 服务端把 `ublk-disk` 的后端导出为 NBD，`nbdinfo` 和 `nbdcopy` 能识别并读出正确内容
- [ ] 自己的客户端程序在用户态完成握手，再通过 netlink 把 socket 交给内核，得到 `/dev/nbdN`；上面建 ext4，解压内核源码并校验
- [ ] 一个设备使用多条连接时，在任意一条连接上 flush，其余连接上此前已完成的写也已持久化；做不到时服务端不声明支持多连接
- [ ] 网络中断后在期限内重连，未完成的请求继续执行；超过期限时应用得到错误，不会永远挂起
- [ ] 服务端整机断电后重连，已完成但未 flush 的写可能已经丢失，客户端却不知道，它的下一次 flush 仍会成功。检查器能报出这种丢失，服务端的设计能避免它

### volume-snapshot — 快照与克隆

依赖: volume-crash · 参考: Linux `Documentation/admin-guide/device-mapper/snapshot.rst`、`Documentation/admin-guide/device-mapper/thin-provisioning.rst`

- [ ] 自己的盘格式按需分配空间，映射表的更新在断电时要么全有要么全无
- [ ] 不停机做快照，快照之后的写不影响它；从快照克隆出可写的卷，链条长度不影响读的正确性
- [ ] 快照对应的是一个时刻：检查器证明它包含此前 flush 过的所有写，配合 `fsfreeze` 时文件系统不需要恢复日志
- [ ] 删除快照后空间能收回，断电后重新统计引用不多也不少；空间耗尽时报错而不损坏已有数据

### volume-raid — 把几块小盘拼成一块大盘

依赖: volume-crash · 参考: RAID 论文（Patterson、Gibson、Katz，*A Case for Redundant Arrays of Inexpensive Disks (RAID)*）、Linux `Documentation/admin-guide/device-mapper/linear.rst`、`Documentation/admin-guide/md.rst`、`Documentation/driver-api/md/raid5-ppl.rst`、`Documentation/driver-api/md/raid5-cache.rst`

一张映射表就能把几块盘拼成一块：收到读写时查表，转给对应的盘。难处在于盘越多，越经常有一块坏掉，而为此保存的校验和数据在不同的盘上，无法同时写完。

- [ ] 首尾相接和轮流存放两种排法对外都是一块盘，检查器通过；容量相同，大块顺序读写时用各盘的 I/O 计数说明哪种排法让几块盘同时工作
- [ ] 加上校验，容量只少一块盘；运行中拔掉任意一块，读写继续，内容由其余的盘算出，检查器通过
- [ ] 换上新盘后在线重建，期间读写不停；重建完成后再拔掉另一块盘，数据仍然正确。重建期间又坏一块盘时明确报错，不返回错误的数据
- [ ] 小块写要先读出旧数据和旧校验：统计一次小写变成几次盘 I/O，与写满一整条时对比
- [ ] 数据写完而校验没写完时断电，随后坏掉一块盘，没有保护的版本会算出错误的内容，而且坏的是没有被写过的块；检查器必须能报出来，加上日志或等价的办法后不再出现
- [ ] 同一组盘和负载与 Linux md 的 RAID 0、RAID 5 对照，解释差别来自哪里

### volume-replica — 多个副本

依赖: volume-snapshot · 参考: Raft 论文（Ongaro、Ousterhout，*In Search of an Understandable Consensus Algorithm*）

- [ ] 卷的内容写到三台虚拟机，多数确认之后才向上层报告完成；任意一台断电，读写继续，数据不丢
- [ ] 断开的副本回来之后只补缺少的部分，补的过程中写入不停
- [ ] 网络分区时最多只有一侧能写；旧的主节点恢复之后不能再提交任何写
- [ ] 随机地断电、分区、延迟、丢包，检查器始终通过；结束后各副本逐块相同

### volume-placement — 切开的盘放在哪几台机器上

依赖: volume-replica · 参考: Ceph 论文（Weil 等，*Ceph: A Scalable, High-Performance Distributed File System*）、CRUSH 论文（Weil 等，*CRUSH: Controlled, Scalable, Decentralized Placement of Replicated Data*）；对照实现 Ceph 的 `librbd`

前提: 至少五台小虚拟机充当存储节点，各有自己的盘；它们同在一台 host 上，测出的吞吐不代表真实集群

多个副本让数据不丢，但每台机器都存完整的一份，容量等于一台。把盘切成固定大小的块，每块各选几台机器存放，容量和并行度才随机器数增长。由此多出一个问题：客户端怎样知道某一块在哪里。

- [ ] 每块的位置由块号和集群成员表算出，客户端和所有节点独立计算的结果一致，读写不询问中心；另做一份查表的实现作对照，说明两者在成员变化时各付出什么
- [ ] 各节点存放的量接近平均；给节点不同的容量权重，分布随之改变
- [ ] 给节点标上所在的机柜，同一块的副本不落在同一台机器，也不落在同一个机柜；整个机柜断电后读写继续
- [ ] 卷以块设备的形式交给 Linux，上面建 ext4，检查器通过；mini-vmm 的系统盘放在上面，关掉任意一个节点，虚拟机继续运行

### volume-rebalance — 加机器、坏机器，数据自己搬家

依赖: volume-placement · 参考: 同 volume-placement；Ceph 文档（Architecture 的 Rebalancing、Data Scrubbing）

成员表一变，算出来的位置就变，而数据还在旧位置。搬移期间读写不能停，还要挡住拿着旧成员表的客户端。

- [ ] 增加一个节点，搬动的数据量接近它应得的份额，原有节点之间不互相搬；与按节点数取模的放法对比搬动量
- [ ] 一个节点永久离开，缺少副本的块从剩下的副本补齐，任何时刻都能报告还有多少块副本不足
- [ ] 搬移期间持续读写，检查器通过；正在搬的块被改写时，新位置最后是新内容
- [ ] 持有旧成员表的客户端的请求被拒绝，更新后重试成功，不会写到已经不负责这一块的节点
- [ ] 限制搬移占用的带宽，前台延迟可控；后台巡检逐块比对副本，能找出并修复被悄悄改坏的一份

### volume-zerocopy — 不搬数据的路径

依赖: ublk-disk · 参考: Linux `Documentation/block/ublk.rst`（zero copy）、`io_uring_register(2)`

- [ ] 请求的页直接用于底层文件和网络的 I/O，服务进程不接触数据；用 perf 证明复制消失
- [ ] 请求完成与页的归还顺序正确，服务进程中途死掉时没有页被写入别人的数据

### volume-qos — 限的是发起进程还是替它写盘的进程

依赖: ublk-disk · 参考: Linux `Documentation/admin-guide/cgroup-v2.rst`（IO、Writeback、IO Latency）、`block/blk-iocost.c`、`block/blk-iolatency.c`、fio 文档（Rate、Verify）

前提: cgroup v2 启用 io 控制器，测试卷和后端盘能按设备号区分。按内核和设备实际支持情况分别启用带宽限制、比例控制和延迟保护，缺失的策略不能算通过。

- [ ] 两组进程竞争同一卷，分别在卷和底层盘设置 `io.max`，改变块大小区分 IOPS 与字节限额。核对提交者、ublk 服务线程和底层设备的 `io.stat`，指出在哪一层失去原发起者的归属
- [ ] 对照直接 I/O、不同文件的缓冲写和共写一个 inode 的回写归属。限额期间与解除后均核对内容，后台回写排空后再对账
- [ ] 有比例控制时交换同级组的 `io.weight`，对照饱和与空闲时的份额；有 `io.latency` 时用受保护组的延迟和同级组节流记录验证触发条件。权重不是带宽上限，延迟目标也不是每个请求的硬期限

### volume-torture — 存储栈的长时间压力

依赖: volume-replica, volume-zerocopy · 参考: xfstests、blktests、Linux `Documentation/admin-guide/device-mapper/dm-flakey.rst`

前提: mini-vmm 的 guest-runner

- [ ] xfstests 和 blktests 里适用的部分在这个卷上通过，跳过和失败的条目逐条有原因
- [ ] 内存紧张时没有回写死锁：服务进程要内存才能完成写，而内存要写完才能释放
- [ ] 底层磁盘随机报错、变慢、拔掉，结果只有正确的数据或明确的错误
