# 从零入门虚拟化：virtio-net 的 RSS 与 eBPF 分流

## 一、多队列已经能分流了，为什么还要 RSS？

### 1. 两种分流：设备自己挑，和驱动说了算

一块有多对收发队列的网卡，每收到一帧都要决定把它放进哪个接收队列。放进第 k 个，处理它的就是中断绑在 CPU k 上的那段内核代码。

virtio-net 最基本的多队列（`VIRTIO_NET_F_MQ`）把这个决定交给设备：设备记住每条流上次从哪个发送队列发出，回来的包就进同号的接收队列，没见过的流随便放。驱动只能说“用几对队列”，不能说“哪些流去哪里”。这样有几件事做不到：

- 管理员想让 CPU 0 专心跑应用，网络处理都放在 CPU 1 到 3；
- 想知道一条流会去哪个 CPU，好把处理它的进程提前放过去；
- 想让一台机器收到的、从没发过包的流（例如被动接收的 UDP）也按固定的规则分开。

RSS（Receive Side Scaling）让驱动把规则整个交给设备：**从每一帧里取哪些字段、怎样算出一个哈希值、这个值对应哪个队列**。规则由驱动定，设备只管照着算，所以同一条流去哪里是可以预先算出来的。物理网卡早就是这样做的，`ethtool -x` 和 `ethtool -X` 就是看和改这套规则的命令。

### 2. 一次分流要算什么

```text
帧 ──取字段──▶ 源地址、目的地址、源端口、目的端口
             │
             ▼  Toeplitz 哈希（40 字节的 key）
          32 位哈希值
             │
             ▼  取低位作下标
        间接表 [0,1,2,3,0,1,2,3, …]
             │
             ▼
          接收队列
```

| 驱动给的东西 | 作用 |
|---|---|
| hash_types | 哪些协议用端口，哪些只用地址，哪些不算 |
| key | 哈希函数的参数，40 字节 |
| 间接表 | 哈希值的低位查这张表得到队列号，长度是 2 的幂 |
| unclassified_queue | 没法算哈希的帧（例如 ARP）进哪个队列 |

多一层间接表是为了能调整比例。哈希值是均匀的，表里队列 1 出现的次数越多，分给它的流就越多；把某个队列从表里去掉，就没有流再去那里，而其余的流多数留在原来的队列上。

### 3. 为什么 VMM 做这件事比物理网卡麻烦

VMM 收 Guest 的帧，靠的是 Host 的 TAP。多队列的 TAP 有多个文件描述符，每个是一个队列，**一帧进哪个描述符由 Host 内核在帧到达时决定**。等 VMM 从某个描述符里读到它，已经选完了。

收发交给 vhost-net 时更彻底：Host 内核把帧直接写进 Guest 的内存，VMM 一帧也看不到。

所以规则必须在 Host 内核里执行，而规则是 Guest 随时会改的、内核不认识的东西。Linux 给出的办法是 eBPF：用 `TUNSETSTEERINGEBPF` 把一小段程序挂到 TAP 上，每来一帧，内核（`drivers/net/tun.c` 的 `tun_ebpf_select_queue`）就运行它一次，拿返回值对挂着的队列数取余作为队列号。

## 二、哈希怎样算？

### 1. Toeplitz 的定义

把参加哈希的字节按“源地址、目的地址、源端口、目的端口”的次序连起来，全部是网络字节序。然后从最高位开始看输入的每一个 bit：

> 第 i 个 bit 是 1，就把 key 里从第 i 位开始的 32 位异或进结果。

相当于一个 32 位宽的窗口在 key 上一位一位往右滑，输入里是 1 的位置决定哪些窗口参加异或。IPv6 加上端口有 36 字节输入，窗口要滑到第 36×8+31 位，正好用完 40 字节的 key，这就是 key 长度的来历。

这个函数有一个好用的性质：**结果是各个 bit 的贡献异或在一起，彼此无关**。所以可以按字节预先算好：输入的第 i 个字节取值 v 时贡献多少，存成一张 36×256 的表。算一帧的哈希就是查 12 次表（IPv4 加端口）再异或起来。

表 `toeplitz[i][v]` 自己也用同一个性质来填：只有一个 bit 的 v 直接取窗口，其余的 v 拆成“最低的那个 1”和“剩下的部分”，两个已知的值异或。

### 2. 取哪些字段

| 帧 | hash_types 里有对应的 TCP 或 UDP 类型 | 没有，但有 IP 类型 | 都没有 |
|---|---|---|---|
| TCP 或 UDP | 地址和端口 | 只用地址 | 不算哈希 |
| 其他 IP 协议 | 只用地址 | 只用地址 | 不算哈希 |
| 不是 IP | 不算哈希 | 不算哈希 | 不算哈希 |

规范没有写清、又很容易做错的是下面几种帧：

- **IP 分片**。只有第一片带着端口。如果第一片用端口、后面的片只用地址，同一个包的各片就会进不同的队列。所以分片一律当作没有端口。
- **IPv6 扩展头**。IPv6 头里的 Next Header 不一定是 TCP，中间可以夹着若干个扩展头，要一个个跳过去才能找到端口。各种扩展头的长度单位还不一样：AH 以 4 字节为单位、少算 2 个，其余以 8 字节为单位、少算 1 个。
- **VLAN 标签**。标签夹在以太网头和 IP 头之间，跳过它再看，同一条流不会因为带不带标签而换队列。

### 3. 用什么证明自己算对了

Microsoft 的 RSS 文档给出了一个 key 和十组“地址、端口、哈希值”，这是最可靠的判据：它不出自任何一份现成的实现。`tests/unit/rss_test.c` 造出这些帧，对照公布的值。

另外写一份完全照定义来的实现，一个 bit 一个 bit 地算，用随机的 key 和地址跟查表的结果比较。它很慢，但一眼就能看出和定义一致。

## 三、规则怎样从 Guest 到达 Host 内核？

### 1. 三条命令

规则走控制队列，类别是 `VIRTIO_NET_CTRL_MQ`：

| 命令 | 需要的 feature | 内容 | 之后怎样分流 |
|---|---|---|---|
| `VQ_PAIRS_SET` | `VIRTIO_NET_F_MQ` | 用几对队列 | 设备自己挑 |
| `RSS_CONFIG` | `VIRTIO_NET_F_RSS` | hash_types、间接表、unclassified_queue、发送队列数、key | 按这些规则 |
| `HASH_CONFIG` | `VIRTIO_NET_F_HASH_REPORT` | hash_types、key | 设备自己挑，只是把哈希值告诉 Guest |

规范规定**最后发出的那条命令说了算**。驱动先发 `RSS_CONFIG` 再发 `VQ_PAIRS_SET`，RSS 就关掉了，设备回到自己挑队列。

RSS 和 MQ 是两个独立的 feature。只协商其中一个，控制队列也要移到所有收发队列之后（编号 2N）。

### 2. 命令里没有“接收队列数”

`RSS_CONFIG` 只说发送队列用几个（`max_tx_vq`），没有说接收用几个，因为间接表已经说明了：表里和 `unclassified_queue` 里出现过的队列都要能用。VMM 取其中最大的编号加 1，作为 TAP 应该挂着的队列数。

TAP 上摘掉一个队列只影响接收，摘掉的描述符照样可以写，所以发送队列比接收队列多也没有关系。

### 3. 先挂队列还是先换规则

换规则和增减队列是两个 ioctl，中间有时间差，这时帧还在不停地来。内核拿程序的返回值对挂着的队列数取余，如果规则选了队列 3 而只挂着两个，帧就会被放进队列 1，一个规则里没有写的队列。

| 变化 | 次序 |
|---|---|
| 队列变多 | 先挂上队列，再换规则 |
| 队列变少 | 先换规则，再摘下队列 |

这样在任何一个时刻，规则选得出的队列都是挂着的。第二步失败时，第一步也要退回去，命令回 `VIRTIO_NET_ERR`，设备和命令之前一样。这件事在 `src/virtio/net.c` 的 `set_steering` 里。

### 4. 谁来执行规则

程序本身是固定的，装载一次之后不再改变；变的是它读的数据。两边共用一块内存，eBPF 一侧是一个只有一项的 array map，VMM 一侧是对它的 `mmap`：

```c
struct rss_shared {
    uint32_t          active;   /* 程序现在用 cfg 的哪一份 */
    struct rss_config cfg[2];
};
```

`struct rss_config` 里有几十 KB 的哈希表，写它要一段时间，而 Host 的其他 CPU 可能正在运行程序。所以留两份：VMM 写没在用的那份，写完用一次 release 写把 `active` 换过去。程序一开始读一次 `active`，之后只用那一份，看到的永远是完整的规则。

VMM 发生的事从头到尾是这样：

1. Guest 执行 `ethtool -X`，驱动把整套规则放进控制队列；
2. VMM 检查每一个字段：类型是不是提供过的，表长是不是 2 的幂，表里的队列存不存在，key 有没有超长；
3. 把 key 展开成哈希表，写进没在用的那份，切换；
4. 第一次有规则时用 `TUNSETSTEERINGEBPF` 把程序挂到 TAP 上。收到 `VQ_PAIRS_SET`、设备复位、VMM 退出时摘下，TAP 回到它自带的流表。

vhost-net 完全不参与，它只是从每个 TAP 队列里取帧。所以同一套做法对 `vhost=on` 直接有效。

## 四、哈希值为什么还要告诉 Guest？

Guest 的协议栈自己也需要每个包的哈希：决定交给哪个 CPU 继续处理（RPS）、在多个套接字之间分配连接、查流表。设备已经算过一次了，协商 `VIRTIO_NET_F_HASH_REPORT` 之后它把结果写在网络头里，Guest 就不用再解析一遍包头。

网络头从 12 字节变成 20 字节，多出来的是哈希值、哈希类型和 2 字节填充。**两个方向都变长**：发送时驱动也要留出 20 字节，虽然后 8 个字节没有用。

TAP 不会把哈希值交给 VMM，内核在分流时算过的值留在了内核里。所以 VMM 要自己再算一遍，填进网络头。vhost-net 处理数据时没有人能填，因此本实现不允许 `hash=on` 和 `vhost=on` 一起用。

### 同一个哈希算两次，怎样保证一致

内核里的 eBPF 程序用它选队列，VMM 用它填网络头。这两个值必须相同：Guest 会认为“哈希值查表得到的队列”就是收到这个包的队列。

两边各写一份，早晚会在某种少见的包上出现分歧，例如一边跳过了 AH 扩展头，另一边没有。所以取字段、算哈希、查表的代码只有一份，在 `include/net/rss_classify.h` 里，编译两遍：gcc 把它编进 VMM，clang 把它编成 eBPF 指令。两边只有“怎样从帧里取几个字节”不同，它是包含这个文件之前定义的一个宏。

再用测试确认编译的结果也一致：把一万个随机的帧同时交给内核里的程序和 VMM 的函数，用随机的 key 和类型，比较选出的队列。

## 五、装一段程序进内核要过哪些关？

### 1. 权限

装载 eBPF 程序要 `CAP_BPF`，而且必须是在 Host 最初的 user namespace 里的。以普通用户运行的 VMM 没有它；用 `unshare -r` 得到的“root”也没有用，因为那是新 namespace 里的 root。

但是**使用**一个已经装好的程序不需要这个权限，只要手里有它的文件描述符。于是可以拆成两步：

```text
rss-load（有 CAP_BPF）──装载，留下两个打开的描述符──▶ exec ──▶ VMM（没有任何权限）
```

`build/rss-load COMMAND` 装好程序和 map，把描述符的编号放进环境变量 `RSS_FDS`，再执行 COMMAND。VMM 从 `--netdev tap,…,rss-fds=$RSS_FDS` 接过它们。QEMU 的 `ebpf-rss-fds=` 是同样的道理。

### 2. verifier

内核在接受程序之前会把所有路径走一遍，证明它不会越界、一定会结束。只有 `CAP_BPF` 而没有 `CAP_PERFMON` 时，内核还假设装载者可能想利用 CPU 的推测执行偷看内核内存（Spectre），多了两条限制：

- 不能用变量作下标去访问栈上的数组。`for` 循环里的 `addr[i]` 就是这样，所以循环要由编译器完全展开，下标变成常数；
- 同一条指令不能在不同的路径上给 map 的指针加不同的常数。IPv4 和 IPv6 的端口在哈希输入里的位置不同，编译器喜欢把两段几乎一样的代码合成一段、只留一个变化的偏移，正好踩中这一条。所以两种地址长度各写一遍，中间放一句空的内联汇编，编译器不会合并带内联汇编的代码。

这两条在以 root 装载时都不会出现，因为 root 同时有 `CAP_PERFMON`。只用 root 测试过的程序，换成最小的权限就可能装不上，所以测试里有一条专门用只有 `CAP_BPF` 的进程来装。

### 3. 帧不一定是连续的

内核里的一帧（skb）分成线性部分和页片段。TAP 接在网桥上时，网桥只保证以太网头在线性部分里，IP 头可能在页片段里。直接读 `skb->data` 的程序看不到它，会把这一帧当成“不是 IP”，放进 `unclassified_queue`。

这种错很难发现：帧没有丢，只是进错了队列，而用普通的本机程序发包来测试时，头总在线性部分里，一切正常。`bpf_skb_load_bytes` 两种情况都能取到，测试里也专门造了头在页片段里的帧。

### 4. 编译结果入库

clang 编出的指令写在 `include/net/rss_steer_insns.h` 里，编译 VMM 的人不需要装 clang。文件头记着源文件的 SHA-256，`tools/bpf/build.sh --check` 会发现有人改了源码而忘记重新编译。

## 六、反直觉的地方

- **改队列数会让 RSS 失效。** 按规范，`VQ_PAIRS_SET` 之后设备回到自己挑队列。Linux 驱动在用户设过间接表之后执行 `ethtool -L` 时，发的正是这条命令，而 `ethtool -x` 仍然显示用户的表。“自己动手”里可以看到，设备和驱动谁也没有报错。
- **内核不一定采用设备给的哈希。** 设备只按地址算出的哈希（报告类型是 IPv4 或 IPv6），Guest 内核收下之后，真正要用时还会自己重算一个带端口的（`skb_get_hash` 只留用标记为 `l4_hash` 的值）。所以在 Guest 里看到一个和预期不同的哈希值，不等于设备算错了。
- **Linux 的命令比规范长 1 字节。** 驱动用结构体的大小计算 `RSS_CONFIG` 末尾那部分的长度，而结构体为了对齐在末尾填充了 1 字节。要求长度恰好相等的设备会拒绝它，然后驱动静静地回到没有 RSS 的状态。设备应该只要求“够长”。
- **一条流永远走一个队列，所以 RSS 不会让单条连接变快。** 流的数目少时，几条流的哈希还可能碰巧落在同一个队列上，这时总吞吐会比每条流一个队列差。它追求的是流很多时的均匀和可预测。

## 七、为什么验证是充分的？

最大的风险是“看上去能用”：分流错了，连接照样通，只是走错了队列。所以判据必须独立于被测的代码，而且逐帧比较。

`virtio-net-rss` 这个 suite 在 Guest 里用两个小工具取得事实：`ethrss` 问驱动它正在用的 key 和间接表，`rxhash` 从内核里读出每一帧实际来自哪个接收队列、带着什么哈希值。Host 发来 TCP 和 UDP、IPv4 和 IPv6 各几十条流，`tests/rss_expect.py` 按定义重新算出每一帧该有的哈希和队列，每一帧都必须相同。它不看驱动发来的命令，所以 VMM 解析错了命令也会被发现。

| 问题 | 证据 |
|---|---|
| 哈希算得对吗 | Microsoft 公布的数据，逐 bit 的实现，Guest 内核里看到的值 |
| 内核里的程序和 VMM 一致吗 | 一万个随机的帧，头在线性部分和页片段里的都有 |
| 真的是规则在起作用吗 | 间接表改成只有队列 1 和 3 之后，其他队列一帧也没有收到 |
| 规则换了一半时怎样 | 单元测试在每次调用后端之后检查：规则选得出的队列都挂着 |
| 复位之后干净吗 | 驱动解绑后 TAP 只剩一个队列，重新绑定之后从默认的表开始，仍然逐帧相同 |

## 八、自己动手

装载程序需要一次 root 权限。`tools/setup_privileges.sh` 装好的 `minivmm-bpf` 能让普通用户只带着 `CAP_BPF` 运行一个命令，下面用它。先编译，再进入一个新的网络 namespace，不影响 Host 的网络：

```sh
make && tools/build_initramfs.sh
/usr/local/libexec/minivmm-bpf --inh-caps +bpf --ambient-caps +bpf \
    build/rss-load unshare -rn bash
```

在这个 shell 里建 TAP，启动：

```sh
ip tuntap add dev tap0 mode tap multi_queue
ip addr add 10.0.2.1/24 dev tap0 && ip link set tap0 up
build/vmm --mode linux --smp 4 --mem 256M \
    --netdev tap,id=n0,ifname=tap0,queues=4,rss-fds=$RSS_FDS \
    --device virtio-net-pci,netdev=n0,rss=on,hash=on \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

在 Guest 里打开网卡，看驱动给出的规则，然后等 8 帧：

```sh
ip addr add 10.0.2.15/24 dev eth0; ip link set eth0 up
ethfeat eth0 rx-hashing on
ethrss eth0
rxhash eth0 8
```

另开一个终端，进入同一个 namespace，发 8 条源端口不同的 UDP 流：

```sh
nsenter -t $(pgrep -n -x vmm) -U -n --preserve-credentials \
    bash -c 'for i in 1 2 3 4 5 6 7 8; do echo hi > /dev/udp/10.0.2.15/7000; done'
```

Guest 里每一帧打印一行，`q=` 是它来自的接收队列。默认的间接表是 `0,1,2,3` 循环，所以 `hash` 的最后一位十六进制数除以 4 的余数就是队列号。

接着改规则，每改一次就再运行一次 `rxhash eth0 8` 并重新发包：

- `ethrss eth0 table 2`：所有帧都去队列 2。
- `ethrss eth0 table 0,1`，然后 `ethchan eth0 3`（相当于 `ethtool -L eth0 combined 3`）：`ethrss eth0` 显示的表没有变，帧却出现在队列 2 上，多发几次就能看到。再执行一次 `ethrss eth0 table 0,1` 又恢复正常。
- `ethrss eth0 fields udp4 sd`：UDP 只按地址算，8 条流进同一个队列。

想知道分流的规则对吞吐有什么影响，用 `tests/net_iperf.py --help` 里比较自动分流和 RSS 的那个例子，每种多测几次，交替着测。不要预设哪一种更快：自动分流把一条流放到它发包的那个队列，结果取决于发包的进程当时在哪个 CPU 上；RSS 的结果取决于这几条流的哈希有没有撞到同一个队列。流只有几条时，两种都是在碰运气，每次运行的差别可能比两种方法之间的差别还大。

自动化的检查是 `make test unit virtio-net-rss`。

## 参考资料

- OASIS Virtual I/O Device (VirtIO) Version 1.4：Network Device 的 Device operation in multiqueue mode，Receive-side scaling，Hash calculation for incoming packets，Hash reporting for incoming packets
- Microsoft：RSS Hashing Functions，Verifying the RSS Hash Calculation
- Linux 内核源码：`drivers/net/tun.c`（`tun_ebpf_select_queue`），`drivers/net/virtio_net.c`（`virtnet_commit_rss_command`、`virtnet_set_queues`），`kernel/bpf/verifier.c`，`include/uapi/linux/if_tun.h`，`include/uapi/linux/virtio_net.h`，`Documentation/networking/scaling.rst`
