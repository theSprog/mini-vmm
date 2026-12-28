# 从零入门虚拟化：virtio-net 网卡

## 一、没有物理网线，虚拟网卡如何通信？

### 1. TUN 和 TAP：内核网络栈与程序之间的接口

在 Linux 中，一块网络设备并不一定对应真实硬件。

`eth0` 可以对应物理网卡，`tap0` 可以对应一个用户态程序。它们都是内核注册的 `struct net_device`，都可以参与 Linux 的网络机制。

TUN 和 TAP 共用 `drivers/net/tun.c` 驱动和 `/dev/net/tun` 字符设备。用户态打开该字符设备，通过 `TUNSETIFF` 选择工作模式并创建或绑定接口。

| | TUN | TAP |
|---|---|---|
| 模式标志 | `IFF_TUN` | `IFF_TAP` |
| 工作层级 | L3，网络层 | L2，数据链路层 |
| 传递的基本单位 | IP packet | Ethernet frame |
| 常见用途 | IP 层 VPN、隧道 | 虚拟机、以太网桥接 |

`tun0` 和 `tap0` 只是命名惯例，真正决定模式的是 ioctl 中的 flags。TAP 可以传递以太网头，因此也能承载 ARP、VLAN、广播和组播等数据。这里讨论基本报文格式，不包含可选的 packet information 或 virtio 网络头等附加元信息。

![TUN 和 TAP 所处的层级与数据边界](./assets/images/tuntap.svg)

最容易混淆的是方向。TAP 并不是一个单向拦截器，而是双向接口：

- Host 网络栈向 `tap0` **发送**以太网帧，TAP 驱动把数据排队，用户态通过 `read(tap_fd)` 取出它。这是 Host TAP 的 TX。
- 用户态通过 `write(tap_fd)` 写入以太网帧，TAP 驱动把它作为网络设备**接收到**的数据注入 Host 内核。这是 Host TAP 的 RX。

用户态程序是 TAP 的另一端。对于 mini-vmm，这个程序就是 VMM 本身，并不是 VMM 再将数据交给另一个用户态程序。



### 2. 为什么 VMM 不直接把包发出去？

Guest 生成的不是应用程序交给 TCP socket 的 payload，而是已经包含以太网头、IP 头等内容的帧。VMM 如果使用普通 TCP socket，Host 网络栈就会按照另一条通信连接重新构造协议头，这不是我们想要的行为。

TAP 提供的恰好是另一种接口：让 VMM 将已有的以太网帧交给 Host 网络世界，或者取出 Host 打算交给 Guest 的帧。VMM 不需要为此实现一套 ARP、IP 和 TCP 协议栈。

![Host 和 Guest 通过 VMM 连接两块虚拟网卡](./assets/images/direct-link.svg)

Guest 的 TX 对应 Host TAP 的 RX，Guest 的 RX 对应 Host TAP 的 TX。这里的 TX/RX 永远是相对于各自网卡而言。



### 3. Host 本机如何与 Guest 通信？

不需要物理网卡，也不需要 Bridge。想象两台计算机通过一根网线直连：Host 的网卡是 TAP，Guest 的网卡是 virtio-net，VMM 负责搬运两端的以太网帧。

本章实验把 Host 的 `tap0` 配置为 `10.0.2.1/24`，Guest 的 `eth0` 配置为 `10.0.2.15/24`。配置地址后，Host 通常自动获得一条直连路由：

```text
10.0.2.0/24 dev tap0 proto kernel scope link src 10.0.2.1
```

Host 执行 `ping 10.0.2.15` 时，如果邻居缓存中没有 Guest 的 MAC 地址：

1. Host 查询路由，发现目标在 `tap0` 所连接的子网上。
2. Host 通过 `tap0` 发送 ARP 广播，询问目标 IP 对应的 MAC 地址。
3. VMM 从 TAP 读取 ARP 帧，把它交给 Guest 的 RX virtqueue。
4. Guest 网络栈识别出这是对自己的询问，通过 TX virtqueue 返回 ARP Reply。
5. VMM 将回复写入 TAP，Host 获得 Guest 的 MAC 地址。
6. 后续 ICMP、TCP、UDP 报文就可以通过同一条虚拟链路传输。

这里是 Host 本地发送和接收，不是 Host 替第三方转发 IP 数据，因此不需要开启 `ip_forward`。VMM 必须参与本章实现的数据搬运，但不需要理解 ARP 或 ICMP 的语义。



### 4. 外部物理网络如何连接到 TAP？

如果报文来自外部物理网络，Host 的物理网卡负责收发真实信号。一种典型的接入方案是将物理网卡和 TAP 接入同一个 Linux Bridge（软件二层交换机）。

![物理网卡、Linux Bridge 和两个 TAP 的拓扑](./assets/images/bridge.svg)

Bridge 根据目的 MAC 地址及其转发表决定帧应当发往哪个端口。发往 Guest 0 的帧从 Host 的物理网卡进入 Bridge，再由 `tap0` 执行 TX，VMM 读取后交给 Guest 0。

这里会产生一个自然的问题：Guest 0 的 MAC 地址又不是物理网卡自己的 MAC 地址，为什么物理网卡愿意接收？

> 物理网卡既可以开启混杂模式，也可以在硬件能力允许时配置多个单播 MAC 过滤地址。
>
> Linux Bridge 的 `br_manage_promisc()` 会根据端口状态等条件管理混杂模式；
>
> 满足条件并且网卡支持单播过滤时，也可以利用静态 FDB 地址同步来避免某些端口始终处于混杂模式。
>
> 
>
> 混杂模式并不意味着整个局域网的流量都会涌进来。上游物理交换机通常已经学习到多个 Guest MAC 位于 Host 所连接的那个端口，其他端口之间的已知单播通常不会被转发到这里。

两台 Guest 通过 Host 的软件 Bridge 通信则完全可以不经过物理网卡。另外还存在基于三层路由、NAT 等接入方式，但它们不是本章的重点。



## 二、三条 virtqueue：队列的方向与 buffer 的所有权

mini-vmm 提供一对收发队列和一条控制队列：

| 队列编号 | 名称 | 用途 |
|---|---|---|
| 0 | RX virtqueue | Guest 接收报文 |
| 1 | TX virtqueue | Guest 发送报文 |
| 2 | Control virtqueue | 修改网卡运行状态 |

控制队列需要协商对应 feature。规范允许多对收发队列；本章只有一个 I/O 线程，故采用一对队列的简单设计。

每条 split virtqueue 有一张 descriptor table 和两条 ring。因此在这里，三条 virtqueue 意味着三张描述符表、六条 ring，而不是六条独立的 virtqueue。

![TX、RX 和 Control 队列各自的 descriptor、avail 和 used](./assets/images/queues.svg)

无论是 TX 还是 RX，ring 的职责始终不变：Driver 提交 avail entry，Device 返回 used entry。数据并不存放在 ring entry 本身，而是存放在 descriptor 指向的 Guest 内存中。

- TX：Guest 已经有数据，提交供 Device 读取的 buffer。VMM 读取并写入 TAP，完成后归还 buffer。
- RX：Guest 还没有数据，预先提交供 Device 写入的空 buffer（`VRING_DESC_F_WRITE`）。VMM 从 TAP 收到帧后将它写进去，再归还 buffer。

![同一种 buffer 交接协议，不同的数据访问方向](./assets/images/buffer-ownership.svg)

Guest 初始化 RX queue 时可以尽量填满它。例如 256 个单描述符 buffer，每个 2 KiB，总计 512 KiB 的接收空间。Device 完成接收后，Driver 消费 used entry，将报文交给 Guest 网络栈，并适时补充新的空 buffer。

`used` 的含义是 Device 已经完成对该 buffer 的使用，而不是网络层面的发送成功。TX used entry 不代表远端已经收到报文；RX used entry 也不代表 Guest 网络栈已经消费了报文。

> [!note]
>
> **avail 与 used 描述的是 buffer 使用权的交接，而非数据流向。** 



## 三、为何会有 64 KiB 的报文：Checksum、TSO、GSO 和 GRO

现在数据能流动了，但仍然存在一个问题：Guest 和 Host 是否必须在每次交接时，都把报文处理成能够直接在物理网络上传输的格式？

### 1. Checksum Offload：传递尚未完成的工作

以 TCP 为例，发送端需要计算校验和，接收端验证数据是否发生损坏。计算涉及 TCP 头、payload 以及 IP pseudo header。遍历大量 payload 本身就是一项工作，可以推迟到网卡或其他处理单元完成。

Checksum offload 的基本思想是：网络栈先准备部分校验和和相关元信息，告诉下一层从哪里开始计算、把结果写到哪里。负责完成计算的一方不必是物理网卡；虚拟化场景中也可以由 Host 软件完成，或继续卸载给物理网卡。



### 2. TSO：MTU 没有变，分段的时机变了

假设一次 TCP 发送包含 5840 字节数据，以太网 MTU 为 1500，IPv4 和 TCP 头各占 20 字节，没有 options。则 MSS 为 1460 字节，这批数据可以分为四个 TCP segment。

真正的 TCP 分段不只是把 payload 切成四份，还需要为每段生成或修改协议头，包括长度、TCP sequence number、校验和以及适用的 flags。

- TSO（TCP Segmentation Offload）让网络栈可以提交一个大数据单元，并附带 MSS 等信息，让下一层负责分段。
- GSO（Generic Segmentation Offload）是 Linux 更一般的延迟分段机制，当下一层无法承担分段时，可以在软件中完成。
- GRO（Generic Receive Offload）则在接收方向合并满足条件的多个报文，以减少后续逐包处理。

![延迟分段与接收聚合的对比](./assets/images/segmentation.svg)

因此，virtio-net 所处理的 64 KiB 大帧，通常应理解为携带分段或聚合语义的内部网络数据单元，而非真的要在 MTU 为 1500 的物理链路上发送一帧 64 KiB 的 Ethernet frame。64 KiB 在这里是用于说明问题的典型数量级，不是所有 GSO 格式的统一上限。



### 3. virtio_net_hdr：数据与处理语义一起传递

普通以太网帧无法告诉接收者「校验和还没有完成」或「这段数据需要按 MSS 分段」。virtio-net 因此在以太网帧前添加一个网络头。本章使用基础的 12 字节 `virtio_net_hdr_v1` 布局，不考虑额外的 hash report 等扩展：

```c
struct virtio_net_hdr_v1 {
    __u8   flags;
    __u8   gso_type;
    __le16 hdr_len;
    __le16 gso_size;
    __le16 csum_start;
    __le16 csum_offset;
    __le16 num_buffers;
};
```

| 字段 | 含义 |
|---|---|
| `flags` | `NEEDS_CSUM` 表示需要完成校验和；`DATA_VALID` 表示校验已被验证等接收语义 |
| `gso_type` | 分段类型，例如 NONE、TCPV4、TCPV6 |
| `hdr_len` | 分段所需协议头长度信息 |
| `gso_size` | 每个分段的 payload 大小 |
| `csum_start` | 校验和计算的起始偏移，相对于以太网帧起点 |
| `csum_offset` | 校验和字段相对于 `csum_start` 的偏移 |
| `num_buffers` | 接收时用于描述报文占用的 buffer 数（mergeable RX） |

以没有 VLAN 和 options 的 IPv4 TCP 为例，Ethernet header 为 14 字节，IP header 为 20 字节，TCP checksum 字段位于 TCP header 偏移 16 字节处。上述四段发送的示例可以用以下信息表达：

```c
flags       = VIRTIO_NET_HDR_F_NEEDS_CSUM;
gso_type    = VIRTIO_NET_HDR_GSO_TCPV4;
hdr_len     = 54;
gso_size    = 1460;
csum_start  = 34;
csum_offset = 16;
```

![virtio 网络头与以太网帧中的偏移关系](./assets/images/network-header.svg)

这里的网络头是元数据，不是以太网协议头的一部分，不能作为真实网络报文内容发送出去。

Linux TAP 在启用 `IFF_VNET_HDR` 后也能识别这种元数据。注意 TAP 默认的网络头是 10 字节的旧格式；本章需要使用 `TUNSETVNETHDRSZ` 将其设置为 12 字节，使两端的数据边界一致。



### 4. 现在再问：为什么已经有 e1000，还需要 virtio-net？

e1000 的 TSO 接口来自真实硬件。Guest 将大数据和 TSO 上下文描述符交给网卡。在本章的 e1000 模拟器里，VMM 必须模拟这种硬件行为，在软件里分段、修改头部并计算校验和，然后逐帧写入 TAP。

而 virtio-net 的接口可以直接表达尚未完成的工作。VMM 可以将大数据和 offload 元信息交给 TAP，让 Host 根据最终的数据路径决定何时完成分段或校验和；如果通信终止于 Host 本机，就可能完全不需要构造那些小以太网帧。

![同一次 TCP 发送在 e1000 和 virtio-net 中的分段位置](./assets/images/paths.svg)

**半虚拟化的价值不是更逼真地模拟一块硬件，而是建立 Guest 与 Host 能够共同理解的接口，避免无意义的中间工作。**



### 5. 发送路径：mini-vmm 的实现（工程细节）

发送的 chain 是「网络头 + 帧」，全部设备可读。`tx_one()` 先把 12 字节网络头拷进 VMM 自己的变量，之后只使用这份拷贝，确保检查和使用针对同一份元数据。

检查的是「要求的 offload 有没有协商过」：

| 网络头里的要求 | 需要协商过 |
|---|---|
| `flags` 有 `NEEDS_CSUM` | `VIRTIO_NET_F_CSUM` |
| `gso_type` 是 TCPV4 / TCPV6 | `HOST_TSO4` / `HOST_TSO6`，本实现还要求 `NEEDS_CSUM` |

不合格的帧丢掉，计数并打印诊断。检查通过后，`flags` 只保留 `NEEDS_CSUM`，再用 iovec 拼出「VMM 里的网络头拷贝 + Guest 内存里的帧数据」，一次 `writev` 交给 TAP。这里避免的是 VMM 内部对帧数据的额外复制，并不意味着整个端到端路径零拷贝。

一次 `handle_queue` 最多发 64 帧，每批只发布一次 `used.idx`、判断一次中断。额度用完就返回，让出 `io_lock`，由 virtio 层把这条队列重新排进事件循环。



## 四、接收空间如何分配：Mergeable RX Buffer

buffer 是单独分配的一块内存，由 `descriptor` 指向，那么问题在于，RX 时 guest 应该预先给多大的空间呢

![](./assets/images/descriptor-buffer.svg)

发送时先有数据，再决定 buffer 的大小；接收时先有 buffer，下一帧是什么却不知道。这就是 RX 与 TX 的根本差别。

假设 Guest 要同时接收很小的 ARP 帧以及接近 64 KiB 的 GSO 数据单元。如果为每个 buffer 都预留最大的空间，接收小报文时就会浪费大量内存。

规范提供两种模式：

- 不协商 `MRG_RXBUF`：一帧必须放入一个可用 buffer（可以由多个 descriptor 组成）。Driver 必须按允许接收的最大数据单元准备空间。
- 协商 `MRG_RXBUF`：一帧可以占用多个连续的 available buffer，第一个 buffer 的网络头中用 `num_buffers` 记录数量。Linux virtio-net 通常在设备提供并满足条件时协商这一 feature。

![一帧装进三个 mergeable 接收 buffer](./assets/images/mergeable.svg)

例如每个 buffer 为 2048 字节，一个包含 65536 字节帧数据和 12 字节网络头的数据单元，需要 `ceil((65536 + 12) / 2048) = 33` 个 buffer。这里假设所有 buffer 的实际可写容量均为 2048 字节。



### 1. 为什么不能写完一块就立即交还一块？

Guest 需要从第一个 buffer 中知道 `num_buffers`，才能把后续的 buffer 组成完整报文。如果 Device 已经发布第一块的完成状态，Guest 就可能马上消费，而 Device 还不知道剩余的空间是否足够。

`rx_put()` 因而采用「一边取 buffer，一边写入数据，最后一起发布」的策略：逐个取得 buffer 并写入字节流，成功后回填 `num_buffers`，再把相应完成项发布给 Driver。

如果中途发现空间不足，使用 `vq_rewind()` 退回已经取出的 buffer，不将半个报文作为完成结果交给 Guest。

退回的是 buffer 的使用进度；先前写进去的字节不一定需要恢复，只要尚未发布完成，Driver 就不应该消费它们。

`num_buffers` 的两个字节也可能分处不同的 descriptor 段。本实现先记录各自地址，整帧完成后分别填写。接收方向同样支持批量发布：后端读完一批帧后，调用 `virtio_net_rx_batch_end()` 发布 `used.idx` 并判断通知。



### 2. 暂时放不下，与永远放不下

假设整个 RX queue 的容量为 512 KiB，但之前交付的报文尚未被回收，只剩 16 KiB。此时来到一个需要约 64 KiB 的数据单元，Device 可以等 Guest 消费先前的 used buffer 并补充空间。这是暂时不足。

反之，如果整个队列全部提交也只有 32 KiB，而最大允许到达的数据单元超过 64 KiB，那么等待就无法解决问题。Device 等更多 buffer，Driver 等 Device 归还已有 buffer，接收路径可能停滞。

本章明确处理了未协商 mergeable 时单个 buffer 放不下报文的情况：丢弃该帧并退回 buffer。


**等待的前提是所需资源将来确实有机会满足。** 



## 五、背压：空间不够时，报文放在哪里？

当 `virtio_net_receive()` 返回 `NETDEV_RX_FULL`，mini-vmm 后端保留手中的当前帧，停止读取 TAP。尚未读出的帧留在 Host 内核的 TAP 队列中。如果 TAP 队列也满了，Host 可能丢包。

停止监听 TAP 的可读事件很重要：否则 TAP 一直可读，VMM 一直重试空间不足的 RX queue，就会产生没有进展的空转。

### 1. 大包会不会阻塞后面的小包？

会。假设当前只有 16 KiB 的 RX 可用空间，队头是一个 64 KiB 大包，后面却都是 1 KiB 的小包。由于本实现暂停读取 TAP，虽然剩余空间足以装入小包，但它们仍然要等待前面的大包。这叫 `Head-of-Line Blocking`（队头阻塞）。

![FIFO 队头阻塞与允许小包绕行的代价](./assets/images/hol.svg)

是否可以让小包先上车？可以设计额外的缓存和调度机制，但如果小包源源不断地消耗刚补充的空间，可用容量可能始终达不到大包的需求，于是出现 starvation（饥饿）。此外，改变同一流的报文交付顺序也可能导致不必要的乱序处理。

| 策略 | 收益 | 代价 |
|---|---|---|
| FIFO | 简单、维持交付顺序 | 队头阻塞 |
| 小包优先 | 提高当前空间利用率 | 大包可能饥饿、报文乱序 |
| 有限次数绕行 | 缓解阻塞并限制绕行 | 增加调度状态 |
| 为大包保留空间 | 在总容量足够且持续补充时保障进展 | 部分空间暂时无法使用 |

本章选择 FIFO，不额外维护一套调度器。这是一种复杂性与收益之间的取舍，不表示 FIFO 对所有网络负载都是最佳方案。



### 2. Guest 补充空间后，Device 如何知道？

TX queue 提交的是待发送的数据，通常意味着 Device 有新工作。RX queue 提交的只是空 buffer，即便 Driver 补充了它们，TAP 也未必有数据要接收。

正常情况下 Device 在 TAP 可读时主动寻找 RX buffer，不需要 Driver 为每次补充都 kick。只有因接收空间不足而暂停时，Driver 的通知才是恢复数据通路所必需的。

因此本章平时抑制 RX kick，空间不足时开启。收到 kick 后，`net_handle_queue()` 关闭通知并让后端恢复读 TAP。



## 六、通知抑制：如何避免丢失唤醒？

### 1. Check–Arm–Recheck

有一种非常自然但错误的等待方式：先检查条件，如果不满足，就打开通知并等待。

![通知开启之前恰好发生了事件](./assets/images/lost-wakeup.svg)

Device 发现 buffer 不够之后，Driver 恰好补充了 buffer。由于此时通知仍关闭，Driver 不发送 kick。Device 随后开启通知并进入等待。如果之后没有新发布，Device 就永远等不到这次 kick。这不是物理中断丢失，而是同步协议中的 lost wakeup。

通用的解决思路是让两次检查夹住通知注册（Check–Arm–Recheck）：

1. 检查条件是否满足。
2. 条件不满足，开启或注册通知。
3. 再次检查条件，只有仍不满足时才进入等待。

第一次检查是快速路径优化，第二次检查才是关闭竞态窗口的关键。但这不是简单地多读一次变量。等待者必须保证通知设置在重新读取条件之前对对方可见；生产者也必须保证发布数据在读取通知状态之前可见。共享内存需要正确的访问原语和内存屏障，通知机制还必须覆盖最后一次检查到真正进入等待之间的窗口。

本章代码体现了这一思想：

```c
r = rx_put(n, &h, data, len);
if (r == NETDEV_RX_FULL && vq_kick_enable(queue(n, VIRTIO_NET_RXQ)))
    r = rx_put(n, &h, data, len);
```

`vq_kick_enable()` 在开启通知的过程中复查 Driver 的发布进度。如果发现新 buffer，就重新尝试接收。

**通知不是条件本身；通知只是提醒等待者重新检查条件。**



### 2. EVENT_IDX：不仅要开启通知，还要等待正确的事件

在普通 split virtqueue 中，可以用 flags 抑制通知。协商 `VIRTIO_F_EVENT_IDX` 后，双方可以用事件索引表达希望在哪个发布位置收到通知：

| 字段 | 谁设置 | 谁根据它决定是否通知 |
|---|---|---|
| `avail_event`（used ring 尾部） | Device | Driver 决定是否 kick |
| `used_event`（avail ring 尾部） | Driver | Device 决定是否发完成通知 |

以 `avail_event` 为例，Driver 发布一批新 buffer 后，根据 `vring_need_event(event, new, old)` 判断是否跨过阈值。暂时不考虑 16 位回绕，可以理解为 event 是否落在本次发布的半开区间 `[old, new)` 内。实际判据采用 16 位模运算。

假设 Driver 当前发布到 `avail.idx = 100`：

| Device 设置的 `avail_event` | 含义 |
|---|---|
| 100 | 下一次发布至少一个新 buffer 就达到通知条件 |
| 107 | 再发布 8 个 buffer 才达到条件 |
| 97 | 请求一个已经发布过的位置，本轮正常增量不会触发它 |
| 100 + 32768 | 离当前位置最远，一次发布最多 32768 个 buffer，不会达到条件；`vq_kick_disable()` 用它表示“现在不要通知” |

等待未来第 8 个 buffer 不一定是错误，但如果 Driver 只能再提交 5 个，并且必须等待 Device 归还 buffer 才能提交更多，就可能陷入循环依赖。此时即使使用 double check，也不能弥补一个本身不可达的等待条件。



### 3. 本章的 EVENT_IDX bug

当 Device 发现空间不足时，`last_avail` 不一定等于 `avail.idx`。

假设 Device 下一个要取的位置为 97，Driver 已经发布到 100，三个剩余 buffer 不足以容纳当前帧。Device 将它们保留，等待 Driver 继续补充。

![avail_event 应当跟随 Driver 的发布进度，而不是 Device 的消费进度](./assets/images/event-idx.svg)

错误的做法：`avail_event = last_avail`（97）。Driver 再发布 64 个 buffer，范围是 `[100, 164)`，并未跨过 97，因而不会因这个阈值 kick。若双方因此停止进展，不能指望下标回绕来恢复。

正确的等待对象是下一次新发布，即 `avail_event = avail.idx` 的当前快照（100）。设置之后还需要在正确的内存排序下检查 Driver 的发布进度是否相对于该快照发生变化，避免快照读取、阈值写入之间的竞态。这里不能把「仍有未消费的旧 buffer」直接等同于「出现了新的补充」。

这个 bug 在 mini-vmm 之前的 virtio-blk 使用场景中没有暴露，因为 Device 通常在取空队列后才打开通知，那时两个索引刚好相同。virtio-net 的 mergeable RX 允许 Device 留着若干不足以容纳一帧的 buffer 不消费，打破了这个隐含前提。

修复在 `virtqueue.c` 里只有一行，两层测试守着它：`virtqueue_test` 验证剩余 buffer 存在时下一次发布的通知条件，`virtio_net_test` 模拟 mergeable RX 空间不足后继续补充的过程。



### 4. 等待的事情永远不来怎么办？

要区分三种性质不同的问题：

| 问题 | 应对方式 |
|---|---|
| 条件已经发生，但通知被错过 | 正确的通知注册、复查和内存排序 |
| 等待条件已经过去或依赖自己先取得进展 | 修改等待条件，消除循环依赖 |
| 外部确实可能永远不提供资源 | 根据接口语义选择等待、取消、超时或丢弃 |

例如 Guest 已经停止补充 RX buffer，此时 Device 暂停接收可能是合理行为。超时醒来并不能凭空产生 buffer。不能依赖一个定时器去掩盖 `EVENT_IDX` 的协议错误。

> Review 时问：开启通知后是否重新检查？等待条件是否可达？促成事件的一方是否反过来依赖等待者先取得进展？



## 七、运行时修改配置：旧数据怎么办？

### 1. Feature negotiation 不等于运行时开关

TX 和 RX 都有 offload，但它们的控制语义不同。

| Feature | 表示的能力 |
|---|---|
| `VIRTIO_NET_F_CSUM` | Device 能完成 Driver 发来的部分校验和 |
| `VIRTIO_NET_F_HOST_TSO4/6` | Device 能处理 Driver 发来的 TCPv4/v6 分段请求 |
| `VIRTIO_NET_F_GUEST_CSUM` | Driver 能接收带部分校验和的数据 |
| `VIRTIO_NET_F_GUEST_TSO4/6` | Driver 能接收 TCPv4/v6 GSO 数据 |

这些 feature 在初始化时协商。若协商了 `VIRTIO_NET_F_CTRL_GUEST_OFFLOADS`，Driver 可以通过 `GUEST_OFFLOADS_SET` 修改接收方向当前开启的 offload 集合。命令中的 64 位 bitmap 只能启用已经协商过的对应能力。

mini-vmm 通过 `TUNSETOFFLOAD` 把 Guest 的接收要求同步到 TAP：`GUEST_CSUM` 对应 `TUN_F_CSUM`，`GUEST_TSO4/6` 对应 `TUN_F_TSO4/6`。初始化阶段同步失败则拒绝 `FEATURES_OK`；运行中按控制命令修改设置。本实现也检查 TSO 与 checksum 的依赖关系。这里描述的是本章支持的基本 TCP offload 组合，不将 `NEEDS_CSUM` 的要求泛化到所有网络 offload 类型。



### 2. 为什么 TX 和 RX 的问题不对称？

TX 关闭 TSO，改变的是 Guest **以后如何生成报文**。Device 初始化时承诺的 `HOST_TSO4` 能力没有被撤销，所以已经提交的 GSO 大包仍可正常处理。

RX 关闭 GSO 接收，改变的是 Guest **希望以后收到什么格式的报文**。已经在 TAP 中排队的大包却不会自动消失。如果新接收路径真的无法处理它们，就需要考虑兼容性。

> 例如，Linux 启用 XDP 时会关闭相关 RX offload，而新的 XDP 接收路径无法直接处理旧的 GSO 报文，因此需要在消费时识别并丢弃它们。

如果 Device 也可以运行时撤销自己的 TX offload 处理能力，那么 TX 同样会出现历史请求与新能力不兼容的问题。真正的差异在于生产者停止使用某项能力，还是消费者改变接收要求。



### 3. 配置改变了，历史数据并没有改变

![配置切换时，三个位置都可能留有旧格式数据](./assets/images/inflight.svg)

假设 Guest 发出控制命令关闭 GSO 接收，VMM 修改 TAP 的 offload 设置并返回 OK。这只说明控制面发生了变化，不能据此认定所有数据面的旧对象都已经处理完毕。

旧数据至少可能出现在三个位置：Host TAP 内核队列、VMM 已读出但尚未交付的帧，以及 Guest RX used ring 中已经交付但尚未被 Guest 消费的 buffer。甚至 Guest RX avail ring 中还可能有按照旧配置预先分配的空 buffer。

处理历史数据有多种思路：drain（先处理完再切换）、flush（丢弃积压）、convert（转换格式）、versioning（按版本分别处理）或 revalidation（使用时重新检查）。需要结合兼容性、丢包语义和同步成本选择。



### 4. mini-vmm：在 VMM 层重新验证

本章在交付每个 RX 帧之前根据 Guest 当前 offload 设置重新检查：

| 旧报文的格式 | Guest 已不接受时的策略 |
|---|---|
| 普通帧 | 正常交付 |
| GSO 大帧 | 丢弃，不在 VMM 中重新实现 TCP 分段 |
| `NEEDS_CSUM` | 从 `csum_start` 计算到帧尾，填入 `csum_start + csum_offset` 后交付 |

补算校验和时，如果计算结果为 0，本章写成 `0xFFFF`，避免在 UDP 中被解释为没有校验和。这与 Linux `skb_checksum_help()` 使用的零值处理思路一致。

这种策略能处理尚未交付到 Guest 的旧数据，却无法撤回已经进入 RX used ring 的数据。因此仅在 VMM 层处理，并不能让配置切换成为整个数据通路上的原子操作。



### 5. QEMU 和 Linux：让消费端处理兼容性

对照 [QEMU 源码快照](https://qemu.googlesource.com/qemu/+/b6948ab01df068bef591868c22d1f873d2d05cde/hw/net/virtio-net.c)，普通用户态 virtio-net/TAP 路径中，`virtio_net_handle_offloads()` 更新当前 offload 配置并调用 `virtio_net_apply_guest_offloads()`；

`receive_header()` 主要处理网络头复制和转换（另有特定兼容处理），没有 mini-vmm 这种针对当前 offload 集合的通用逐帧重新验证。

TAP 修改 feature 也不等于清空历史 skb。因此旧格式报文仍可能交给 Guest。

Linux Guest 又如何消费它们？要区分两条路径：

| 历史报文 | 普通 RX | 本文讨论的 native XDP RX |
|---|---|---|
| GSO 大包 | 依据 header 还原 skb 信息，继续处理 | 拒绝并丢弃 |
| 部分校验和 | 依据 header 恢复校验和状态，继续处理 | 拒绝并丢弃 |
| 普通兼容报文 | 正常处理 | 正常进入 XDP 处理 |

普通网络栈关闭 `rx-gro-hw` 并不意味着它突然丧失了处理 GSO skb 的能力。因此在普通 RX 路径可以兼容这些在途报文，不需要为此清空整个队列。

XDP 则不同：安装 XDP program 时，Linux 会在对应配置下关闭不兼容的 Guest offload。暂停 NAPI 并不等于停止 Device 生产或清空 virtqueue。Linux 的 [`mergeable_xdp_get_buf()` 源码](https://code.googlesource.com/linux/torvalds/linux/+/de03b17ec046d81c4713bc54306579b9024fc513/drivers/net/virtio_net.c) 明确考虑了 XDP 安装前已经在途的报文：如果网络头仍然表示 GSO 或需要补算校验和，就拒绝它，由错误路径回收相应 buffer。

![相同的历史报文，不同的 Guest 消费路径](./assets/images/rx-compatibility.svg)

它甚至考虑到了旧配置下预先提交的空 buffer：启用 XDP 后需要额外的 headroom，但旧 buffer 未必有足够空间。代码检查实际 headroom，必要时尝试分配、复制或线性化，而不是假定所有预提交资源都自动符合新配置。

上述是对所链接源码及此前讨论的普通 RX、native XDP 路径的静态分析，不涵盖所有 QEMU 后端或 AF_XDP zero-copy 等特殊路径，也不是运行时实验结论。Virtio 1.3 的 offload 控制命令描述没有在该小节明确给出全路径 drain 保证；不能仅凭这些现象认定 QEMU 存在 bug。



## 八、控制队列：如何修改网卡状态？

前面使用了 `GUEST_OFFLOADS_SET`，还没有解释控制队列的协议。现在才有必要研究它。

控制命令本质上仍然是一条 descriptor chain。设备可读的部分包含 1 字节 class、1 字节 command 和命令数据；设备可写的部分包含 ACK（OK 或 ERR）。本章所实现的命令没有额外的返回数据。

![控制队列请求的内存布局](./assets/images/control.svg)

Driver 提交请求，Device 处理并填充 ACK，再发布 used entry。这里可以将它理解为共享内存上的请求—响应接口。由于 Driver 可以将命令切成任意合法的 descriptor 段，本章使用 `ctrl_reader` 以字节流方式解析数据，而不依赖 descriptor 的具体切分方式。



### 1. 单播、组播、广播与 MAC Filtering

以太网帧包含目的 MAC 地址。单播指向一个设备；组播指向一组接收者；广播使用 `ff:ff:ff:ff:ff:ff`，其目标是同一广播域内的所有设备。ARP 请求是广播的典型用途。组播可用于服务发现、视频分发等场景；交换机是否只向组成员转发，还取决于其组播转发机制。

![单播、组播与广播的目标集合](./assets/images/addressing.svg)

MAC Filtering 是网卡在接收路径上检查目的 MAC，避免把不感兴趣的报文交给上层。物理网卡可能在硬件中完成过滤，从而避免后续的 DMA、中断及 CPU 处理。

mini-vmm 中仍然是 Host CPU 执行 `rx_accept()`。报文已经到达 TAP，已经经过 Host 的网络处理（例如 Bridge 的 L2 转发，并不一定经过完整的 IP/TCP 栈）。但它尚未进入 Guest，因此过滤仍然可以省下 Guest RX buffer 的消耗、数据复制、完成通知以及 Guest 网络栈的处理。

| 控制命令 | 含义 |
|---|---|
| `PROMISC` | 接收所有实际到达设备的帧 |
| `ALLMULTI` | 接收所有组播帧 |
| `MAC_TABLE_SET` | 配置额外的单播和组播地址过滤表 |

本章 `rx_accept()` 的判断顺序：

1. promisc 开启：全收。
2. 组播类别：广播总收；allmulti、组播表溢出、地址在组播表里时接收。
3. 单播类别：是自己的 MAC、单播表溢出、地址在单播表里时接收。



### 2. 过滤表满了怎么办？

假设 Guest 要接收 100 个组播地址，而设备只能精确记录 64 个。只保留前 64 个会导致其他 36 个地址的有效报文被错误过滤。另一种做法是放弃该类的精确过滤，让所有组播报文到达 Guest，再由 Guest 软件过滤。

mini-vmm 选择后者。此处的过滤是优化，规范允许接收超出过滤表要求的报文，而不能仅因为表容量不足就遗漏本来应接收的地址。这里的宽松过滤并不等同于绕过其他安全策略。

复位后，本章默认开启 promisc。未协商 `CTRL_RX` 的 Driver 没有相应命令来配置接收过滤，默认做精确过滤反而可能让它丢失所需帧。正常 Linux Driver 可以在网卡运行期间设置需要的接收模式。

**优化允许退化，但不能因此破坏基础功能的语义。**



### 3. 先验证，后提交：错误路径也必须保持状态一致

`MAC_TABLE_SET` 一次提交两张表，先单播再组播，每张表的格式都是「le32 数量 + 若干 6 字节地址」。

假如解析单播表成功后就立即更新设备状态，而第二张组播表格式错误，Device 返回 ERR 时就留下了半新半旧的配置。调用者不知道失败是否真的没有改变设备，错误恢复会变得困难。

![直接修改与候选状态整体提交的区别](./assets/images/commit.svg)

本章先将两张表解析到临时对象，完整验证长度和格式后再整体替换实际状态。这可以理解为一种简化的事务设计。它与 DRM atomic modesetting 先构造 `atomic_state`、整体检查再提交的思想相近，但不等于所有 DRM 硬件操作都能回滚，也不意味着一次 C 结构体赋值具有并发原子性。存在并发读取者时，仍需适当的同步机制。

把这个问题推广到任意循环：若一个 `for` 循环逐个 enable queue，第 N 次失败，前 N−1 次已经成功，当前失败的操作也可能留下副作用。返回错误后，系统是否仍处于合法状态？下一次重试、reset、remove 或 cleanup 会怎样？

部分成功并不天然是 bug。例如批量发送允许只完成一部分，但需要有准确的完成数量及责任约定。对于一组必须共同生效的配置，则更适合先验证再提交，或提供明确的回滚与恢复语义。



### 4. 修改 MAC 地址与配置空间的读取一致性

`MAC_ADDR_SET` 修改设备 MAC。按本章所用接口，Device 更新配置空间中的 MAC，并在归还命令前完成要求的状态变化；整机复位后恢复命令行中的 `mac=`。配置变化还涉及 `config_generation`。

假设 Driver 分几次读取一个 MAC 地址，Device 恰好在中间修改它，Driver 就可能读到旧地址的一部分和新地址的一部分。这种 torn read 不代表任何真实存在过的完整状态。

![旧配置、新配置与撕裂读取](./assets/images/generation.svg)

Virtio 为配置空间提供 generation 机制。Device 必须在可能让不同访问看到不一致版本时改变 generation；Driver 可以用如下模式获取一致的配置：

```c
do {
    before = read_config_generation();
    read_device_config(&config);
    after = read_config_generation();
} while (before != after);
```

其思想与 seqcount 的乐观读取类似，但 virtio generation 不是通用 seqlock。不能认为随意地写完共享字段再加一，就足以保证并发读取的一致性；Device 必须遵守传输层的 generation 语义。持续变化还可能导致读取者反复重试。

为什么不干脆把读取也变成一次 request？完全可以。例如定义 GET_MAC，让 Device 在内部取得一致快照，再写入 response buffer。这样不需要 Driver 自己进行 generation 重读，但一致性的责任仍由 Device 承担。

现有 virtio 不能简单地把所有配置都移到普通 virtqueue：初始化阶段 Driver 可能需要读取 MTU、最大队列对数量等信息，而 Device 在 `DRIVER_OK` 前不能消费普通队列中的 buffer。如果队列初始化依赖配置，配置查询又依赖队列已经工作，就会产生循环依赖。

从零设计接口时，可以只保留设备发现、feature 协商、管理队列初始化和复位所需的 bootstrap registers，之后通过管理队列执行 GET/SET/QUERY。Virtio 1.3 附录 B.2 也说明配置空间适合初始化相关信息，大多数配置更新更适合使用 virtqueue。现有规范还定义了一些控制命令的 GET 操作，例如按队列查询通知合并参数。并非所有命令都只能写不能读。



### 5. Feature 依赖与控制面的边界

设备能力之间可能存在依赖关系，例如 `GUEST_TSO4` 依赖 `GUEST_CSUM`，`CTRL_RX` 依赖 `CTRL_VQ`。本章在 `FEATURES_OK` 阶段检查支持的依赖组合，违反约束的不接受。

到这里，virtio-net 的功能机制已经完整串起来：TAP 负责网络边界，virtqueue 负责 buffer 交接，virtio 网络头负责表达数据格式及 offload 语义，接收路径解决空间与进展问题，控制队列负责改变设备运行状态。



## 九、本章值得保留的系统设计问题

| 看到的现象 | 应当追问的问题 |
|---|---|
| 队列中空间不足 | 是暂时不足，还是在任何可达状态下都不足？ |
| 允许后来的请求绕行 | 是否会造成饥饿、乱序或破坏其他约束？ |
| 关闭通知后重新打开 | 有没有复查条件，内存排序与真正等待之间的竞态是否被覆盖？ |
| 设置事件阈值 | 阈值是否可达，生产者能否在等待者不进展时继续生产？ |
| 运行时改变配置 | 旧配置下的在途数据和资源怎么办，由哪一层负责？ |
| 优化资源耗尽 | 能否安全退化，还是会破坏功能语义？ |
| 循环或复合操作中途失败 | 已成功的部分与失败操作留下的状态是否有效、可恢复？ |
| 并发读取多个字段 | 是否可能读到一个从未存在过的组合状态？ |




## 十、快了多少，为什么？

```sh
tools/build_arch_image.sh          # 第一次需要，联网
tests/net_iperf.py | column -t -s $'\t'
```

`tests/net_iperf.py` 不需要 root：它用 `unshare -rn` 进入新的 user 和 net namespace，在里面建 TAP、起 iperf3 服务端，给每种网卡各启动一次相同的 Arch Guest，跑同样的四种负载：TCP 两个方向、64 字节 UDP 两个方向。每段负载前后各从 monitor 读一次 exit 统计，相减后除以单位：TCP 按 MiB，UDP 按接收端收到的报文数。TCP 不按帧数归一，因为 e1000 和 virtio-net 的「一帧」不是同一个东西：一边是切好的 1500 字节，一边是 64 KiB 的 GSO 帧，payload 字节数才是两边相同的。

在你自己的机器上应该看到这几条规律：

1. **TCP 两个方向**：e1000 每 MiB 要几十次设备 exit，virtio-net 发送方向不到一次。吞吐差距是倍数级的。省下的不只是 exit：VMM 里的分段和逐帧校验和都没了，数据从 Guest 内存到 TAP 只经过一次 `writev`。
2. **virtio-net 的 TCP 接收方向 exit 不为 0**：这些是环满暂停之后驱动补充 buffer 时的 kick。VMM 退出时打印的 `netdev n0: rx ... pauses` 能对上，说明流控在工作。暂停是接收方向在 Guest 来不及处理时的正常状态，不是错误。
3. **小包 UDP 发送**：e1000 每个报文要一两次设备 exit，写 TDT 和中断处理里的寄存器访问省不掉；virtio-net 接近 0。越忙越不用敲门：驱动发得足够快时，设备一直在循环里，发送通知始终关着。
4. **小包 UDP 接收**：两种网卡的吞吐接近，因为瓶颈在 Host 一侧单线程生成小包的速度上。这时看 `lost%` 更有意思：UDP 没有流控，接收跟不上的那一侧丢包。

要记住比较的是网卡模型。TAP、Host 内核网络栈、iperf3 两边都一样，换成真实的物理网卡或者跨机器的链路，瓶颈可能就不在这里了。



## 十一、怎么证明它是对的？

- **单元测试 `virtio_net_test`**：链接真实的 `net.c`、`virtio.c`、`virtqueue.c`，把 transport、TAP 后端换成桩，用例扮演驱动。接收方向检查帧跨多个 buffer、`num_buffers` 跨段、环不够时 buffer 一个不少地退回；发送方向检查不合格的网络头被丢掉、合格的头原样到达后端；控制队列检查每条命令切成各种样子结果都一样，错误命令回 ERR 且不改变任何状态。
- **mutant**：31 个源码 mutant 和 2 个 e2e mutant 全部变红（`tests/mutate.py virtio-net`）。其中三个起初逃掉：去掉环满时打开通知后的复查、校验和算出 0 时不改写成 0xFFFF、格式错的 MAC 表留下半张，每一个都对应一个补上的用例。e2e 的两个 mutant 打在后端上：不设 `TUNSETOFFLOAD`、不设 `TUNSETVNETHDRSZ`。单元测试的后端是桩，看不出它们；只有真实的 TAP 加真实的 Guest 才行。
- **e2e `virtio-net`**：没改过的 Linux 驱动，在 `unshare -rn` 的 namespace 里跑，不碰 Host 的网络配置。协商出的 feature 逐位比对；TCP 两个方向传文件，比较哈希，确认 GSO 帧确实走过网络头，两端的校验和错误计数为 0；不是自己的单播被设备丢掉，promisc 之后收到；运行中改 MAC；环满暂停再恢复；Guest 关掉 `rx-gro-hw` 之后 TAP 不再交来 GSO 帧；整机复位之后 MAC 恢复。
- **两种中断控制器**：`IRQCHIP=split make test virtio-net` 让同样的用例跑在用户态 IOAPIC 上。

BusyBox 没有 `ethtool`，而 `rx-gro-hw` 这样的 feature 没有旧式的单项 ioctl，所以写了 `tools/guest/ethfeat.c`。它用 `ETHTOOL_GSTRINGS` 按名字找到 feature 的位，再用 `ETHTOOL_SFEATURES` 设置。有个坑：`SFEATURES` 的块数必须恰好等于内核的 `ETHTOOL_DEV_FEATURE_WORDS`，多了少了都是 `EINVAL`，而这个数随内核版本变化。所以先发一次 `ETHTOOL_GFEATURES`，内核会把它的块数写回来。



## 十二、自己动手

在 Host 上进入一个新的 namespace，建 TAP：

```sh
unshare -rn bash                      # 新的 user + net namespace，退出即消失
ip link set lo up
ip tuntap add dev tap0 mode tap && ip link set tap0 up
ip addr add 10.0.2.1/24 dev tap0
build/vmm --mode linux --smp 2 --mem 512M \
    --netdev tap,id=n0,ifname=tap0 --device virtio-net-pci,netdev=n0 -v \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux 2>vmm.log
```

在 Guest 里：

```sh
cat /sys/bus/virtio/devices/virtio*/features  # 协商结果，每个字符一位
grep virtio /proc/interrupts                  # 收发队列和配置变更各一个向量
ip link set eth0 up && ip addr add 10.0.2.15/24 dev eth0
ping -c 3 10.0.2.1
ethfeat eth0 rx-gro-hw off                    # 发 GUEST_OFFLOADS_SET
ip link set eth0 address 52:54:00:aa:bb:cc    # 发 MAC_ADDR_SET
```

`-v` 打开了调试日志，在 Host 上看 `vmm.log` 里 `guest offloads`、`mac` 两行，就是设备收到的那两条控制命令。

再做几个对照：

1. 把 `--device` 换成 `e1000,netdev=n0`，在 Guest 里 `cat /proc/interrupts`，再用 `tests/net_iperf.py --loads tcp-tx` 比较两种网卡发送同样多数据的 exit。
2. 在 Guest 里 `ip link set eth0 down`，从 Host 的 namespace 里往 10.0.2.15 发一阵 UDP，再 `up`，看 VMM 退出时打印的 `pauses`。
3. 把 `vq_kick_enable()` 里的 `avail_event` 改回 `last_avail`，编译到另一个目录，用 `tests/net_iperf.py --vmm 那个目录/vmm --devices virtio-net-pci --loads tcp-rx` 跑，看接收方向停住。



## 参考资料

规范：OASIS [Virtual I/O Device (VIRTIO) Version 1.3](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)，Network Device 一章（5.1.3.1 feature 依赖、5.1.6.2 发送、5.1.6.3 接收 buffer、5.1.6.4 接收的网络头、5.1.6.5 控制队列），以及 Split Virtqueues 里的 Used Buffer / Available Buffer Notification Suppression 两节。

mini-vmm 源码：

| 路径 | 重点 |
|---|---|
| `include/virtio/net.h` | 设计取舍、各个上限 |
| `src/virtio/net.c` | `tx_one`、`rx_put`、`rx_fix_header`、`virtio_net_receive`、`ctrl_mac` |
| `src/virtio/virtqueue.c` | `vq_kick_enable`、`vq_rewind` |
| `include/net/netdev.h`、`src/net/netdev.c`、`src/net/tap.c` | 前后端接口、暂停与恢复、`TUNSETOFFLOAD` |
| `tests/unit/virtio_net_test.c`、`tests/e2e/virtio-net.py`、`tests/net_iperf.py` | 判据与测量 |

Linux 源码：

| 路径 | 重点 |
|---|---|
| `drivers/net/virtio_net.c` | `receive_mergeable`、`try_fill_recv`、`virtnet_set_guest_offloads`、`virtnet_set_rx_mode` |
| `drivers/net/tun.c` | `set_offload`、`tun_put_user`、`tun_get_user` |
| `drivers/virtio/virtio_ring.c` | `virtqueue_kick_prepare_split` 里的 `vring_need_event` |
| `include/uapi/linux/virtio_net.h` | 网络头、配置空间、控制命令、feature 位 |

补充参考：

- [Linux TUN/TAP 文档](https://docs.kernel.org/networking/tuntap.html)
- [Linux Bridge 端口混杂模式管理](https://github.com/torvalds/linux/blob/master/net/bridge/br_if.c)
- [Linux segmentation offloads](https://docs.kernel.org/networking/segmentation-offloads.html)
- [Linux sequence counters and sequential locks](https://docs.kernel.org/locking/seqlock.html)
- [DRM/KMS atomic modesetting](https://docs.kernel.org/gpu/drm-kms.html)
