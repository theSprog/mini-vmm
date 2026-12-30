# mini-switch 里程碑

容器和虚拟机的网络。先用内核现成的部件搭起来，再把转发这一件事依次搬到用户态、tc、XDP 和 AF_XDP，用同一套拓扑和同一套测试比较每种做法：每个报文经过内核的哪些部分，各自省掉了什么，又失去了什么。

贯穿全部里程碑的保证：任何拓扑变化期间不转发错误的报文，不形成环；程序退出后网卡、路由和挂载的 BPF 程序都不剩。

## 用内核的部件

### switch-topology — 用 netlink 搭出网络

依赖: 无 · 参考: `rtnetlink(7)`、`veth(4)`、Linux `Documentation/userspace-api/netlink/`、`Documentation/networking/bridge.rst`

- [ ] 自己的 netlink 库能建立和删除 network namespace、veth、网桥、VLAN、地址、路由和邻居，报文的组装和解析有单元测试
- [ ] 一份描述文件声明想要的拓扑，执行后内核状态与之相同；重复执行不产生任何改动，中途失败能继续
- [ ] 订阅内核的变更通知，外部改动（例如有人删了一条路由）能被发现并恢复；通知缓冲区溢出时重新完整读取一次
- [ ] 用 `ping`、`iperf3` 和抓包验证拓扑，跟踪一个报文从发送方到接收方经过的内核函数

### switch-qos — 报文在哪个出口排队

依赖: switch-topology · 参考: `tc-tbf(8)`、`tc-htb(8)`、`tc-fq_codel(8)`、RFC 3168（ECN）、Linux `include/uapi/linux/pkt_sched.h`

- [ ] 让一条持续大流和一条短请求流争用同一出口。用 TBF 限制总速率、HTB 划分保底和可借用带宽，按对端收到的字节与 `tc -s` 的队列、借用及丢弃计数核对；短时突发与稳态分开计算
- [ ] 固定瓶颈，对照 FIFO 和 FQ-CoDel 的排队时间、短流尾延迟与吞吐。分别发送可标记和不可标记的流量，用抓包和 qdisc 计数区分 ECN 标记与丢包
- [ ] 改变瓶颈所在端口，证明规则只约束经过该出口的报文。撤销策略后队列与分类规则恢复原状，重放基线确认限额解除

## 用户态转发

### switch-userspace — 用户态的二层交换机

依赖: switch-topology · 参考: IEEE 802.1D（学习与转发）、IEEE 802.1Q、`packet(7)`、Linux `Documentation/networking/segmentation-offloads.rst`

- [ ] 用 AF_PACKET 从各端口收发，按源 MAC 学习、老化，未知目的地和广播向其余端口泛洪；MAC 换端口后转发随之改变
- [ ] VLAN 的 access 和 trunk 端口正确地加减标签，不同 VLAN 之间不串流量
- [ ] 正确处理 `virtio_net_hdr` 里的校验和与 GSO 信息：不会把没算完校验和的报文当成完整的发出去，大包只在必要时切开
- [ ] 随机的端口、VLAN 和 MAC 组合与内核网桥对比，两边把每个报文送到相同的端口集合
- [ ] 端口的收发和转发逻辑分开；除了 AF_PACKET，端口还可以是一条 unix 字节流，每一帧前面是 4 字节大端的长度（QEMU 的 `-netdev stream`）。交换机因此也能在 host 上以普通用户运行，把三台以上的虚拟机接在同一个二层网络里，不需要 TAP；其中一台断开、重连或者来不及收时，别的端口不受影响

### switch-router — 用户态的路由器

依赖: switch-userspace · 参考: RFC 1812（路由器要求）、RFC 826（ARP）、RFC 791 与 RFC 792、RFC 1191（路径 MTU 发现）、RFC 8200、RFC 4861（邻居发现）、RFC 4443（ICMPv6）

交换机看 MAC、不改报文；路由器看 IP 地址，每一跳都重新填写以太网首部。这里自己维护内核平时代为维护的那些表，和在 tc 里借用内核路由表的做法对照。

- [ ] 复用交换机的端口，连接几个不同的网段；路由表支持最长前缀匹配，用随机的前缀和地址与内核的 `ip route get` 对比
- [ ] 自己解析下一跳的 MAC：ARP 和邻居发现，等待结果期间的报文排队且有上限，表项会老化、会重新确认，没有回答时回 ICMP 主机不可达
- [ ] TTL、首部校验和、分片、路径 MTU 和各种 ICMP 差错正确，不对差错报文再回差错；`traceroute` 能看到这一跳，IPv4 和 IPv6 都行
- [ ] 路由在运行中增删，正在传输的连接随之改走新路，不中断

## 内核里的转发

### switch-tc — 把转发搬进 tc

依赖: switch-userspace · 参考: Linux `Documentation/bpf/`、`tc-bpf(8)`

- [ ] tc 的 eBPF 程序完成学习、老化和转发，表放在 BPF map 里，控制部分仍在用户态，两种实现通过同一套测试
- [ ] 更换程序时不丢报文、不丢转发表
- [ ] 记录验证器拒绝过的写法以及它在防什么

### switch-xdp — 把转发搬到驱动入口

依赖: switch-tc · 参考: Linux `Documentation/bpf/map_devmap.rst`、内核源码 `net/core/filter.c`、`drivers/net/virtio_net.c`

- [ ] 同样的转发逻辑作为 XDP 程序运行，用 `XDP_REDIRECT` 送往别的端口，广播用 devmap 的多播
- [ ] 说明原生 XDP 与通用 XDP 的差别，以及它与 GRO、GSO 和多缓冲报文的关系；遇到无法处理的报文交回内核，而不是丢掉
- [ ] 用户态、tc、XDP 三种实现和内核网桥放在一起比较吞吐、时延和每个报文的 CPU 时间，差别能用经过的内核路径解释

### switch-afxdp — 绕过协议栈的收发

依赖: switch-xdp · 参考: Linux `Documentation/networking/af_xdp.rst`、`Documentation/bpf/map_xskmap.rst`

- [ ] 用户态交换机改用 AF_XDP，四个环的所有权规则有断言检查，不泄漏也不重复使用任何一块 UMEM
- [ ] 复制模式和零拷贝模式都能工作，不支持零拷贝时明确报告
- [ ] 忙轮询与唤醒两种方式下比较时延和 CPU 时间

## 三层与跨机

### switch-l3 — 路由、NAT 与连接跟踪

依赖: switch-tc · 参考: RFC 1812（路由器要求）、RFC 1624（增量校验和）、RFC 4787 和 RFC 5382（NAT 对 UDP 和 TCP 的行为要求）

- [ ] 最长前缀匹配转发，TTL、ICMP 差错和路径 MTU 发现正确，`traceroute` 能看到这一跳
- [ ] 自己的连接跟踪和 NAT 支持 TCP、UDP、ICMP，差错报文里嵌着的原始报头也被改写
- [ ] 一个虚拟地址分摊到多个后端，后端增减时已有的连接不换后端
- [ ] 连接表被占满时老连接不受影响，新连接的失败是明确的

### switch-vxlan — 跨两台虚拟机的二层网络

依赖: switch-l3 · 参考: RFC 7348、Linux `Documentation/networking/vxlan.rst`

- [ ] 两个 mini-vmm guest 里的容器在同一个二层网络里互通，隧道报文由自己封装，并能与内核的 vxlan 设备对接
- [ ] 目的地由控制部分下发，不靠泛洪；ARP 由本地代答
- [ ] 隧道占去的字节不会造成“小包通、大包不通”，内层校验和与 GSO 正确
- [ ] 容器从一台搬到另一台之后，已有的连接继续工作

### switch-torture — 拓扑不断变化时的转发

依赖: switch-afxdp, switch-vxlan · 参考: Linux `tools/testing/selftests/net/`

前提: mini-vmm 的 guest-runner

- [ ] 持续传输时随机增删端口、改 VLAN、换程序、改队列数、复位网卡，每个报文要么送到正确的地方要么被计入丢弃，不会送错，也不会重复
- [ ] 用 `netem` 制造丢包、乱序、重复和损坏，上层的 TCP 数据始终正确
- [ ] 在 KASAN 和 lockdep 内核上运行，结束后引用计数都归零，网卡能删干净
