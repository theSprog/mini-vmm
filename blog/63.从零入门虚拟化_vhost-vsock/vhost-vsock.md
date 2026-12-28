# 从零入门虚拟化：vhost-vsock

## 一、Host 的程序想用普通的 socket 连 Guest

### 1. vsock 是什么

vsock 让 Guest 和 Host 的程序不经过网络就能用 socket 通信。地址是一对数：CID 标识一台机器，Host 固定是 2，Guest 的从 3 开始，由 VMM 指定；端口标识机器上的一个程序。程序照常 `connect`、`listen`、`read`、`write`，只是地址族写 `AF_VSOCK`。

Guest 看到的是一个 virtio-vsock 设备，有三个队列：

| 队列 | 内容 |
|---|---|
| 0 号，接收 | Host 发给 Guest 的包 |
| 1 号，发送 | Guest 发给 Host 的包 |
| 2 号，事件 | 只有一种事件，Guest 被迁移之后通知驱动重新读 CID |

每个包有 44 字节的头，写着两端的 CID 和端口、这个包要做什么（请求连接、数据、关闭等）和流控信息。所有连接的包混在一对队列里。

### 2. 在 VMM 里实现，Host 一端就不对称

有人要替 Host 处理这些包。如果由 VMM 处理，Host 一端就得借用别的东西，比如 unix socket：VMM 收到 Guest 的连接请求后，替它去连一个 unix socket。

这能用，但是 Host 的程序写法和 Guest 不同。它不能写 `connect(42, 80)`，因为 Host 的内核根本不知道 42 号机器在哪里，得先连上 VMM 的一个文件，再告诉 VMM 自己要哪个端口。为 `AF_VSOCK` 写的现成程序（SSH、gRPC 的 vsock 支持、各种 Guest agent 的客户端）都不能直接用。

要让 Host 的 `connect(42, 80)` 生效，就要让 Host 内核认识这台 Guest。这就是 vhost-vsock 做的事：它是 Host 内核里 `AF_VSOCK` 协议的一种“线路”，线路的另一头是某台 Guest 的 virtqueue。

### 3. 包走的路

![vsock 的包在两种实现里经过的地方](./assets/images/paths.svg)

左边，数据从 Guest 的队列到 VMM 的 I/O 线程，再写进 unix socket，进一次内核，Host 的程序再读出来。右边，内核线程从队列里取出包，直接挂到目标 socket 的接收队列上。VMM 仍然在那里，但不在数据的路上。

Guest 这一侧没有任何区别：同一个设备，同一个驱动，同样的命令。

## 二、三个角色，谁负责什么？

### 1. 名字容易混

| 名字 | 是什么 | 在哪里 |
|---|---|---|
| virtio-vsock | 设备规范，以及 Guest 里的驱动 | Guest 和设备之间的约定 |
| `AF_VSOCK` | socket 的地址族 | Guest 内核里有一份，Host 内核里也有一份 |
| vhost | “由 VMM 之外的一方处理 virtqueue”的通用办法 | 内核里的一组 ioctl |
| vhost-vsock | 用 vhost 的办法处理 virtio-vsock 的两个队列，并接到 Host 的 `AF_VSOCK` | Host 内核，`/dev/vhost-vsock` |

### 2. 工作的分配

| 事情 | 谁做 |
|---|---|
| PCI 或 MMIO 的寄存器、feature 协商、队列参数的检查 | VMM |
| 配置空间里的 CID | VMM |
| 事件队列 | VMM |
| 从收发队列取 buffer、放包 | vhost-vsock |
| 连接、流控、关闭、超时 | Host 内核的 vsock 协议栈 |
| Host 的程序怎样连接 | Host 内核的 socket |

事件队列为什么没有一起交出去？因为 vhost-vsock 只认识两个队列。它的事件是“你被迁移了”，只有 VMM 才知道。所以同一个设备的三个队列分属两方，“交给进程外处理”是每个队列自己的属性，不是设备的。

## 三、VMM 要告诉内核什么？

一次 `open("/dev/vhost-vsock")` 得到一个实例，对应一台 Guest。

### 1. 打开之后

| ioctl | 交什么 |
|---|---|
| `VHOST_SET_OWNER` | 这个实例归本进程，它的内核线程从此可以访问本进程的内存 |
| `VHOST_GET_FEATURES` | 反过来问内核支持哪些 feature |
| `VHOST_SET_MEM_TABLE` | Guest 物理地址到本进程虚拟地址的对照表 |
| `VHOST_VSOCK_SET_GUEST_CID` | 这个实例的 CID |

内存表是必须的，因为描述符里写的是 Guest 物理地址，内核线程要靠它才能找到数据。

CID 则是反方向的路标。Host 的程序写 `connect(42, 80)`，内核拿着 42 在所有实例里找，找到的那个就是目的地。所以 CID 在整台 Host 上不能重复，第二个用 42 的实例会得到 `EADDRINUSE`。

本实现在 VMM 启动时就设置 CID。放到 Guest 的驱动准备好再设也能工作，但是那时才发现冲突，Guest 已经启动了一半。

### 2. 驱动准备好之后

Guest 写 `DRIVER_OK` 时，队列的位置和大小、协商出的 feature 才确定下来：

| ioctl | 交什么 |
|---|---|
| `VHOST_SET_FEATURES` | 驱动接受了哪些 feature |
| `VHOST_SET_VRING_NUM`、`_BASE`、`_ADDR` | 环的大小，从第几项开始，三块环的地址 |
| `VHOST_SET_VRING_KICK` | Guest 放好 buffer 时会写的 eventfd |
| `VHOST_SET_VRING_CALL` | 处理完要通知 Guest 时写的 eventfd |
| `VHOST_SET_VRING_ERR` | 环的内容没法处理时写的 eventfd |
| `VHOST_VSOCK_SET_RUNNING` | 1，开始 |

除了最后一个，全都是各种 vhost 设备共用的。kick 填 KVM 的 ioeventfd，call 填 KVM 的 irqfd，两头就都不经过 VMM：Guest 写通知寄存器，KVM 直接唤醒内核线程；内核线程处理完写 eventfd，KVM 直接给 Guest 注入中断。

### 3. 哪些 feature 给 Guest

内核报告的 feature 里混着三种东西，要分开对待：

| 种类 | 例子 | 处理 |
|---|---|---|
| 环的用法 | `INDIRECT_DESC`、`EVENT_IDX` | VMM 向 Guest 提供它们，所以要求内核全都支持，否则拒绝启动 |
| 设备的功能 | `SEQPACKET` | 内核有就转给 Guest |
| 内核和 VMM 之间的约定 | `VHOST_F_LOG_ALL`（记录写过哪些页） | 不能给 Guest 看，它和 virtio 的 feature 用的是同一个编号空间，混进去 Guest 会按别的意思理解 |

`SEQPACKET` 是保留消息边界的 socket：发三条消息，对方就正好收到三条，不会粘在一起。内核的两个 `AF_VSOCK` 之间能做到；VMM 自己实现时 Host 一端是字节流，没有地方放边界，所以不提供这一位。两种实现里 Guest 看到的设备，只有这一位不同。

## 四、停下来就够了吗？

### 1. 复位时必须先停

驱动写 0 复位设备，写操作返回之后就会收回环和 buffer 的内存。如果内核线程还在运行，它会继续往这些地方写，表现为 Guest 里随机的内存损坏。所以复位时要先 `VHOST_VSOCK_SET_RUNNING(0)`。这个 ioctl 返回之后，内核保证不再碰环。

对别的 vhost 设备，做到这里就够了。

### 2. vsock 不够，因为内核手里还有连接

假设 Host 上的程序连着 Guest 的 80 端口，正在 `read`，这时 Guest 重启了：

| | 只停下队列 | 应该的样子 |
|---|---|---|
| Host 的程序 | 连接还在，`read` 一直等下去 | 读到错误，知道对方没有了 |
| 排着没发出去的包 | 留在实例里，重新开始之后发给新的 Guest | 丢掉 |
| CID | 还占着 | 还占着 |

第二行尤其奇怪：新启动的 Guest 会收到上一辈子的数据包，来自它从没有听说过的连接。Linux 收到会回 RST，不会出错，但是别的驱动未必。

停下队列管的是“谁能碰内存”，而连接是另一个层次的状态，它在内核的协议栈里，`SET_RUNNING(0)` 不动它。内核这样设计有它的道理：暂停一台虚拟机时也要停队列，那时连接恰恰应该保留。只有 VMM 知道这次停止是“暂停”还是“这台机器没有了”。

### 3. 换一个实例

那么怎样告诉内核“这台机器没有了”？关闭实例的 fd。内核在释放它时（`vhost_vsock_dev_release`）会找出所有连到这个 CID 的 socket，让它们报 `ECONNRESET`，并丢掉排着的包。这和拔掉一台机器的电源时，对端看到的一样。

所以本实现的复位是：

```c
if (v->started) {
    v->started = false;
    set_running(v, 0);                  /* 内核不再碰 Guest 内存 */
    for (i = 0; i < VHOST_VSOCK_NR_VQS; i++)
        vhost_vq_take_back(&v->vq[i]);  /* kick 收回本进程 */
    instance_close(v);                  /* 连接断开，排着的包丢掉 */
}
if (v->fd < 0 && instance_open(v) != VMM_OK)
    vmm_err(...);
```

`started` 很重要。Linux 的驱动在初始化时做的第一件事就是复位设备，那时实例还没有用过，没有必要换。

关闭旧的和占住新的之间，这个 CID 有一小段时间是空着的，别的进程可能正好抢走它。旧实例不关，新实例就占不住同一个 CID，这段空隙没有办法消除。真的发生时，设备在下一次 `DRIVER_OK` 时报 `DEVICE_NEEDS_RESET`，之后每次复位再试一次。

## 五、环坏了怎么办？

如果由 VMM 处理队列，遇到非法的描述符，它自己就会发现。现在处理的一方在内核里，VMM 看不到环的内容，只能等内核写 `VHOST_SET_VRING_ERR` 交过去的 eventfd。收到之后，VMM 换掉实例，把设备标成 `DEVICE_NEEDS_RESET`，等驱动来复位。

这里有一个细节。Guest 可能在出错的同时复位设备，eventfd 里就留下了上一次的错误。如果不处理，刚刚重新启动的好设备会被它打倒。所以收回队列时要把计数读掉，并且读计数、判断“这次启动还在不在”都在同一把锁里进行，复位也要拿这把锁。

## 六、代码怎样组织？

### 1. 文件

| 文件 | 职责 |
|---|---|
| `src/vhost/vhost.c` | 各种 vhost 设备共用：占有实例、交内存表、交出和收回一个队列、中断的走法、错误通知 |
| `src/vhost/vsock.c` | vhost-vsock 特有的：CID、运行开关、复位时换实例 |
| `src/virtio/vsock_device.c` | 命令行，按 `vhost=` 选一种实现 |
| `src/virtio/vsock.c`、`src/vsock/` | 另一种实现：协议在 VMM 里，Host 一端是 unix socket |

两种实现各是一个完整的 virtio 设备，共用的只有 transport。看上去可以把“在哪里处理”做成一个可替换的后端，但是它们没有共同的操作：用户态的那个关心包、额度、连接，vhost 的那个只关心把队列交给谁。硬要合并，得到的接口两边都不自然。

真正能共用的在另一个方向，也就是和 vhost-net 之间。两者交出一个队列的步骤完全相同，只有“怎样开始”不同：

| | 开始 | 停止 | 停止之后 |
|---|---|---|---|
| vhost-net | 每个队列设上 TAP 的 fd | 每个队列设成 -1 | 可以再次开始 |
| vhost-vsock | 整个实例 `SET_RUNNING(1)` | `SET_RUNNING(0)` | 换一个实例 |

### 2. 中断的两条路

大多数时候 call eventfd 就是 KVM 的 irqfd。但是 Guest 屏蔽某个 MSI-X 向量，或者用 INTx、MMIO 的中断寄存器时，注入中断要先改 VMM 里的状态，内核不能直接来。这时换成 VMM 自己的一个 eventfd，由 I/O 线程读到之后再走普通的路。路由变化时来回切换。

## 七、反直觉的地方

- **VMM 完全看不到连接。** `info vsock` 只能告诉你 CID。这不是缺少功能，数据不经过它，它就不可能知道。
- **搬进内核，吞吐不一定更高。** 从 Host 往 Guest 传大量数据时，两种实现的耗时可以很接近，因为瓶颈常常在拷贝和 Guest 自己的处理上。变化的是谁在干活：VMM 的 I/O 线程从每传一批数据醒一次，变成一次都不醒，它要同时服务磁盘和网卡时，差别才显出来。
- **退出次数也没有变。** 用户态的实现同样用了 ioeventfd 和 irqfd，Guest 发通知本来就不会退到 VMM。省下的是线程切换和进出内核，不是 exit。
- **两种实现对错误的反应不完全一样。** Guest 连一个不是 2 的 CID 时，VMM 里的实现回 RST，立刻报 “Connection reset by peer”；vhost-vsock 把包悄悄丢掉，要等到超时。规范允许这两种做法。
- **停止和断开是两件事。** 停队列保护的是内存，断开连接是告诉对方。只做前一件，单看 Guest 一切正常，问题全在 Host 的程序那里。

## 八、为什么验证是充分的？

| 判据 | 覆盖什么 |
|---|---|
| 替身内核的单元测试 | open、close 和每个 ioctl 按次序记进日志，比对整条日志。复位必须正好是“停、收回两个队列、关、开、设 CID”，多一步少一步都不行。每个 ioctl 轮流失败，设备都要报 `NEEDS_RESET`，复位之后恢复 |
| 真实内核的单元测试 | 测试自己扮演 Guest 的驱动，直接在内存里写环，另一头用真的 `AF_VSOCK` socket。能精确安排“数据已经发出、但是没有接收 buffer”这种时刻，再复位，要求 Host 的 socket 得到 `ECONNRESET`，新驱动收到的第一个包是新的连接请求 |
| 两种实现跑同一组步骤 | Guest 里的命令一个字不改，双向各传一份随机数据，比对哈希；协商到的 feature 只差 `SEQPACKET` 一位 |
| 数据真的不经过 VMM | 传输前后各读一次 I/O 线程的唤醒次数，再看 VMM 自己发出的中断数是不是 0。只看数据正确，分不清是内核在处理还是 VMM 在处理 |
| 消息边界 | 300 条长度不同的消息一口气发出去，回显回来仍然是 300 条，长度和内容都一样 |
| 连着时重启 | 两个方向各保持 20 个连接，`reboot -f` 之后 Host 的程序都要看到关闭，VMM 的 fd 数不变，新连接正常 |

替身和真实内核都需要。替身能检查次序，能制造内核很少出现的失败，但是它只会按作者的理解回答，作者理解错了，两边会错得一致。真实内核不会迁就，却没办法让它在指定的一步失败。

重启那一行如果只检查 Guest 能不能重新启动、新连接通不通，把“换实例”去掉也照样通过。必须站在 Host 的程序那一边看，才能发现旧连接还挂着。

## 九、自己动手

需要 Host 内核有 `CONFIG_VHOST_VSOCK`，并且当前用户能读写 `/dev/vhost-vsock`：

```sh
ls -l /dev/vhost-vsock          # 没有时先 sudo modprobe vhost_vsock
```

启动，CID 随便选一个没人用的：

```sh
./build/vmm --mode linux --mem 512M \
    --device virtio-vsock-pci,guest-cid=42,vhost=on \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

在 Guest 里监听，在 Host 上直接连，不需要任何握手：

```sh
vsock echo 80                   # Guest
socat - VSOCK-CONNECT:42:80     # Host，输入什么就回什么
```

反过来，Host 监听，Guest 连 CID 2：

```sh
socat VSOCK-LISTEN:5000,fork EXEC:'uname -n'    # Host
vsock connect 2 5000 < /dev/null                # Guest
```

可以继续试：

- 保持 `socat` 连着，在 Guest 里执行 `reboot -f`，看 `socat` 报什么错。然后把 `src/vhost/vsock.c` 里 `stop` 的 `instance_close(v)` 去掉，重新编译再试一次。
- 用同一个 CID 再启动一台，看报错。
- 分别用 `vhost=on` 和 `uds-path=/tmp/v.sock` 启动，传一个大文件，比较 I/O 线程被唤醒的次数：`grep voluntary /proc/$(pidof vmm)/task/*/status`，名字是 `io` 的线程就是它。
- 加上 `-v`，看 `DRIVER_OK` 之后两个环的地址，以及哪些队列的中断走了 irqfd。

跑测试：

```sh
make test vhost-vsock
tests/mutate.py vhost-vsock
```

## 参考资料

- OASIS VirtIO 1.4 规范第 5.10 节（Socket Device）
- Linux UAPI：`linux/vhost.h`、`linux/vm_sockets.h`、`linux/virtio_vsock.h`
- Linux 源码：`drivers/vhost/vsock.c`（`vhost_vsock_start`、`vhost_vsock_dev_release`、`vhost_vsock_reset_orphans`）、`drivers/vhost/vhost.c`、`net/vmw_vsock/virtio_transport_common.c`
- `man 7 vsock`
