# 从零入门虚拟化：vhost-net

## 一、为什么要把网络数据面搬进内核？

### 1. 用户态后端里，一个帧要走哪些路

virtio-net 的收发队列是 Guest 内存里的环。Guest 驱动把 buffer 放进环，VMM 从环里取出来，和网络后端 TAP 交换数据。用户态后端里，做这件事的是 VMM 进程的一个 I/O 线程。

以接收一个帧为例：

1. Host 网络栈把帧放进 TAP 的队列，唤醒 I/O 线程。
2. I/O 线程从内核返回用户态，调用 `read`，再进一次内核，把帧复制到 VMM 自己的缓冲。
3. I/O 线程回到用户态，从接收队列取出 Guest 的 buffer，把帧再复制一次，更新 used ring。
4. I/O 线程写一个 eventfd，又进一次内核，由 KVM 给 Guest 注入中断。

数据的来源（TAP）在内核里，通知的去处（KVM）也在内核里，只有“读写环”这一步在用户态。每一批帧都要为这一步在内核和用户态之间来回，每个帧都要做一次系统调用。

### 2. 把读写环的那一步也放进内核

环只是一段内存，处理它的规则写在 virtio 规范里，由谁来执行都可以。vhost-net 就是这个想法：Host 内核里有一个线程，它按 virtio 规范读写 Guest 的环，直接调用 TAP 的收发函数。VMM 只在开始时告诉它环在哪里、Guest 内存在哪里、通知走哪个 eventfd，之后不再参与收发。

| 工作 | 用户态后端 | vhost-net |
|---|---|---|
| 读写收发队列的环 | I/O 线程 | vhost 线程 |
| 和 TAP 交换帧 | 每帧一次 `read` 或 `writev` 系统调用 | 内核函数调用 |
| 接收方向的数据复制 | TAP → VMM 的缓冲 → Guest | TAP → Guest |
| Guest 的通知（kick） | ioeventfd 唤醒 I/O 线程 | ioeventfd 唤醒 vhost 线程 |
| 给 Guest 的中断 | I/O 线程写 irqfd | vhost 线程写 irqfd |
| feature 协商、配置空间、控制队列 | VMM | VMM |

最后一行是边界：vhost-net 接手的只有收发队列。Guest 看到的 PCI 设备、feature、配置空间都由 VMM 提供，所以 Guest 分辨不出背后是哪种后端。

![用户态后端与 vhost-net 的数据通路](./assets/images/datapath.svg)

### 3. 三个容易混淆的名字

| 名字 | 是什么 |
|---|---|
| vhost | 内核里处理 virtqueue 的公共框架（`drivers/vhost/vhost.c`），以及用户态配置它的一组 ioctl |
| vhost-net | 建立在这个框架上的网络后端（`drivers/vhost/net.c`），对应字符设备 `/dev/vhost-net`，数据的另一头是 TAP |
| vhost-user | 用同样的概念，但处理环的是另一个用户态进程，消息走 unix socket 而不是 ioctl |

本章讲的是中间一行。

## 二、VMM 要告诉 vhost-net 什么？

### 1. 一个实例管一对队列

每次 `open("/dev/vhost-net")` 得到一个实例，里面固定有两个队列：0 号（`VHOST_NET_VQ_RX`）是接收，1 号（`VHOST_NET_VQ_TX`）是发送。一个实例的两个队列由同一个线程处理。

virtio-net 的第 k 对队列在设备里的编号是 2k（接收）和 2k+1（发送），所以 N 对队列开 N 个实例，设备里的队列 qi 对应第 qi/2 个实例的第 qi%2 个队列。这样每对队列有自己的线程，各对可以真正并行处理。

### 2. 每个实例要交的东西

| ioctl | 交什么 | 为什么需要 |
|---|---|---|
| `VHOST_SET_OWNER` | 当前进程 | 实例绑定到调用者的地址空间，线程用这个进程的页表访问内存 |
| `VHOST_GET_FEATURES`、`VHOST_SET_FEATURES` | 环相关的 feature | 间接描述符、event idx、可合并接收 buffer 都改变环的读写方式，vhost 要知道 Guest 协商了哪些 |
| `VHOST_SET_MEM_TABLE` | GPA 区间 → HVA 的表 | 描述符里写的 buffer 地址是 GPA，vhost 要翻译成它能访问的地址 |

### 3. 每个队列要交的东西

| ioctl | 交什么 |
|---|---|
| `VHOST_SET_VRING_NUM` | 环的大小 |
| `VHOST_SET_VRING_BASE` | 从 avail ring 的第几项开始取，刚复位的环是 0 |
| `VHOST_SET_VRING_ADDR` | 描述符表、avail ring、used ring 的地址 |
| `VHOST_SET_VRING_KICK` | Guest 通知设备时写的 eventfd |
| `VHOST_SET_VRING_CALL` | vhost 要通知 Guest 时写的 eventfd |
| `VHOST_SET_VRING_ERR` | 环内容非法时写的 eventfd |
| `VHOST_NET_SET_BACKEND` | TAP 队列的 fd |

这里有两种地址，不能混用。环的地址（`VHOST_SET_VRING_ADDR`）是 VMM 进程的虚拟地址，由 VMM 翻译好再交；描述符里的 buffer 地址是 Guest 运行中随时写进去的 GPA，VMM 看不到，只能由 vhost 自己查内存表翻译。

### 4. 后端 fd 就是开关

`VHOST_NET_SET_BACKEND` 以外的 ioctl 都只是登记参数。设上 TAP 的 fd，vhost 才开始碰这个队列；设成 -1，它就停下。

停下的保证很强，核对 `vhost_net_set_backend` 可以看到：ioctl 返回时，正在处理这个队列的工作已经做完，以后不再访问环和 buffer；vhost 已经从 TAP 预取、还没交给 Guest 的帧退回 TAP 的队列（`vhost_net_buf_unproduce`）；下一个要取的 avail 位置留着，再设上后端就从那里接着取。

所以一个队列可以随时停、随时续，不丢位置。

### 5. 通知怎样绕开 VMM

`VHOST_SET_VRING_KICK` 交出去的就是 ioeventfd 用的那个 eventfd。Guest 写通知寄存器时，KVM 在内核里写这个 eventfd，vhost 线程被唤醒，VMM 没有 exit 要处理。

`VHOST_SET_VRING_CALL` 交出去的是 irqfd。vhost 处理完一批 buffer 后写它，KVM 在内核里注入 MSI-X 中断。

两头都接上之后，一个帧从 TAP 到 Guest 中断处理的整条路径都在内核里。

## 三、哪些事还得 VMM 自己做？

### 1. 控制队列

改 MAC、设置接收过滤、改队列对数、开关 offload，这些命令走控制队列。vhost-net 不认识控制队列，它留在 VMM 的 I/O 线程里处理。但命令的效果要落到数据面上，而数据面已经不在 VMM 手里，所以 VMM 要把每条命令翻译成对 vhost 或 TAP 的操作：

| 命令 | 用户态后端怎么做 | 用 vhost-net 时怎么做 |
|---|---|---|
| 接收过滤、改 MAC | 收到帧后逐个比较目的 MAC | 设成 TAP 的过滤器（`TUNSETTXFILTER`） |
| 改队列对数 | 摘挂 TAP 队列，丢掉多出来那几对的帧 | 先停 vhost 的接收，再摘 TAP 队列 |
| 开关接收 offload | 设置 TAP，再逐帧检查 | 停接收，设置 TAP，排空旧帧，恢复接收 |

### 2. 过滤交给 TAP

vhost-net 收到帧就往接收队列放，不看目的 MAC。规范要求设备 SHOULD 丢掉不匹配过滤器的帧，这件事改由更靠前的 TAP 来做：`TUNSETTXFILTER` 给接口装一张地址表，Host 往 TAP 发帧时 `check_filter` 不通过的直接丢掉。

TAP 的过滤器有几条自己的规则，翻译时要照顾到：

- 只有 8 个精确匹配的位置（`FLT_EXACT_COUNT`）。再多的组播地址改用哈希匹配，再多的单播地址会让整个过滤器失效，变成全部放行；
- 广播地址不会自动放行，必须写进表里，否则 ARP 不通；
- 地址个数为 0 表示不过滤。

所以 VMM 把本机 MAC 排第一，然后是单播表、广播、组播表，让最重要的地址占住精确匹配的位置。放不下时过滤器只会变宽，不会漏掉该收的帧。规范允许这样：设备可以用哈希过滤，地址太多时也可以退到 allmulti 或 promiscuous，Guest 协议栈自己会丢掉多余的帧。

## 四、mini-vmm 的实现

### 1. 命令行

```text
--netdev tap,id=n0,ifname=tap0,queues=4,vhost=on
--device virtio-net-pci,netdev=n0
```

`vhost=` 是 TAP 后端的属性，默认 `off`，其余参数不变。两种组合在启动时就拒绝：

| 组合 | 原因 |
|---|---|
| `vhost=on` 配 e1000 | vhost-net 只会读写 virtqueue，e1000 用的是自己的描述符环 |
| `vhost=on` 配 `packed=on` | vhost-net 没有实现 packed virtqueue，它的 feature 表 `vhost_net_bits` 里没有 `VIRTIO_F_RING_PACKED` |

### 2. 模块划分

| 文件 | 职责 |
|---|---|
| `src/vhost/vhost.c` | 所有 vhost 后端共用的部分：占有实例、交内存表，交出和收回一个队列（`struct vhost_vq`），call eventfd 在 irqfd 和中转之间切换（`struct vhost_call`），接收错误通知 |
| `src/vhost/net.c` | vhost-net 特有的部分：给队列设上 TAP，启动和停止的次序，开关接收 |
| `src/virtio/net.c` | 网卡语义：何时启动和停止，控制命令如何翻译 |
| `src/net/netdev.c` | TAP 一侧：`vhost=on` 时不把 TAP 登记到事件循环，提供过滤和排空两个操作 |

核心数据结构是 `struct vhost_net`，`vq[]` 的下标就是 virtio 队列号：

```c
struct vhost_vq {                   /* 各种 vhost 设备共用 */
    struct vhost_call call;         /* 中断怎么送，里面有 virtio 队列号 */
    struct vhost_instance *in;      /* 所在的实例：fd 和它的内存表 */
    unsigned          index;        /* 队列在实例里的编号：0 接收，1 发送 */
    int               err_fd;       /* VRING_ERR eventfd */
    bool              ready;        /* 环的参数已经交给 vhost */
    ...
};

struct vhost_net_vq {
    struct vhost_vq   q;
    struct vhost_net *vn;
    bool              running;      /* 设了后端 */
};
```

每个队列有三种状态：

| 状态 | `ready` | `running` | 含义 |
|---|---|---|---|
| 未启动 | 否 | 否 | 归 VMM，vhost 手上没有它的参数 |
| 暂停 | 是 | 否 | 参数已交，vhost 不碰它 |
| 运行 | 是 | 是 | vhost 正在处理 |

“暂停”这个状态专门给接收队列用：多队列网卡在 Guest 发命令之前只能用第一对，其余几对的接收就停在这里。

### 3. 按队列决定谁来处理

控制队列和收发队列在同一个设备里，却要由不同的一方处理，所以“交给进程外处理”必须是每个队列各自的属性。`virtio_queue_set_offloaded` 切换一个队列的归属，做法是修改它的 kick eventfd 在 epoll 里关心的事件：交出去时不关心任何事件，收回时重新关心可读。

哪些队列该交出去，要等协商结束才知道：

| 协商结果 | 0、1 号 | 2 号 | 控制队列 |
|---|---|---|---|
| 没有 `VIRTIO_NET_F_MQ` | 第一对 | 控制队列 | 2 号 |
| 有 `VIRTIO_NET_F_MQ`，N 对 | 第一对 | 第二对的接收队列 | 2N 号 |

2 号队列在两种结果下的身份完全不同。因此归属在每次 `DRIVER_OK` 时决定，在复位时全部收回。

### 4. 启动

Guest 写 `DRIVER_OK` 时，`vhost_net_start` 依次做：

1. 对每个收发队列：kick 归 vhost；设置 feature、环、错误 eventfd、call eventfd。
2. `netdev_rx_drain` 丢掉此刻排在 TAP 里的帧。
3. 发送队列全部设上后端。
4. 接收队列只给前 `rx_pairs` 对设上后端，刚复位的设备是 1 对。

第 2 步是因为 TAP 在设备工作之前就可能已经排着帧，它们甚至可能带着上一次协商的 offload。用户态后端逐帧检查，能把它们挑出来；vhost-net 会原样交给 Guest。

发送队列全部开始，是因为规范没有允许设备丢弃驱动已经放进去的帧，设备不需要知道驱动打算用几对。

### 5. 停止

`vhost_net_stop` 把每个队列的后端设成 -1，解除 kick eventfd，读掉错误 eventfd 上残留的计数，把 kick 收回 VMM。它在三种情形下调用：

- **设备复位。** 驱动写 0 并读回 0 之后就会收回环和 buffer 的内存。如果 vhost 还在运行，它会往已经挪作他用的内存里写帧，表现为 Guest 里随机的内存损坏。所以 `net_reset` 的第一步就是停 vhost，之后才动 TAP。
- **环出错。** vhost 在环里读到非法内容时写 `VHOST_SET_VRING_ERR` 登记的 eventfd。VMM 停下所有队列，把设备置为 `DEVICE_NEEDS_RESET`，和用户态后端遇到坏环的处理一样。
- **启动中途失败。** 已经启动的队列全部停下，同样进入 `DEVICE_NEEDS_RESET`。

进程退出时直接关闭 vhost 的 fd，次序上要先于关闭 TAP 和释放 Guest 内存。`struct netdev_frontend` 的 `close` 回调就是为这个次序准备的。

### 6. 改队列对数

规范规定，设备把 `VQ_PAIRS_SET` 命令放回 used ring 之后，不能再往多出来的接收队列放包。用 vhost-net 时，只摘下 TAP 队列还不够：vhost 一次会从 TAP 预取一批帧存在自己手里（最多 `VHOST_NET_BATCH` 个），TAP 队列摘下之后，这批帧仍会进入接收队列。

`set_pairs` 的次序是：

```c
if (n->vhost && v < n->pairs && vhost_net_set_rx(n->vhost, v) != VMM_OK)
    return VMM_ERR_SYS;
r = netdev_set_queues(n->net, v);
if (r == VMM_OK)
    n->pairs = v;
else
    netdev_set_queues(n->net, n->pairs);
if (n->vhost && vhost_net_set_rx(n->vhost, n->pairs) != VMM_OK)
    return VMM_ERR_SYS;
```

减少时，先停 vhost 的接收，预取的帧退回 TAP 队列，随后 TAP 队列被摘下，内核把里面的帧一起清空。增加时反过来，先挂上 TAP 队列，再开始接收。整个过程在命令放回之前完成。

### 7. 关闭接收 offload

Guest 接受 `VIRTIO_NET_F_GUEST_TSO4` 时，Host 可以交给它一个几十 KB 的 TCP 大帧。Guest 用 `GUEST_OFFLOADS_SET` 关掉它之后，就不该再收到这种帧。

`TUNSETOFFLOAD` 只影响之后进入 TAP 的帧，已经排在队列里的大帧不会被切开。用户态后端对每个帧检查一次就能挡住。用 vhost-net 时只能让旧帧在恢复之前消失：停接收，设置 TAP，排空 TAP 队列，恢复接收。只有关掉 offload 时需要这样做，新增 offload 时旧帧都是 Guest 能接受的。

`netdev_rx_drain` 不能一直读到 `EAGAIN` 为止：Host 不停发包时永远读不空。TAP 队列里的帧数不会超过接口的发送队列长度，所以每个队列最多读这么多次，之后剩下的一定是新设置生效后到达的帧。

### 8. 中断路由变化

MSI-X 向量没被屏蔽时，call eventfd 就是 irqfd。Guest 屏蔽向量、改向量目标，或者根本没有打开 MSI-X 时，中断不能直接进 KVM。这时 `vhost_call_sync` 把 call 换成一个中转 eventfd，I/O 线程读到之后调用 `virtio_queue_raise`，由 transport 按当时的状态处理（记 pending 位、拉 INTx 等）。路由恢复后再换回 irqfd。

因此 `irqfd=off` 或 MMIO transport 也能用 vhost-net，只是中断多绕一步。

### 9. 执行流：Guest 下载一个文件

1. Guest 驱动启动时往接收队列放好 buffer，写通知寄存器。KVM 匹配到 ioeventfd，唤醒 vhost 线程，vCPU 立即回到 Guest。
2. Host 网络栈把数据帧交给 TAP。TAP 先过一遍 MAC 过滤器，按流选出队列，唤醒读这个队列的 vhost 线程。
3. vhost 线程从 TAP 预取一批帧，从 avail ring 取出描述符，用内存表把 GPA 翻译成 HVA，把帧直接复制到 Guest buffer，更新 used ring。
4. 需要通知时，vhost 线程写 call eventfd，KVM 注入 MSI-X 中断。
5. Guest 协议栈处理数据，把 ACK 放进发送队列，写通知寄存器，回到第 1 步的路径。

VMM 的 I/O 线程没有出现在任何一步里。

## 五、最反直觉的地方

### 1. 进内核不一定更快

直觉上，内核后端应该在所有负载下都更快。实际对比（`tests/net_iperf.py`）呈现的是另一种样子：有的负载成倍提高，有的几乎不变。原因要从“瓶颈在哪个线程、它每个帧做什么”来看：

| 负载 | 相比用户态后端 | 原因 |
|---|---|---|
| Guest 收 TCP | 明显提高 | 用户态后端要复制两次：TAP 到 VMM 的缓冲，再到 Guest。vhost 只复制一次 |
| Guest 发 UDP 小包 | 明显提高 | 每个包很小，成本集中在每包一次的系统调用上。vhost 没有这次系统调用，还能把一批包一起交给 TAP |
| Guest 发 TCP，一对队列 | 基本不变 | TSO 让每个帧有几十 KB，系统调用的成本摊薄到可以忽略。剩下的是一次复制和 Host 协议栈的接收处理，两种后端都在一个线程里做这些 |
| Guest 发 TCP，多对队列 | 明显提高 | 用户态后端默认只有一个 I/O 线程，vhost 每对队列一个线程，分担同样的工作 |
| Guest 收 UDP 小包 | 基本不变 | 瓶颈在 Guest：vCPU 处理每个包的协议栈开销占满 CPU，后端线程还有空闲，多出来的包在 TAP 队列上被丢掉 |

结论可以这样概括：vhost-net 省掉的是系统调用、一次接收复制和单线程的限制。瓶颈正好在这三样上时收益很大，瓶颈在别处时没有收益。

判断自己的负载属于哪一种，看每个线程的 CPU 占用就够了：`top -H -p <vmm 的 pid>` 里 I/O 线程叫 `io`，vCPU 线程叫 `vcpuN`，vhost 线程叫 `vhost-<编号>`。占满一个 CPU 的那个就是瓶颈。

### 2. 多队列在这里才有并行

用户态后端里，多队列只让 Guest 一侧受益：发包不抢锁，收包中断分散到各个 CPU。VMM 一侧仍是一个线程依次处理所有队列。

换成 vhost-net 之后，每对队列有自己的线程，两侧都并行。对比 `queues=4` 的两种后端，或者对比 `vhost=on` 的一对和四对，都能看到这部分差别。

### 3. VMM 失去了逐帧检查的机会

数据不经过 VMM，也就意味着 VMM 看不到它：

- 发送帧的网络头是否用了没协商的 offload，不再检查。TAP 仍会检查网络头本身是否合法；
- 分队列的帧计数没有了，要到 Host 上看接口计数（`ip -s link show tap0`）；
- 驱动在运行中清掉 PCI 的 Bus Master 位，用户态后端会停止访问 Guest 内存，vhost 不会知道。

这些检查大多保护的是 Guest 自己。对 Host 的保护来自内存表：vhost 只能访问表里列出的 Guest RAM，描述符指向别处时翻译失败，触发 `VRING_ERR`。

有一类坏包 vhost 不会报错。`handle_tx_copy` 为了一次交给 TAP 一批帧，先用 `vhost_net_build_xdp` 在内核里拼出每个帧。包比网络头（12 字节）还短，或者网络头里的校验和偏移超出包长时，这个函数返回错误，代码把描述符退回去，又立刻让自己重新被调度，于是对同一项反复重试：vhost 线程占满一个 CPU，后面的好包也发不出去，`VRING_ERR` 不会写。Host 内核有没有这个问题，看 `handle_tx_copy` 对 `vhost_net_build_xdp` 错误的处理：把持续性错误的描述符放回重试的就有，丢弃它的就没有。

只有不守规范的 Guest 才会触发，影响限于这台 VM 自己的发送队列和 vhost 线程，设备复位后恢复。给 TAP 设一个有限的发送缓冲（`TUNSETSNDBUF`）能避开它，因为那时 vhost 不走批量路径，但所有正常流量都会失去批量发送的好处，所以本实现不这样做。

### 4. vhost 线程的名字和归属

vhost 线程叫 `vhost-<编号>`，编号是调用 `VHOST_SET_OWNER` 的线程号，按最外层的 pid namespace 计。在容器或 WSL 里，它可能和 `ps` 显示的 VMM 进程号不同。

它是 VMM 进程里的一个线程，还是独立的内核线程，随内核而定：有 `CONFIG_VHOST_ENABLE_FORK_OWNER_CONTROL` 的内核由模块参数 `fork_from_owner_default` 决定。前者在 `/proc/<vmm>/task/` 下能看到，CPU 时间算在 VMM 头上；后者是单独的进程。找 vhost 线程时两处都要看：

```sh
ps -eLo pid,tid,comm | grep vhost-
```

## 六、为什么现有验证足够

### 1. 单元测试：次序

vhost-net 最容易出错的是次序：晚一步停，内核就可能写到不该写的内存。`tests/unit/vhost_net_test.c` 把 vhost 的 ioctl 和 TAP 操作都换成桩，记进同一份日志，直接断言先后关系：

- 复位时所有队列的后端先设成 -1，之后才出现对 TAP 的操作，最后 kick 回到 VMM；
- 减少队列对数时，停接收在摘 TAP 队列之前；摘不下时恢复原来的接收；
- 关掉 offload 时，停接收、设置 TAP、排空、恢复接收依次发生；
- 没协商 MQ 时，2 号队列从未交给 vhost；
- 内存表覆盖每个内存 slot，过滤器里有本机 MAC 和广播，放不下时放宽；
- 复位之前写下的 `VRING_ERR`，不会让重新启动后的设备进入 `DEVICE_NEEDS_RESET`。

最后两个用例使用真的 `/dev/vhost-net` 和一个真的 TAP：帧能在环和 TAP 之间双向通过；把 avail index 写坏，设备进入 `DEVICE_NEEDS_RESET`，复位后恢复收发。它们证明桩里假设的内核行为和真实内核一致。

### 2. e2e：两种后端对照

`tests/e2e/vhost-net.py` 用同一组步骤分别启动 `vhost=off` 和 `vhost=on`，对比结果：

| 要证明的事 | 判据 |
|---|---|
| Guest 看到的设备不变 | 协商到的 feature 位图逐位相同，通道数相同 |
| 数据正确 | 上传和下载的 sha256 一致 |
| 收发不再经过 VMM | 下载期间 I/O 线程被唤醒的次数不到用户态后端的十分之一；VMM 自己发出的 MSI-X 消息数是 0 |
| 每对队列一个线程 | 4 对队列时有 4 个 vhost 线程；`vhost=off` 时没有 |
| 按流分队列仍然有效 | 绑在 CPU k 上的下载，中断主要落在接收队列 k |
| 减到一对后不碰多余的队列 | 64 条流加一次下载期间，其余接收队列的中断增量正好是 0 |
| 过滤生效 | 发往别人 MAC 的帧到不了 Guest；打开 promiscuous 后全部收到；改 MAC 后按新地址能通 |
| 停得干净 | Host 不停发包时 `reboot -f`，新内核正常启动，下载完整 |
| 中断能走慢路径 | `irqfd=off,ioeventfd=off` 和 virtio-net-mmio 下数据完整 |

I/O 线程的唤醒次数取自 `/proc/<pid>/task/<tid>/status` 的 `voluntary_ctxt_switches`：线程每处理完一批事件就睡下一次。它剩下的少数几次唤醒来自串口和 monitor，与传了多少数据无关。

`tests/mutants/vhost-net.py` 逐个破坏实现，例如复位时不停 vhost、先摘队列再停接收、没协商 MQ 时把 2 号队列也交出去、排空时不限次数，每一处破坏都让至少一个测试失败。

### 3. 自己动手

先确认当前用户能读写 `/dev/vhost-net`。文件不存在时加载模块：

```sh
sudo modprobe vhost_net
ls -l /dev/vhost-net
```

建一个多队列 TAP，再启动 VMM：

```sh
sudo ip tuntap add dev tap0 mode tap multi_queue user "$USER"
sudo ip addr add 10.0.2.1/24 dev tap0
sudo ip link set tap0 up

./build/vmm --mode linux --smp 4 --mem 512M \
    --netdev tap,id=n0,ifname=tap0,queues=4,vhost=on \
    --device virtio-net-pci,netdev=n0 \
    --initrd build/initramfs.cpio.gz <vmlinux>
```

然后观察：

- `ps -eLo pid,tid,comm | grep vhost-`：应有 4 个线程；
- Guest 里下载一个大文件，同时在 Host 上看 `top -H`：忙的是 vhost 线程，`io` 线程几乎不动；换成 `vhost=off` 再看一次，两者对调；
- Guest 里 `ethchan eth0 1`，Host 上 `ip -d link show tap0` 的 `numdisabled` 变成 3。

吞吐对比用一条命令完成。它在新的 network namespace 里建 TAP，用 Arch Guest 跑 iperf3，不需要 root：

```sh
python3 tests/net_iperf.py --devices virtio-net-pci --smp 4 --parallel 4 \
    --netdev-props vhost=off --netdev-props vhost=on \
    --netdev-props queues=4,vhost=off --netdev-props queues=4,vhost=on
```

绝对数字随机器和负载变化，只在同一次运行的各行之间比较。

## 参考资料

- OASIS VirtIO Specification，Network Device 一章：Virtqueues，Device configuration layout，Setting MAC Address Filtering，Automatic receive steering in multiqueue mode，Offloads State Configuration
- `include/uapi/linux/vhost.h`、`include/uapi/linux/vhost_types.h`：`VHOST_SET_OWNER`、`VHOST_SET_MEM_TABLE`、`VHOST_SET_VRING_*`、`VHOST_NET_SET_BACKEND`、`struct vhost_memory`、`struct vhost_vring_addr`
- `drivers/vhost/vhost.c`：`vhost_dev_set_owner`、`vhost_poll_start`、`vq_err`、`fork_from_owner_default`
- `drivers/vhost/net.c`：`vhost_net_bits`、`vhost_net_set_backend`、`vhost_net_buf_unproduce`、`handle_rx`、`handle_tx_copy`、`vhost_tx_batch`、`VHOST_NET_BATCH`
- `drivers/net/tun.c`：`update_filter`、`check_filter`、`FLT_EXACT_COUNT`、`set_offload`、`tun_sendmsg`、`tun_recvmsg`
- `include/uapi/linux/if_tun.h`：`TUNSETTXFILTER`、`TUN_FLT_ALLMULTI`、`struct tun_filter`、`TUNSETOFFLOAD`
