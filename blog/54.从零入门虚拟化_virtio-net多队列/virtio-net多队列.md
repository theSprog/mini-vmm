# 从零入门虚拟化：virtio-net 多队列

## 一、一块网卡为什么需要不止一对队列？

### 1. 单队列的瓶颈不在设备一侧

一块只有一对收发队列的 virtio-net 网卡，Guest 里所有 CPU 发包都要往同一个发送队列里放，所有收到的包也都从同一个接收队列里取。

发送一侧，几个 CPU 同时发包时要抢同一把队列锁，抢不到的就在锁上等。接收一侧，接收队列只有一个中断，中断只会落到一个 CPU 上，这个 CPU 要替所有连接做协议栈的接收处理，其余 CPU 空闲也帮不上忙。

真实的多核网卡（ixgbe、mlx5 等）用多个队列解决这个问题：每个 CPU 有自己的一对收发队列和自己的中断，发包不抢锁，收包分散到各个 CPU 上。virtio-net 的多队列（feature `VIRTIO_NET_F_MQ`）把同一套做法搬到虚拟网卡上。

### 2. 网卡的多队列比块设备多一条规则

块设备也有多队列，例如 virtio-blk 的 `VIRTIO_BLK_F_MQ`。但块设备是请求-响应式的：请求从哪个队列来，完成就放回哪个队列，设备不需要做任何选择。

网卡的接收不是这样。从外面来的包不是对哪个请求的响应，设备收到一个包时必须自己决定把它放进哪个接收队列。选得随意，多队列的好处就会被抵消：

- 一条 TCP 连接的包被散到不同队列上，就会在不同 CPU 上被处理，接收端可能看到乱序，TCP 会误以为丢包；
- 一条连接由 CPU 2 上的进程发出，回包却在 CPU 0 上收，协议栈状态和应用数据就要在两个 CPU 的 cache 之间来回搬。

所以网卡多队列的核心规则是：**同一条流的收和发，落在同号的一对队列上**。发送队列 k 发出过某条流的包，这条流的回包就进接收队列 k。Guest 驱动再让 CPU k 只用第 k 对，一条连接就从头到尾都在同一个 CPU 上处理。

### 3. 本章的边界

本章讲的是 virtio 规范里最基本的多队列：设备按流自动选接收队列（规范叫 automatic receive steering）。规范里还有让驱动显式配置分流规则的 RSS（`VIRTIO_NET_F_RSS`）和把哈希值报给驱动的 hash report（`VIRTIO_NET_F_HASH_REPORT`），它们是在多队列之上加的另一种分流方式，不在本章范围里。

另外，本章在 VMM 里用一个 I/O 线程处理所有队列，多队列在 VMM 这一侧带不来并行处理。它带来的是 Guest 一侧的变化：每对队列各有中断，按流分到不同 CPU。VMM 侧的并行要靠把队列交给多个处理者（多个 I/O 线程，或者 vhost-net 的内核线程），那是另一个话题。

## 二、virtio 规范怎么组织网卡的队列？

### 1. 队列编号

virtio-net 的队列按“接收、发送、接收、发送……、控制”的顺序编号。设备在配置空间的 `max_virtqueue_pairs` 字段里报告它最多支持几对（规范范围是 1 到 0x8000），记为 N：

| 队列 | 没协商 MQ | 协商了 MQ |
|---|---|---|
| 第 1 对的接收队列 receiveq1 | 0 | 0 |
| 第 1 对的发送队列 transmitq1 | 1 | 1 |
| 第 k 对的接收队列 | 不存在 | 2(k-1) |
| 第 k 对的发送队列 | 不存在 | 2(k-1)+1 |
| 控制队列 controlq | 2 | 2N |

控制队列的位置随协商结果变化，这是 VMM 最容易写错的地方：设备在协商之前就要报出总队列数（多队列设备报 2N+1），但驱动没协商 MQ 时只会用 0、1、2，第 2 号队列此时是控制队列，而不是第 2 对的接收队列。

### 2. feature 和配置空间

| 项目 | 含义 |
|---|---|
| `VIRTIO_NET_F_MQ`（bit 22） | 设备支持多对收发队列，自动按流分流 |
| `max_virtqueue_pairs`（配置空间，le16） | 最多几对；只有提供 MQ（或 RSS）时这个字段才存在 |
| 依赖 | MQ 要求同时协商 `VIRTIO_NET_F_CTRL_VQ`：改对数的命令走控制队列 |

配置空间的字段是按 feature 一段段往后加的：`mac`、`status` 之后是 `max_virtqueue_pairs`，再往后是 `mtu` 等依赖其他 feature 的字段。设备不提供 MQ 时，配置空间可以到 `status` 为止，驱动看到的就是一块单队列网卡。

### 3. 改对数的命令：VQ_PAIRS_SET

协商了 MQ 并不意味着所有队列马上都在用。规范规定复位之后只用第一对，驱动通过控制队列发命令决定用几对：

| 字段 | 值 |
|---|---|
| class | `VIRTIO_NET_CTRL_MQ`（4） |
| command | `VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET`（0） |
| 数据 | `virtqueue_pairs`，le16，范围 `VIRTIO_NET_CTRL_MQ_VQ_PAIRS_MIN`（1）到 `max_virtqueue_pairs` |
| 结果 | 设备写回 1 字节 ack：`VIRTIO_NET_OK` 或 `VIRTIO_NET_ERR` |

围绕这条命令，规范对两边各有约束：

- 设备在把这条命令放回 used ring 之后，不能再往编号大于 `virtqueue_pairs` 的接收队列放包；
- 驱动在把这条命令放进 avail ring 之后，不再往编号大于 `virtqueue_pairs` 的发送队列放包；
- 在命令之前驱动已经放进那些发送队列的包，设备仍然要处理，规范没有允许设备丢弃它们。

接收队列的规则约束的是“放回命令”这个时间点，而不是“收到命令”。设备在放回命令之前就要让后端停止往多出来的队列送包，否则命令一放回就违反规范。

### 4. 谁来保证“同一条流收发同号”

规范对按流分流用的是 SHOULD：设备在 transmitqX 上发出某条流的包之后，这条流收到的包应当进 receiveqX。规范没有规定怎么识别“流”，也没有规定从没发过包的流该进哪个队列。

这件事由设备（对 VMM 来说就是它背后的网络后端）负责，驱动只负责让 CPU 和队列对上号。Linux 的 `drivers/net/virtio_net.c` 是这样做的：

- `virtnet_probe` 读出 `max_virtqueue_pairs`，把在用的对数设成它和在线 CPU 数中较小的那个，通过 `virtnet_set_queues` 发 `VQ_PAIRS_SET`；
- `virtnet_set_affinity` 把第 k 对的中断亲和设到 CPU k，并用 XPS（`__netif_set_xps_queue`）让 CPU k 上发的包走发送队列 k；
- 用户用 `ethtool -L eth0 combined M` 改对数时走 `virtnet_set_channels`，最终也是一条 `VQ_PAIRS_SET`。ethtool 里一对收发队列叫一个 combined channel。

于是一个绑在 CPU k 上的进程，发包走发送队列 k；只要设备把这条流的回包放进接收队列 k，中断就落在 CPU k 上，整条连接都留在 CPU k。

## 三、VMM 背后谁来挑接收队列？

### 1. 多队列 TAP

VMM 的网络后端是 TAP：打开 `/dev/net/tun`，用 `TUNSETIFF` 绑定接口，之后每个 fd 上的 `read` 取出 Host 要发给 Guest 的帧，`write` 写入 Guest 发出的帧。

普通的 TAP 只有一个 fd。建接口时带上 `IFF_MULTI_QUEUE`，同一个接口就可以被打开多次，每次 `TUNSETIFF` 得到一个 fd，每个 fd 是一个队列：

| 项目 | 说明 |
|---|---|
| 建立 | 每个队列一个 fd，各做一次 `TUNSETIFF`，flags 都带 `IFF_MULTI_QUEUE` |
| 属性一致 | 多队列属性在接口建立时定下；打开时 flags 和接口不一致，`tun_set_iff` 返回 `EINVAL`。预先建好的接口要用 `ip tuntap add dev tap0 mode tap multi_queue` |
| 接口级设置 | 网络头长度（`TUNSETVNETHDRSZ`）和 offload（`TUNSETOFFLOAD`）记在接口上，任何一个 fd 设置都对所有队列生效 |
| 观察 | `ip -d link show tap0` 打印 `multi_queue numqueues N numdisabled M`：挂着的队列数和摘下的队列数 |

### 2. tun 的流表

Host 网络栈往 TAP 发一个包时，tun 驱动用 `tun_automq_select_queue`（没有装 eBPF 分流程序时）决定它进哪个队列：

1. 对包计算对称哈希 `__skb_get_hash_symmetric`。对称的意思是一条连接两个方向的包哈希相同，交换源和目的地址、端口不改变结果。
2. 用哈希查流表 `tun->flows`。查到了，就用表项里记的队列号。
3. 查不到，用 `reciprocal_scale(hash, numqueues)` 把哈希均匀映射到挂着的队列上。

流表是 VMM 往 TAP 写包时建立的：`tun_get_user` 对写入的帧计算同一个对称哈希，`tun_flow_update` 记下“这条流来自哪个队列”。表项一段时间不再更新就过期（`TUN_FLOW_EXPIRE`）。

所以只要 VMM 把 Guest 发送队列 k 的帧写进 TAP 的第 k 个 fd，这条流的回包就会从第 k 个 fd 读出来；VMM 再把第 k 个 fd 读出的帧放进接收队列 k，规范要求的“同一条流收发同号”就由 Host 内核保证了，VMM 自己不需要解析任何协议头。没有发过包的流（例如 Host 主动连 Guest 的第一个包）按哈希散到各个队列，同样是同一条流总进同一个队列。

### 3. 摘下和挂上队列

Guest 只用 M 对时，TAP 也应该只往前 M 个 fd 送包。tun 提供 `TUNSETQUEUE`：

| flags | 作用 |
|---|---|
| `IFF_DETACH_QUEUE` | 把这个 fd 从接口的队列数组里摘下，`numqueues` 减一，`numdisabled` 加一 |
| `IFF_ATTACH_QUEUE` | 把摘下的 fd 挂回去，排在队列数组的末尾 |

摘下的 fd 处于一种特别的状态，下面这些都可以在 `drivers/net/tun.c` 里核对：

- fd 仍然连着接口（`tfile->tun` 只在关闭时清掉），`poll` 不会报错；
- `__tun_detach` 把这个队列里已经排着的包清空（`tun_queue_purge`），之后也不会再有包分到它上面，所以它不会再变成可读；
- `write` 照常工作，写进去的帧照常进入 Host 网络栈，只是不更新流表；
- 接口级的 ioctl（例如 `TUNSETOFFLOAD`）照常工作。

这些性质决定了 VMM 摘下一个队列时不需要从事件循环里把 fd 拿掉，也不需要和 I/O 线程同步。

## 四、mini-vmm 的实现

![Guest 的收发队列对、VMM 和多队列 TAP 的对应关系](./assets/images/pairs.svg)

### 1. 命令行

```text
--netdev tap,id=n0,ifname=tap0,queues=4
--device virtio-net-pci,netdev=n0
```

`queues=` 是 TAP 后端的属性，范围 1 到 `NETDEV_MAX_QUEUES`。virtio-net 前端把它当作 `max_virtqueue_pairs`。e1000 只有一对队列，绑定到 `queues` 大于 1 的 netdev 时拒绝启动。

### 2. 后端：每个队列一份状态

`struct netdev` 末尾是一个柔性数组 `q[]`，每个元素是一个 `struct netdev_queue`：

| 字段 | 作用 |
|---|---|
| `fd` | 这个队列的 TAP fd |
| `wake_fd` | eventfd，前端补充了接收缓冲之后用它唤醒 I/O 线程继续读这个队列 |
| `rx_blocked`、`pending_len` | 接收流控：前端这个队列满了就停读，留住读出来的那一帧 |
| `rx_frames`、`tx_frames` | 这个队列收发的帧数，退出时打印，用来观察分流结果 |

前端和后端之间的接口都带上了队列号：后端调用前端的 `receive(opaque, qi, frame, len)` 和 `rx_batch_end(opaque, qi)`，前端调用 `netdev_send(nd, qi, iov, cnt)` 和 `netdev_rx_resume(nd, qi)`。各队列的流控互不影响：接收队列 2 满了只停读 TAP 的第 2 个 fd。

`tap_open` 在 `queues` 大于 1 时带 `IFF_MULTI_QUEUE` 打开 N 次。打开顺序决定了 tun 内部的队列下标：第 k 次打开的 fd 下标是 k。

### 3. 后端：用前 n 个队列

`netdev_set_queues(nd, n)` 让前 n 个 fd 挂在接口上，其余摘下：

```c
/* 挂上从低往高、摘下从高往低，任何时刻挂着的都是前 nr_attached 个 */
while (nd->nr_attached < n) {
    if (tap_set_queue(nd->id, nd->ifname, nd->q[nd->nr_attached].fd, true) != VMM_OK)
        return VMM_ERR_SYS;
    nd->nr_attached++;
}
while (nd->nr_attached > n) {
    if (tap_set_queue(nd->id, nd->ifname, nd->q[nd->nr_attached - 1].fd, false) != VMM_OK)
        return VMM_ERR_SYS;
    nd->nr_attached--;
}
```

它可以在任何线程上调用（实际调用者是处理控制队列的线程），理由在 tun 对摘下的 fd 的处理：内核清空它的队列、不再往它分包，它留在事件循环里也不会再报可读，所以不需要 I/O 线程配合，发到它上面的帧也照常进入 Host 网络栈。

在 `netdev_open` 之前调用时它只记下 n，打开时生效。virtio-net 在 attach 时调用 `netdev_set_queues(net, 1)`：设备刚上电相当于刚复位，只用第一对，TAP 一打开就只挂第一个队列。

### 4. 前端：队列的角色

`net_attach` 根据 netdev 的队列数定下设备的形状：

| 项目 | `queues=1` | `queues=N`（N > 1） |
|---|---|---|
| 提供的 feature | 不含 MQ | 含 MQ |
| 配置空间长度 | 到 `status` 为止 | 到 `max_virtqueue_pairs` 为止（`VIRTIO_NET_CONFIG_LEN_MQ`） |
| transport 报的队列数 | 3 | 2N+1 |

`queues=1` 时 Guest 看到的设备和单队列网卡逐位相同，这一点由 e2e 测试对比协商出的 feature 来保证。

协商完成后，`ctrl_index` 按协商结果给出控制队列的位置：

```c
static unsigned ctrl_index(const struct virtio_net *n)
{
    return n->mq ? 2 * n->max_pairs : VIRTIO_NET_CTRLQ;
}
```

`net_handle_queue` 收到通知时，队列号等于它就是控制队列；大于它说明驱动在没协商 MQ 的情况下启用了不存在的队列，记一条 Guest 错误。其余的队列号，偶数是第 qi/2 对的接收队列，奇数是第 qi/2 对的发送队列。

### 5. 前端：数据通路

发送：发送队列 2k+1 取出的帧通过 `netdev_send(net, k, ...)` 写进 TAP 的第 k 个 fd。发送不检查当前用几对：命令之前驱动放进去的帧仍要发出去，之后驱动不会再往那里放。

接收：TAP 第 qi 个 fd 读出的帧放进接收队列 2qi。`virtio_net_receive` 开头先检查 qi 是否在当前在用的对数之内：

```c
/* 不在用的那几对：TAP 队列摘下之前读出来的帧，见 virtio/net.h */
if (qi >= n->pairs) {
    vmm_dbg("%s: dropped a frame from TAP queue %u, %u queue pairs in use",
            n->vd.name, qi, n->pairs);
    goto out;
}
```

TAP 队列摘下时内核会清空它，但 I/O 线程可能已经读出了一帧、正拿着它等接收缓冲（`pending_len`）。这一帧不能再放进那个接收队列，规范禁止，只能丢掉。网络协议本来就要容忍丢包，这和物理网卡在改通道数时丢掉队列里的包是一样的。

### 6. 前端：VQ_PAIRS_SET 和复位

```c
if (v < VIRTIO_NET_CTRL_MQ_VQ_PAIRS_MIN || v > n->max_pairs)
    return ctrl_err(n, "VQ_PAIRS_SET %u outside 1..%u", v, n->max_pairs);
if (netdev_set_queues(n->net, v) != VMM_OK) {
    netdev_set_queues(n->net, n->pairs);
    return VIRTIO_NET_ERR;
}
n->pairs = v;
return VIRTIO_NET_OK;
```

顺序是先让 TAP 跟上，再改 `pairs`，最后（由调用者）把命令放回 used ring：

- 放回命令之前 TAP 已经摘下多余的队列，之后不会再有新帧从那里读出来；已经读出的那一帧被 `qi >= n->pairs` 挡住。这满足“放回命令之后不往多余的接收队列放包”。
- TAP 挂摘失败时，回退到原来的对数，命令返回 `VIRTIO_NET_ERR`。Guest 驱动看到错误会保留原来的对数，两边仍然一致。

类别检查里还有一条：`VIRTIO_NET_CTRL_MQ` 类的命令只在协商了 MQ 时接受。feature 协商阶段也检查依赖：驱动接受 MQ 却不接受 `CTRL_VQ`，`FEATURES_OK` 不会被设置。

复位（`net_reset`）把 `mq` 清掉、`pairs` 设回 1，并调用 `netdev_set_queues(n->net, 1)`。Guest 解绑驱动时会复位设备，这时在 Host 上能看到 TAP 只剩一个队列挂着；重新绑定后驱动再发 `VQ_PAIRS_SET`，队列又全部挂上。

### 7. 执行流：一次绑定 CPU 的下载

以 Guest 里 `taskset -c 2 wget http://10.0.2.1:8080/blob` 为例：

1. wget 在 CPU 2 上发出 SYN。XPS 让它进发送队列 5（第 3 对）。
2. VMM 处理队列 5，调用 `netdev_send(net, 2, ...)`，帧写进 TAP 的第 2 个 fd。`tun_get_user` 计算这条连接的对称哈希，流表记下“队列 2”。
3. Host 回 SYN-ACK 和后面的数据。`tun_automq_select_queue` 查到流表项，包进 TAP 的第 2 个 fd。
4. I/O 线程从第 2 个 fd 读出帧，调用 `receive(n, 2, ...)`，帧放进接收队列 4，通知第 3 对的接收中断。
5. 这个中断的亲和是 CPU 2，接收处理在 CPU 2 上完成。

## 五、最反直觉的地方

### 1. 摘队列的顺序会改变 tun 内部的下标

`__tun_detach` 摘下下标为 i 的队列时，不是留下一个空洞，而是把数组最后一个队列移到下标 i 上，并修改它的 `queue_index`：

| 动作（4 个队列都挂着） | 摘之后下标 0..2 上的 fd |
|---|---|
| 摘 fd3 | fd0、fd1、fd2 |
| 先摘 fd1 | fd0、**fd3**、fd2 |

接着 `tun_flow_delete_by_queue` 删除指向旧的末尾下标的流表项。如果从中间摘，原本记着“下标 1”（fd1 的流）的表项现在指向 fd3，而原来 fd3 的流表项被删掉了，流和队列的对应关系就乱了。再挂回 fd1 时它排在末尾，下标变成 3，VMM 的“第 k 个 fd 对应第 k 对”就不再成立。

`netdev_set_queues` 因此只从高往低摘、从低往高挂：每次动的都是数组末尾，交换退化成和自己交换，第 k 个 fd 的下标始终是 k。这个顺序还保证了中途失败时挂着的仍然是前 `nr_attached` 个，状态可以用一个整数描述。

### 2. 协商之前就要报出 2N+1 个队列

transport 在驱动读 feature 之前就要报出队列数，而控制队列在哪取决于驱动最后接不接受 MQ。所以设备永远报 2N+1，控制队列的位置却要等协商完才知道。实现上，`ctrl_index` 必须在每次通知时根据 `n->mq` 计算，不能在 attach 时算一次存下来。

### 3. 多队列不等于 VMM 并行

设备没有写 `iothreads=` 时，所有队列都在同一个 I/O 线程上依次处理。即使 Guest 有 4 对队列，VMM 一次也只处理一个队列。多队列在这里的收益完全在 Guest 一侧：发包不抢同一把锁，收包中断分散在各个 CPU。要让 VMM 一侧也并行，需要让不同的线程各自处理不同的队列。

### 4. 单队列 TAP 和多队列 TAP 互不兼容

TAP 的多队列属性在建接口时定下。用 `queues=1` 打开一个预先用 `multi_queue` 建好的接口，或者反过来，`TUNSETIFF` 都返回 `EINVAL`，错误码和“接口不是 TAP”时一样。`tap_open` 的错误提示里写明了这两种可能，以及怎么用 `ip tuntap add ... multi_queue` 建接口。

## 六、为什么现有验证足够

### 1. 单元测试：设备语义

`tests/unit/virtio_net_test.c` 用桩替换 netdev，记录每次 `netdev_send`、`netdev_rx_resume` 和 `netdev_set_queues` 的队列号，直接操作 virtqueue 验证：

- `queues=1` 不提供 MQ、配置空间不含 `max_virtqueue_pairs`、报 3 个队列；`queues=N` 提供 MQ、报 2N+1 个队列，`max_virtqueue_pairs` 为 N；
- 没协商 MQ 时控制队列在 2，协商了在 2N；MQ 不带 CTRL_VQ 时 `FEATURES_OK` 失败；
- `VQ_PAIRS_SET` 的 0、超过 N、长度不是 2 字节都返回 ERR；合法值先调用 `netdev_set_queues`，后端失败时回滚到原来的对数并返回 ERR；
- 第 k 对发送队列的帧以队列号 k 交给后端；队列 k 收到的帧进接收队列 2k；当前对数之外的队列来的帧被丢弃；
- 复位后只用一对，后端被要求只挂一个队列。

### 2. 单元测试：真实的多队列 TAP

`tests/unit/netdev_test.c` 在 user + net namespace 里建一个真实的多队列 TAP，验证 VMM 依赖的那些内核行为：

- 只挂第一个队列时，从 Host 发 64 条不同的 UDP 流，没有一条进摘下的队列；
- 两个队列都挂上后，64 条流两个队列都收到；
- 8 条流交替从队列 0 和队列 1 发出，每条流的回包都进它发出时的那个队列；
- 摘下队列 1 后，原来走队列 1 的流的回包进队列 0；
- 用单队列方式打开多队列接口得到 `EINVAL` 和对应的提示。

这些判断都是概率性的，但概率可以算出来：tun 对没有流表记录的流按哈希在两个队列之间均匀选择，64 条流全部落在同一个队列的概率是 2 × 2^-64 = 2^-63；8 条流交替发送，若内核不按流表回包而是随机选，全部碰巧对上的概率是 2^-8。实现错了时测试几乎一定失败。

### 3. e2e：真实 Guest 驱动

`tests/e2e/virtio-net-mq.py` 用 `--smp 4` 和 `queues=4` 启动 Linux，用 Guest 里的 `ethchan`（相当于 `ethtool -l/-L`）、`/proc/interrupts` 和 Host 上的 `ip -d link` 观察：

| 用例 | 判据 |
|---|---|
| 协商 | feature 位图含 bit 22；`max=4 combined=4`；4 个接收中断向量；TAP `numqueues 4 numdisabled 0` |
| 绑定 CPU 的下载 | 对每个 k，绑在 CPU k 的下载期间接收队列 k 的中断增量大于其余队列之和 |
| Host 主动发多条流 | 64 条流之后每个接收队列都有中断 |
| `combined 1` | TAP `numqueues 1 numdisabled 3`；下载期间接收队列 1..3 的中断增量正好是 0 |
| `combined 4` | TAP 恢复 4 个队列；绑定 CPU 3 的下载用接收队列 3 |
| 驱动解绑再绑定 | 解绑（设备复位）后 TAP 只挂一个队列；重新绑定后回到 4 对，下载正常 |
| `queues=1` | 协商出的 feature 和单队列网卡完全相同，`max=1` |

每次下载都比较 sha256，保证分流没有弄坏数据。“正好是 0”这一条直接对应规范的 MUST NOT：只用一对时，任何一个包进了别的接收队列都会让它失败。

这些测试在没有多队列实现的代码上运行时，除了“`queues=17` 被拒绝”之外全部失败；`tests/mutants/virtio-net-mq.py` 里的变异（控制队列固定在 2、帧放进不在用的对、`VQ_PAIRS_SET` 失败不回滚、复位后 TAP 队列不跟着摘下等）每一个都被这些测试抓到。

### 4. 自己动手

Host 上预先建一个多队列 TAP（属主是自己，之后运行 VMM 不需要 root）：

```sh
sudo ip tuntap add dev tap0 mode tap multi_queue user "$USER"
sudo ip addr add 10.0.2.1/24 dev tap0
sudo ip link set tap0 up
```

启动：

```sh
./build/vmm --mode linux --smp 4 --mem 512M \
    --netdev tap,id=n0,ifname=tap0,queues=4 \
    --device virtio-net-pci,netdev=n0 \
    --initrd build/initramfs.cpio.gz <vmlinux>
```

然后观察：

- Host：`ip -d link show tap0` 看 `numqueues` 和 `numdisabled`；
- Guest：`ethchan eth0` 看通道数，`ethchan eth0 2` 改成两对，Host 上再看一次 `numdisabled`；
- Guest：`grep virtio0-input /proc/interrupts`，再 `taskset -c 1 wget -O /dev/null http://10.0.2.1:<port>/<file>`，对比前后各接收队列中断数的变化；
- VMM 退出时打印每个 TAP 队列收发的帧数（`netdev n0: queue k rx N frames, tx M frames`）。

## 参考资料

- OASIS VirtIO Specification：5.1.2 Virtqueues，5.1.3 Feature bits（`VIRTIO_NET_F_MQ` 及其依赖），5.1.4 Device configuration layout（`max_virtqueue_pairs`），5.1.6.5.6 Automatic receive steering in multiqueue mode
- `include/uapi/linux/virtio_net.h`：`VIRTIO_NET_F_MQ`、`struct virtio_net_config`、`VIRTIO_NET_CTRL_MQ`、`VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET`、`VIRTIO_NET_CTRL_MQ_VQ_PAIRS_MIN`
- `include/uapi/linux/if_tun.h`：`IFF_MULTI_QUEUE`、`TUNSETQUEUE`、`IFF_ATTACH_QUEUE`、`IFF_DETACH_QUEUE`
- `drivers/net/tun.c`：`tun_set_iff`、`tun_attach`、`__tun_detach`、`tun_flow_update`、`tun_flow_delete_by_queue`、`tun_automq_select_queue`、`tun_get_user`、`TUN_FLOW_EXPIRE`
- `drivers/net/virtio_net.c`：`virtnet_probe`、`virtnet_set_queues`、`virtnet_set_affinity`、`virtnet_set_channels`、`virtnet_get_channels`
- `include/uapi/linux/ethtool.h`：`ETHTOOL_GCHANNELS`、`ETHTOOL_SCHANNELS`
