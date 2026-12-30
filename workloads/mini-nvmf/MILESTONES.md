# mini-nvmf 里程碑

同一块远程盘，Linux 可以让应用通过块设备访问，也可以由用户进程自己提交 NVMe 命令。固定命名空间和读写历史，分别替换发起端、目标端和传输方式，查清队列由谁推进、数据在哪里复制、断线后谁知道写入结果。这里研究 NVMe over Fabrics，目标端用普通文件或块设备即可，不要求 PCIe NVMe 控制器。

前提: 两个互通的 Linux guest，独立实验网络和可丢弃的专用盘，安装 nvme-cli，目标端支持 configfs。导出前确认盘没有挂载也没有其他写者，交给独立读者前先停写并解除导出。TCP 是没有 RDMA 设备时也能完成的路径。

贯穿全部里程碑的判据：按 namespace、LBA 和代次生成数据，用独立读者核对。区分命令已提交、远端可能已执行、收到完成、数据已持久化和缓冲区可以复用。失去完成消息不能推导出写入未发生。

## 从 Linux 两端建立对照

### nvmf-tcp — Linux 把远端卷变成本地块设备

依赖: 无 · 参考: NVM Express Base Specification（Fabrics、Discovery、Connect）、NVMe over TCP Transport Specification、Linux `drivers/nvme/host/tcp.c`、`drivers/nvme/target/configfs.c`、`drivers/nvme/target/tcp.c`

前提: 发起端有 `CONFIG_NVME_TCP`，目标端有 `CONFIG_NVME_TARGET_TCP`。

- [ ] Linux nvmet 发布子系统和命名空间，Linux 发起端发现、连接、识别并断开。核对 NQN、NSID、逻辑块大小与容量，断开后不残留测试控制器或队列
- [ ] 在专用范围写入带代次的内容并 Flush，断开后从目标端核对原始块。把一次读写从 blk-mq 请求追到队列、线上命令、目标端块请求和完成，区分管理连接与 I/O 连接

### nvmf-host — 用户态向 Linux 目标端提交命令

依赖: nvmf-tcp · 参考: NVMe over TCP Transport Specification（Connection Establishment、PDUs、Data Transfer）、NVM Express Base Specification、NVM Express NVM Command Set Specification、Linux `include/linux/nvme-tcp.h`

- [ ] 自研发起端通过 TCP 协商连接，建立管理队列和 I/O 队列，在 Linux nvmet 上完成 Identify、Read、Write 和 Flush。与 Linux 发起端分时访问同一命名空间，双方交叉读回
- [ ] 分割或合并 TCP 字节流的交付，覆盖命令内数据和需要 R2T 的传输。按连接代次、队列和命令标识匹配乱序完成，独立核对各段偏移与总长度

### nvmf-target — Linux 驱动使用自己的目标端

依赖: nvmf-tcp · 参考: NVM Express Base Specification（Controller、Queues、Keep Alive）、NVMe over TCP Transport Specification、NVM Express NVM Command Set Specification（Read、Write、Flush）、Linux `drivers/nvme/host/fabrics.c`

- [ ] 用户态服务端导出文件盘，Linux `nvme connect` 使用已知地址和 NQN 接入。Linux 能识别所声明的能力并用 fio 校验首尾块、大请求和多队列读写
- [ ] 挡住一个队列的底层写，独立队列仍能推进。对已经完成的写发 Flush，底层持久化前不返回成功；注入同步错误，Linux 端收到失败，目标端留下命令与后端错误的对应记录

### nvmf-reconnect — 回复丢失时写入算不算完成

依赖: nvmf-host, nvmf-target · 参考: NVM Express Base Specification（Controller Reset、Keep Alive）、`nvme-connect(1)`、Linux `drivers/nvme/host/fabrics.c`、`drivers/nvme/host/tcp.c`

- [ ] 每次只替换一端，分别在接单前、底层写完成后但回复前、Flush 回复后断开连接。记录 Linux 的重连或失败策略，自研端对结果未知的写不盲目重放，独立读者核实目标端实际内容
- [ ] 重新建队后复用命令标识，旧连接的完成不能交给新请求。在途缓冲全部归还，应用每个已接受的请求只有一个最终结果，已成功 Flush 且未被覆盖的范围仍正确

## 同一命令换一种传输

### nvmf-rdma — 从 TCP 的流换到 RDMA 队列

依赖: nvmf-tcp · 参考: NVMe over RDMA Transport Specification、Linux `include/linux/nvme-rdma.h`、`drivers/nvme/host/rdma.c`、`drivers/nvme/target/rdma.c`、`rdma_cm(7)`

前提: 两端有可互通的 RDMA 设备及 `CONFIG_NVME_RDMA`、`CONFIG_NVME_TARGET_RDMA` 对应驱动。可用 `rdma_rxe` 学协议，软件 RoCE 消耗的 CPU 不能代表硬件卸载。

- [ ] Linux 发起端和 Linux nvmet 经 RDMA 重放与 TCP 相同的读写历史，数据一致。分别追踪读和写中命令、数据与响应的方向，区分内联数据与远程内存访问
- [ ] 核对队列对、接收额度、内存授权和完成的生命周期。带在途 I/O 断开后重新连接，旧操作不再访问已归还的内存，资源数回到基线

### nvmf-rdma-target — 同一个用户态目标端接两种网络

依赖: nvmf-rdma, nvmf-target · 参考: NVMe over RDMA Transport Specification、`ibv_post_send(3)`、`ibv_post_recv(3)`、`ibv_poll_cq(3)`、Linux `drivers/nvme/target/rdma.c`

- [ ] Linux NVMe/RDMA 发起端连接自研目标端，复用文件盘和相同的命令语义。交叉核对两种传输的内容、状态和 Flush 边界，传输层单独负责缓冲和完成
- [ ] 压低可用接收与发送额度，确认背压有界，恢复额度后能继续。连接退出时等所有引用结束再回收缓冲，区分本地工作完成与远端命令完成

### nvmf-spdk — 用独立实现交叉验证

依赖: nvmf-host, nvmf-rdma · 参考: SPDK NVMe-oF Target 文档、NVMe over TCP Transport Specification、NVMe over RDMA Transport Specification、Linux `Documentation/block/blk-mq.rst`

前提: 有支持对应传输的 SPDK target 和专用测试后端，使用 SPDK 自带的文件或内存后端即可；易失后端只验证传输与内容。

- [ ] 自研发起端增加 RDMA 传输，分别与 Linux 和 SPDK 目标端经 TCP、RDMA 互操作。固定块大小、队列深度和写入记录，所有组合由独立读者验证，不能只凭自研两端互通判定正确
- [ ] 同一目标端分别使用 Linux 与用户态发起端，对照低负载和队列饱和时的 CPU 时间、尾延迟、在途数和通知次数。软件 RDMA 与硬件 RDMA 分开报告，未具备的组合列明条件
