# mini-rdma 里程碑

用普通的 socket 传数据，两边的内核都要参与：复制、分段、确认、唤醒进程。RDMA 把可靠传输放进网卡，程序把请求直接放进网卡的队列，网卡按地址读写对方进程的内存，对方的 CPU 完全不知道发生过这件事。分布式存储和多机训练都建立在它上面。

没有这样的网卡也能学：内核的 `rdma_rxe` 用软件在任何以太网接口上实现 RoCEv2，编程接口和线上的报文与硬件相同。它的传输仍由 CPU 完成，所以这里学到的是编程模型、协议和各种出错的情形，测出来的速度不代表硬件。

贯穿全部里程碑的保证：对方只能访问明确登记并授权的那一段内存；交给网卡的缓冲，在完成通知到来之前程序不碰；每个请求恰好得到一个结果，成功或者明确的错误。

全部里程碑的前提: 两台能互相 `ping` 的 mini-vmm guest，guest 内核开启 `CONFIG_INFINIBAND_USER_ACCESS` 和 `CONFIG_RDMA_RXE`，装有 rdma-core

## 编程模型

### rdma-verbs — 队列对与可靠传输

依赖: 无 · 参考: rdma-core 的 libibverbs 手册页、InfiniBand Architecture Specification Volume 1、Linux `Documentation/infiniband/user_verbs.rst`

- [ ] 登记内存，建立完成队列和队列对，自己经一条 TCP 连接交换双方的参数，把队列对一步步带到可以收发的状态；每一步缺了什么会怎样写清楚
- [ ] 用 send 和 receive 传输内容正确的数据；对方没有准备好接收缓冲时的等待和放弃都符合设定的次数
- [ ] 完成通知可以轮询，也可以等事件，等事件时不会漏掉在开始等待之前刚到的那一个
- [ ] 一个队列对出错之后，排在后面的请求都以明确的错误结束，重新建立后能继续用

### rdma-onesided — 不惊动对方的读写

依赖: rdma-verbs · 参考: InfiniBand Architecture Specification Volume 1（RDMA READ、RDMA WRITE、ATOMIC、Memory Management）

- [ ] 写入和读取对方的内存，对方的进程停在那里不运行也能完成
- [ ] 越界、没有授权、授权已经撤销的访问都被拒绝，不改动任何字节
- [ ] 说明写入的数据对方什么时候能看到、怎样知道已经写完，以及请求之间的次序有哪些保证、没有哪些保证，各有一个测试
- [ ] 用远程的原子操作实现一把锁，持有者崩溃之后别人能接手

## 协议

### rdma-wire — 自己实现 RoCEv2 的一端

依赖: rdma-onesided · 参考: InfiniBand Architecture Specification Volume 1 的传输层和 RoCEv2 附录；实现参考 Linux `drivers/infiniband/sw/rxe/`

- [ ] 一个用户态程序经普通的 UDP socket 扮演可靠连接的一端，能和内核的 rxe 互相收发、读写，包括校验和（ICRC）和跨多个包的消息
- [ ] 序号、确认和重传正确：用 `netem` 制造丢包、乱序、重复，两边的数据仍然一致，每个请求只执行一次，原子操作尤其如此
- [ ] 说明这里的重传和 TCP 有什么不同，丢包为什么代价大得多，数据中心为什么因此要用流控和 ECN 避免丢包

### rdma-qos — 拥塞反馈与链路暂停有什么不同

依赖: rdma-verbs · 参考: RFC 3168（ECN）、InfiniBand Architecture Specification（RoCEv2 Congestion Management）、IEEE 802.1Q（Priority-based Flow Control）、`dcb-pfc(8)`、`rdma-statistic(8)`

- [ ] 让多个发送者汇聚到一个受限出口，分别记录交换端队列、线上 ECN 字段和接收端完成。软件 RoCE 可验证流量分类与排队；只有观察到 CNP 与发送速率变化才判断拥塞反馈生效
- [ ] 在支持拥塞管理的设备上分别对照开关 ECN 标记时的 CNP、重传与发送速率；在支持 PFC 的独立物理链路上按优先级核对暂停帧和受影响的流，区分端到端降速和逐跳暂停
- [ ] 独立对照流分别与热点流共享和隔离优先级，核对两者的进度与数据。没有对应设备或计数器时标明哪一段未验证，不能用软件限速代替硬件 PFC 的证据

## 应用

### rdma-kv — 不经过服务端 CPU 的键值存储

依赖: rdma-onesided

- [ ] 客户端用单边读直接查服务端内存里的哈希表，能发现正在被修改的表项并重试，不会返回一半新一半旧的内容
- [ ] 写入经服务端执行，客户端断开时服务端收回它的授权和资源，别的客户端不受影响
- [ ] 与同样功能的 TCP 版本对比每次请求里两边各用了多少 CPU，说清软件实现掩盖了哪些差别
