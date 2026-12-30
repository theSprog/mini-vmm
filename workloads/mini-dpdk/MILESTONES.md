# mini-dpdk 里程碑

从一块网卡收到第一帧开始，逐步做出能替换网卡、调度方式和转发路径的用户态网络程序。用 e1000 观察硬件描述符，用 virtio-net 对照半虚拟化队列，最后换到设备一侧为另一台虚拟机收发。学习 DPDK 的数据面，不以兼容它的 API 为目标，因为这里要亲手决定每个接口转移了什么所有权。

贯穿全部里程碑的保证：每个硬件队列同一时刻只有一个操作它的核。发送接口返回接收的包数，只接管这一段前缀，剩余的包仍归调用方。设备读完之前不能重用数据；每个输入包的去向能由序号、转发决定和丢弃原因核对。

## 从一个包到一批包

### dpdk-e1000 — 不经过内核网卡驱动收发一帧

依赖: 无 · 参考: Intel 8254x Family of Gigabit Ethernet Controllers Software Developer’s Manual（Receive、Transmit、Initialization）

前提: mini-eal 的 eal-dma，mini-vmm 的 emu-net 和 viommu，一块独立的实验网卡与可抓包的对端。

- [ ] 接管 82540EM，复位并读出 MAC；用单对收发环、普通描述符和轮询送出带序号的帧，对端核对源地址、长度和内容，数据收发期间没有网卡中断
- [ ] 收到帧后从完成状态和长度找出有效数据，交换地址再发回。让环转过多圈，核对对端抓包、描述符写回和程序回收记录
- [ ] 分别停在填好描述符但未更新尾指针、设备写回但软件未回收的位置，验证前者对端还收不到，后者缓冲还不能再次分配

### dpdk-mbuf — 一份报文数据能有几个持有者

依赖: dpdk-e1000 · 参考: DPDK Programmer’s Guide（Mbuf Library、Mempool Library）

前提: mini-eal 的 eal-pool。

- [ ] 报文元数据与数据区分开，支持预留头部、追加、裁剪和多段链。随机编辑与连续字节数组对照，空间不足时原包不变
- [ ] 把同一个包复制到多个出口，比较深拷贝和共享只读数据两种做法。一个出口改头、一个提前丢弃、一个延迟完成，彼此内容独立，最后一个引用释放时数据才回池
- [ ] 接收补充缓冲时耗尽池子，记录缺少缓冲的位置；归还后恢复收包，停机排空时没有一块缓冲仍挂在描述符上

### dpdk-burst — 批量收发和背压

依赖: dpdk-mbuf · 参考: DPDK `rte_ethdev.h`（`rte_eth_rx_burst`、`rte_eth_tx_burst`）、Intel 8254x Software Developer’s Manual

- [ ] 两个端口双向转发，批量收包、提交发送和回收完成。压小发送环，强制出现部分接收和一次也发不出去，逐包核对重试、有限排队和明确丢弃的结果
- [ ] 突发结束后只剩不足一批的包也能发出并回收，不依赖下一批流量。一个出口堵塞时反方向仍能前进
- [ ] 改变每批上限和等待凑批的策略，分别记录每包尾指针写次数、队列停留时间和尾延迟，区分一次多取几个包与主动等更多包的代价

### dpdk-qos — 用户态端口怎样分配发送机会

依赖: dpdk-burst · 参考: DPDK Programmer’s Guide（QoS Framework）、RFC 2697（Token Bucket）、Linux `tc-drr(8)`

- [ ] 在发送队列前按流分类，以可控时钟验证令牌桶的补充、突发上限和空闲后的首批发送。混合长短帧时，逐次核对按字节扣减和按包扣减的不同结果
- [ ] 对同一份到达记录比较严格优先级和按字节轮转，记录低优先级队列的最长等待与各流获得的字节。持续积压时按轮次和配额核对进度，对端用序号检查流内顺序
- [ ] 底层只接受部分批次时，未发送的包仍有唯一持有者，不重复扣费。停止接收并排空后，输入数等于对端收到数加明确丢弃数，缓冲池回到基线

## 同一个接口驱动不同设备

### dpdk-virtio — 用另一种环驱动同一段转发程序

依赖: dpdk-burst · 参考: OASIS VirtIO Specification（PCI Transport、Device Initialization、Split Virtqueues、Network Device）；实现参考 DPDK `drivers/net/virtio/`

前提: 提供 modern virtio-net-pci、可协商 VIRTIO_F_ACCESS_PLATFORM 且实际翻译 DMA 的虚拟平台，可用 QEMU 配合虚拟 IOMMU。先用不同于 GPA 的 IOVA 验证地址路径，因为仅枚举到 IOMMU 不能证明这块网卡受它约束。

- [ ] 从 PCI capability 找到各区域，完成复位、feature 协商和队列启用，轮询 split ring。拒绝必要特性时停在可诊断的状态，未就绪的队列不能收发
- [ ] 从两个驱动提取端口接口，转发程序不识别描述符格式。两种同类端口和混合端口都通过同一组收发、部分发送和回绕测试；两端 Linux 主机经转发程序互相 ping 通
- [ ] 对每个屏障写明它排序的两次访问，分别检查描述符发布、完成后读取和通知抑制。用可控制设备侧交错的队列模型或内存模型给出移除必要屏障后的反例，不能只靠 x86 上长时间收发

### dpdk-offload — 抓到的包为什么和线上不同

依赖: dpdk-virtio · 参考: OASIS VirtIO Specification（Network Device）、Linux `Documentation/networking/segmentation-offloads.rst`

前提: 对端能分别启闭校验和、TCP 分段和合并接收缓冲特性。

- [ ] 一帧占多个接收缓冲时按实际段数拼接，跨环尾和一批只取到部分段时都不会把下一帧接错
- [ ] 同一段 TCP 数据分别由软件和设备完成校验和与分段。在卸载之前看元数据，在分段之后逐帧核对长度、序号、校验和与重组结果
- [ ] 从支持卸载的端口转发到不支持的端口，按出口能力补齐处理；禁用特性后，提交给设备的描述符里没有残留的卸载请求

### dpdk-rss — 一条流究竟由哪个核处理

依赖: dpdk-virtio · 参考: OASIS VirtIO Specification（Network Device，Control Virtqueue、Multiqueue、RSS）

前提: 网卡提供多队列和可配置的 RSS，端到端路径能把帧送到选中的队列。

- [ ] 通过控制队列启用多对队列，每对归一个工作核。用独立实现计算测试流的哈希和重定向表索引，逐流核对接收队列和处理核
- [ ] 固定映射时同一流保持顺序，修改表项并排空旧队列后只有命中该项的流迁移。比较一条大流和许多小流，解释队列多但某个核仍然饱和的情况

## 把工作分给不同的核

### dpdk-pipeline — 一个核做到底还是分工传递

依赖: dpdk-burst · 参考: DPDK Programmer’s Guide（Poll Mode Driver、Ring Library）

前提: mini-eal 的 eal-ring，至少两个可用工作核。

- [ ] 对同一批输入分别采用 run-to-completion 和流水线：一个核收、处理、发，或通过有界环把处理交给另一个核。用同一份转发决定核对每个出口的序号和内容
- [ ] 暂停一个处理阶段，观测积压如何向上游传播；恢复、排空和停机后，逐流顺序与缓冲归属正确，满环不会让退出命令永久等候
- [ ] 固定总核数和输入，改变每包处理量与突发长度，比较跨核交接次数、每核忙闲比例、吞吐和尾延迟

### dpdk-wakeup — 空闲时让出 CPU

依赖: dpdk-burst · 参考: Intel 8254x Software Developer’s Manual（Interrupts）、`linux/vfio.h`、`epoll(7)`

前提: mini-eal 的 eal-irq，实验网卡能通过 VFIO 提供接收中断。

- [ ] 同一端口支持持续轮询和空闲后开启中断、复查队列再睡眠。核对设备中断原因、设备确认和 VFIO 的解除屏蔽，处理后能再次进入等待
- [ ] 在开启中断两侧和复查后各只送一个包，逐次验证无需第二个包就能收到；比较空闲、稀疏和满载时的 CPU 时间、唤醒次数和首包延迟

### dpdk-switch — 究竟绕过了内核的哪一段

依赖: dpdk-pipeline, dpdk-wakeup · 参考: Linux `Documentation/networking/af_xdp.rst`、`packet(7)`

前提: mini-switch 的 switch-userspace 和 switch-afxdp，能在同一实验拓扑上切换端口实现。

- [ ] 作为 mini-switch 的端口，不改转发逻辑，通过 MAC 学习、泛洪、VLAN 隔离和拥塞测试，出口集合与内核网桥一致
- [ ] 同一组帧依次经过内核网桥、AF_PACKET、tc、XDP、AF_XDP 和用户态驱动。核对实际启用的复制与卸载模式，用每包 CPU 时间、系统调用、VM exit 和丢包位置解释差别

## 从驱动换到设备一侧

### dpdk-vhost — 把虚拟机的网卡接成一个端口

依赖: dpdk-virtio · 参考: QEMU `docs/interop/vhost-user.rst`（Memory Regions、Ring States）、OASIS VirtIO Specification（Network Device）

前提: 后端和 VMM 在同一台 Linux 上运行，前端可用 mini-vmm 的 vhost-user-net 或 QEMU，虚拟机内存可共享。用软件回环端口即可验证协议，无需接管宿主机网卡。

- [ ] 用 Unix socket 协商内存和队列，分别追踪一帧从 guest TX 到后端收包、从后端发包到 guest RX 的描述符与完成记录，确认 socket 传控制消息而帧在共享内存里
- [ ] 先经自有缓冲复制，再让转发阶段只读借用 guest TX 数据。故意推迟最后一个读者，验证借用期间不能提前归还描述符，比较两种方式的复制字节数和队列占用
- [ ] 同时接两台虚拟机互发带序号的帧；其中一台停队列、替换内存映射或断开时，先结束对旧映射的访问，另一端仍可收发。用 mini-vmm 与 QEMU 分别验证互通
