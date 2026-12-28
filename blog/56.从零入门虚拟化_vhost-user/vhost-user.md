# 从零入门虚拟化：vhost-user

## 一、为什么要把设备放进另一个进程？

### 1. 设备代码和 VMM 绑在一起的代价

virtio 磁盘的工作是：从 Guest 内存里的环取出请求，读写镜像文件，把结果写回去，再通知 Guest。最直接的做法是让 VMM 进程里的一个线程来做。这样做有三个代价：

- **一起崩溃。** 设备代码处理的是 Guest 随意填写的数据，最容易出错。它一出错，整台 VM 就没了。
- **一起被攻破。** Guest 利用设备代码的漏洞，得到的是 VMM 进程的全部权限，包括所有 Guest 内存、`/dev/kvm` 和其他设备的后端。
- **不能单独替换。** 想用一个专门的高性能存储程序（例如 SPDK），就得把它链接进 VMM，用同一种语言，跟着 VMM 一起发布。

把数据面交给内核（vhost）解决的是性能，对这三点没有帮助：内核里的代码出错影响更大，也更难替换。

### 2. 环只是一段内存

virtio 规范只规定环的格式和读写规则，没有规定由谁来读写。只要一个进程能访问环和数据所在的内存，能收到 Guest 的通知，能让 Guest 收到中断，它就可以当设备。这三件事 Linux 都有现成的办法交给别的进程：

| 需要 | 办法 |
|---|---|
| 访问 Guest 内存 | Guest RAM 由一个 memfd 承载，把 fd 交给对方，对方自己 `mmap` |
| 收到 Guest 的通知（kick） | ioeventfd：Guest 写通知寄存器时，KVM 直接写一个 eventfd。把这个 eventfd 交给对方，对方等它可读 |
| 给 Guest 发中断（call） | irqfd：有人写这个 eventfd 时，KVM 直接注入中断。把它交给对方，对方写它 |

三样东西都是 fd，而 fd 可以经 unix socket 从一个进程传给另一个（`SCM_RIGHTS`）。vhost-user 就是规定这些 fd 和相关参数怎么传的协议。

![Guest、VMM 与后端进程的连接](./assets/images/processes.svg)

图里最重要的一点是：VMM 只出现在控制消息那条线上。配置完成之后，读写磁盘的每一步都不经过它。

### 3. 名字和边界

| 名字 | 含义 |
|---|---|
| front end | 拥有 virtio 设备的一方，通常是 VMM。Guest 看到的 PCI 设备、feature 协商、复位都归它 |
| back end | 处理环的一方，独立的进程 |
| vhost-user-blk | 用这个协议提供磁盘，环里的请求是 virtio-blk 格式 |

front end 和 back end 与谁调用 `listen` 没有关系。常见的安排是后端监听、VMM 来连接，反过来也允许。

vhost-user 也不是一种 virtio transport。Guest 看到的仍是普通的 virtio-pci 或 virtio-mmio 设备，它不知道背后是谁在处理环。

## 二、协议：把 ioctl 换成消息

### 1. 消息的样子

vhost 用一组 ioctl 把队列交给内核。vhost-user 保留了同样的步骤，把每个 ioctl 换成一条消息：

| 偏移 | 长度 | 内容 |
|---|---|---|
| 0 | 4 | 请求编号 |
| 4 | 4 | 标志：第 0、1 位是协议版本（1），第 2 位表示这是回复，第 3 位表示要求回复 |
| 8 | 4 | payload 的长度 |
| 12 | 不定 | payload |

数字都是本机字节序，因为两个进程一定在同一台机器上。

fd 不写在 payload 里。fd 号码只在自己的进程里有意义，把 7 这个数字告诉对方没有用。它们作为辅助数据跟着消息的第一个字节走，内核在接收方的 fd 表里装上新的号码。

### 2. 一次完整的配置

下面是本实现启动一块两个队列的磁盘时发出的消息：

| 时机 | 消息 | 作用 |
|---|---|---|
| VMM 启动 | `GET_FEATURES` | 后端支持哪些 virtio feature |
| | `GET_PROTOCOL_FEATURES`、`SET_PROTOCOL_FEATURES` | 协议自己的可选功能 |
| | `SET_OWNER` | 会话开始 |
| | `GET_QUEUE_NUM` | 后端最多几个队列 |
| | `GET_CONFIG` | 磁盘的配置空间：容量、块大小等 |
| | `SET_MEM_TABLE`，带 memfd | Guest 内存在哪里 |
| Guest 写 `FEATURES_OK` | `SET_FEATURES` | 协商结果 |
| Guest 写 `DRIVER_OK`，每个队列一遍 | `SET_VRING_NUM`、`SET_VRING_BASE`、`SET_VRING_ADDR` | 环多大、从哪一项开始、在哪里 |
| | `SET_VRING_CALL`、`SET_VRING_ERR`，各带一个 eventfd | 中断和出错的通知 |
| | `SET_VRING_ENABLE` | 启用 |
| | `SET_VRING_KICK`，带 eventfd | 启动 |
| Guest 复位设备，每个队列一遍 | `GET_VRING_BASE` | 停下，返回停在哪一项 |

### 3. 三套地址

内存表的每一项有四个数字，对应三种看待同一段内存的方式：

| 字段 | 谁的地址 | 用在哪里 |
|---|---|---|
| Guest 物理地址 | Guest | 描述符里的 buffer 地址 |
| 用户地址 | VMM 进程 | `SET_VRING_ADDR` 里三块环的地址 |
| mmap 偏移 | memfd 文件 | 后端映射之后找到这一段的起点 |
| 长度 | | |

后端映射得到的又是它自己进程里的第四种地址。所以后端处理一个请求要换算两次：开始时把环的“VMM 地址”换成自己的地址，之后每个 buffer 把“GPA”换成自己的地址。

环的地址为什么不也用 GPA？因为协议沿用了内核 vhost 的约定。内核里的 vhost 直接用调用者进程的页表访问内存，VMM 的地址对它来说就是现成的。换成另一个进程之后，这种地址不再能直接用，但约定留了下来。

### 4. 启动和启用是两件事

一个环有两个独立的状态：

| | 未启用 | 已启用 |
|---|---|---|
| **未启动** | 不处理 | 不处理 |
| **已启动** | 参数有效，但不能产生任何对外的效果 | 正常工作 |

`SET_VRING_KICK` 启动，`GET_VRING_BASE` 停止，`SET_VRING_ENABLE` 单独控制启用。多队列网卡靠它在不拆环的情况下暂停一部分队列：停用期间不往接收队列放包，要发送的包丢掉。磁盘请求不能丢，所以停用期间不取请求，等重新启用时再处理。

`SET_VRING_ENABLE` 是协议后来加的。为了兼容，规定是这样的：front end 在 `SET_FEATURES` 里确认了第 30 位（`VHOST_USER_F_PROTOCOL_FEATURES`），环启动后要等启用；没有确认，环一启动就是启用的。这一位借用了 virtio feature 的编号空间，但它不是设备的 feature，不能让 Guest 看到。

### 5. 没有回复的消息

协议最初的设计里，`SET_` 类消息没有回复。后端映射内存失败了，VMM 不会知道，会继续往下走，最后表现为 Guest 的磁盘没有反应。

`REPLY_ACK` 这个协议功能补上了它：发送方给消息加上“要求回复”标志，对方处理完回一个 64 位整数，0 表示成功。

本实现要求后端支持 `REPLY_ACK`，所有设置消息都等到回复再继续。这样每条消息的用法和 ioctl 一样：返回了就是做完了，失败了知道是哪一条。

## 三、front end 的实现

### 1. 命令行

```text
--mem-backend memfd
--device virtio-blk-pci,vhost-user=/run/disk.sock[,num-queues=4]
```

Guest RAM 必须由 memfd 承载。匿名私有内存没有 fd 可以交出去，所以没写 `--mem-backend memfd` 时启动就报错。

### 2. 协议和设备分开

| 文件 | 知道什么 |
|---|---|
| `src/vhost/user_msg.c` | 消息怎么收发 |
| `src/vhost/user.c` | 协议：协商、内存表、环的启停、断开。不知道设备是什么，也不决定交出去哪些环 |
| `src/vhost/user_dev.c` | 整台设备都交给后端时的共同部分：复位、协商、启动时按什么次序调用上一层 |
| `src/vhost/user_blk.c` | 磁盘：可以提供哪些 feature、配置空间多长 |

协议单独成一层，是因为有的设备只交出一部分队列，例如网卡把收发队列交出去，控制队列留在 VMM 里。整台设备都交出去时，需要的设备信息全在一个结构里：

```c
struct vhost_user_class {
    uint16_t device_id;
    uint64_t features;              /* 可以提供给 Guest 的设备 feature */
    uint16_t queue_size;
    unsigned config_len;
    bool     backend_config;        /* 配置空间由后端提供 */
};
```

最后一个字段是两类设备的分界。磁盘的容量只有后端知道，配置空间要向后端要；共享文件系统（virtio-fs）的配置空间里是挂载用的名字，由启动 VMM 的人决定，后端不提供。

### 3. 为什么不能原样转发后端的 feature

后端报告的 feature 要经过一张允许表才能给 Guest，因为有些 feature 需要 front end 配合：

- `VIRTIO_BLK_F_CONFIG_WCE` 允许驱动写配置空间，这要求 front end 把写操作转发出去；
- `VIRTIO_F_NOTIFICATION_DATA` 改变通知寄存器的写法，归 transport 管；
- `VIRTIO_BLK_F_ZONED` 等的字段超出了本实现读取的配置空间长度，驱动接受后会去读它们。

配置空间里也有一个字段要改：`num_queues`。后端报的是它支持的数量，而设备实际的队列数由 VMM 决定。照原样给 Guest，驱动会去找不存在的队列。

### 4. 启动的次序

收到 `SET_VRING_KICK`，后端就可以开始处理这个环，所以它是最后一条。

发完之后 VMM 还要自己写一次 kick eventfd。驱动可能在环启动之前就放好了请求并通知过，那次通知发生时没有人在等。不补这一次，请求会一直停在环里，直到驱动下一次通知。

### 5. 停环：不能只相信回复

Guest 驱动复位设备之后，会马上收回环和 buffer 的内存。所以 VMM 让复位完成之前，后端必须已经停止访问这个环。协议为此规定：后端回答 `GET_VRING_BASE` 之前，必须做完所有在途请求。

但有的后端不遵守。例如 qemu-storage-daemon 收到这条消息后，不等在途请求就直接回答。之后磁盘 I/O 完成，数据写进 Guest 已经挪作他用的内存，完成记录写进重新启动后的环。

本实现在停环之前自己先等（`ring_drain`）：

1. 记下此刻的 `avail.idx`，它是驱动放进来的请求总数；
2. 写一次 kick，因为环里可能有驱动放了还没通知的请求；
3. 等 `used.idx` 追上记下的值，说明这些请求都完成了；
4. 发 `GET_VRING_BASE`。

第 3 步是定期查看内存，没有用中断来等，因为后端完成时发不发中断由驱动写在环里的抑制字段决定，等一个可能不来的信号会一直等下去。

有三种情况不再等：后端断开，后端报告环坏了，以及 `avail.idx` 和 `used.idx` 的差超过环的大小。最后一种说明 Guest 写了非法的值，不可能有对应的请求。

等待本身没有超时，等得久了只打印一条警告。放弃等待意味着后端仍可能写 Guest 内存，那会悄悄损坏 Guest 的数据，比停在这里更糟。代价是后端卡住但没有退出时，VMM 也停在这里。

这个办法依赖一个前提：每个请求都会自己完成。磁盘符合，网卡的接收队列不符合，那里的空 buffer 会一直挂着等数据到来。

## 四、back end 的实现

### 1. 又一个 transport

后端进程要做的事是：接收参数、处理环里的请求、发通知。这和 VMM 里的设备代码要做的一样，区别只在参数从哪里来。

virtio 层本来就把 transport 和设备分开：PCI transport 把 Guest 的寄存器访问翻译成对 virtio 层的调用，MMIO transport 也是。后端进程只要再写一个 transport，把 vhost-user 消息翻译成同样的调用：

| 消息 | PCI transport 里对应的寄存器 | virtio 层的调用 |
|---|---|---|
| `SET_FEATURES` | `driver_feature`、`device_status` | `virtio_set_driver_features`、`virtio_set_status` |
| `SET_VRING_NUM` | `queue_size` | `virtio_queue_set_size` |
| `SET_VRING_ADDR` | `queue_desc`、`queue_driver`、`queue_device` | `virtio_queue_set_addr` |
| `SET_VRING_KICK` 和 `SET_VRING_ENABLE` | `queue_enable` | `virtio_queue_enable` |
| kick eventfd 可读 | 通知寄存器 | `virtio_kick` |

于是磁盘的请求处理（`src/virtio/blk.c`）、virtqueue、镜像文件的读写（`src/block/blockdev.c`）都不用改，链接进另一个可执行文件就行。产物是 `build/vhost-user-blk`，transport 部分是 `src/vhost/user_backend.c`。

### 2. 没有 DRIVER_OK

有一处对应不上。Guest 写 `DRIVER_OK` 告诉设备“全部配置好了，开始工作”，而 vhost-user 的环是一个一个启动的，没有一条表示全部就绪的消息。

后端的做法是：收到 `SET_FEATURES` 就让设备进入 `DRIVER_OK`，每个环等到自己被启动并且启用，才开始处理。

### 3. 不能相信任何地址

后端进程面对两个不可信的来源：

- 描述符里的地址是 Guest 写的。`map_gpa` 要求整个 buffer 落在内存表的同一段里，起点和长度都检查；
- 内存表是 front end 给的。文件比声明的短时，`mmap` 不会报错，访问超出文件末尾的部分才会收到 `SIGBUS`，所以映射之前先用 `fstat` 核对文件长度。

### 4. 运行中换内存表

VMM 的内存布局可能在运行中改变，例如热插拔一条内存。这时 VMM 会重发 `SET_MEM_TABLE`，而环可能正在运行。

运行中的环在启动时就取得了指向旧映射的指针。立刻撤销旧映射，下一次访问就会崩溃。所以旧表的映射留着，等所有环都停下再撤销。两份映射背后是同一个文件，内容始终一致。

### 5. 出错时让每个环都报错

环里出现非法内容时，后端写 `SET_VRING_ERR` 给的 eventfd。设备出错之后所有环都停止处理，所以要给每个环都写一次。

只写出错的那一个会造成死锁：VMM 可能正在停另一个环，等着它的请求做完，而这些请求已经不会有人处理了。

## 五、后端崩溃之后

### 1. VMM 怎么知道

进程无论怎么退出，内核都会关闭它的 socket，VMM 这一头变得可读（`EPOLLRDHUP`）。VMM 把 socket 登记在 I/O 线程的 epoll 里，只关心这个事件，平时的回复由发消息的线程自己读。

看到断开之后，VMM：

1. 打印后端的 socket 路径、进程号和未完成的请求数。进程号来自 `SO_PEERCRED`，连接建立时就记下了，这时进程已经不在，事后查不到；
2. 把设备置为 `DEVICE_NEEDS_RESET`，发配置变更通知；
3. 之后驱动重新协商时，拒绝 `FEATURES_OK`。

VM 和其他设备继续运行。这正是把设备放进独立进程想要的结果。

### 2. 为什么不重新连接

看起来后端重启之后，把同样的消息再发一遍就能恢复。问题在于已经取走但没完成的请求：

- 后端可以乱序完成请求。`used.idx` 只说明完成了几个，不能说明是哪几个；
- “取走了哪些”只记在已经消失的后端进程里。

重新执行全部未知状态的请求也不安全。例如一个写请求其实已经完成，Guest 看到之后又往同一位置写了新数据，再执行一次旧的写就会覆盖新数据。

协议的 inflight 机制解决这个问题：后端把每个请求的状态记在一块双方共享的内存里，后端死了，记录还在。它需要后端在处理每个请求时按严格的次序更新记录，本实现没有做，所以断开之后不重连。

### 3. Guest 里会看到什么

Linux 的 virtio_blk 驱动不处理 `DEVICE_NEEDS_RESET`，也没有给请求设超时。后端崩溃时正在等 I/O 的 Guest 进程会一直等下去，处于不可中断的睡眠状态。Guest 重启后，磁盘驱动初始化失败，这块盘不再出现。

## 六、最反直觉的地方

### 1. 换了进程，速度却差不多

多了一个进程，直觉上会多出进程切换和数据复制。实际上数据路径和设备在 VMM 里时一样长：

| 步骤 | 设备在 VMM 里 | 设备在后端进程里 |
|---|---|---|
| Guest 通知设备 | KVM 写 eventfd，唤醒 I/O 线程 | KVM 写同一个 eventfd，唤醒后端的线程 |
| 读写请求和数据 | 直接访问 Guest 内存 | 直接访问同一块内存 |
| 通知 Guest | 写 irqfd | 写同一个 irqfd |

内核唤醒的是哪个进程的线程，对这条路径没有影响。socket 只在配置时用到。

能看出区别的是 CPU 时间记在谁头上：设备在 VMM 里时，VMM 的 `io` 线程随请求数累积 CPU 时间；换成后端进程之后，这部分时间出现在后端进程里，`io` 线程几乎是 0。

### 2. 隔离是单向的

后端崩溃不影响 VM，但后端拥有全部 Guest 内存的读写权。后端有漏洞被攻破，Guest 的内存就完全暴露。

得到的隔离是保护 Host 和其他部分：后端进程拿不到 `/dev/kvm`，拿不到其他设备的后端，可以单独限制它能访问哪些文件、能用哪些系统调用。

### 3. 两头都是自己写的，互相测说明不了问题

front end 和 back end 用同一份头文件。如果把某个编号抄错了，两头会一起错，互相通信仍然正常。通过互测只能证明两边一致，不能证明符合协议。

## 七、为什么现有验证足够

### 1. 独立的对照

| 组合 | 证明什么 |
|---|---|
| 本 VMM 对 qemu-storage-daemon | front end 符合协议 |
| QEMU 对 `build/vhost-user-blk` | back end 符合协议 |
| 本 VMM 对 `build/vhost-user-blk` | 两者配合 |

单元测试同样避开了共用定义：`tests/unit/vhost_user_wire.h` 按协议文档另写了一份编号和布局，扮演对端时用它收发原始字节。

### 2. 单元测试：次序和边界

`vhost_user_test` 让一个线程扮演后端，把收到的消息记成日志，直接断言次序。停环的用例里，后端会拖一会儿才完成请求，所以 VMM 如果不等，日志里“停止”就会出现在“完成”之前。

`vhost_user_backend_test` 让 GPA、VMM 地址、文件偏移三者互不相同。如果测试里三者恰好相等，换算写错了也看不出来。

协议实现不依赖磁盘这一点，由另一个设备类型来证明：测试用一个自己提供配置空间的 virtio-fs 走同一份代码。

### 3. e2e

| 要证明的事 | 判据 |
|---|---|
| 数据正确 | Guest 写随机数据，Host 直接核对镜像文件；重启后 Guest 再读一遍 |
| 不经过 VMM | VMM 自己发出的 MSI-X 消息数是 0，而 Guest 数到了几千次完成中断；`irqfd=off` 时两者相等，说明这个计数确实在数 |
| 停环等待在途请求 | 后端限速，重启那一刻一定有请求没做完；日志记下等了几个，重启后数据正确 |
| 崩溃只影响一块盘 | `kill -9` 之后报错里有 socket 和 pid，另一块盘照常写入，VM 正常重启 |

`tests/mutants/vhost-user-blk.py` 逐个破坏实现，例如停环时不等、KICK 先于参数发出、内存表的偏移写成 0、只给一个环报错，每一处破坏都让至少一个测试失败。

### 4. 自己动手

起后端，再起 VMM：

```sh
truncate -s 64M disk.img
./build/vhost-user-blk --verbose --socket-path=/tmp/disk.sock --blk-file=disk.img --num-queues=2 &

./build/vmm --mode linux --smp 2 --mem 512M --mem-backend memfd \
    --device virtio-blk-pci,vhost-user=/tmp/disk.sock \
    --initrd build/initramfs.cpio.gz <vmlinux>
```

然后观察：

- 后端的日志：内存表有几段，每个环何时开始、停在哪个下标；
- `grep memfd /proc/$(pgrep vhost-user-blk)/maps`：Guest 的内存出现在另一个进程的地址空间里；
- Guest 里 `dd if=/dev/vda of=/dev/null bs=4k iflag=direct`，Host 上看 `top -H`：忙的是 `vhost-user-blk` 进程；
- Guest 里执行 `reboot -f`，看后端日志里环停止又启动；
- `kill -9` 后端，看 VMM 的报错，再确认 Guest 的 shell 还能用。

同一个后端可以给 QEMU 用：

```sh
qemu-system-x86_64 -accel kvm -cpu host -smp 2 -m 512 -nographic \
    -object memory-backend-memfd,id=m,size=512M,share=on -machine q35,memory-backend=m \
    -chardev socket,id=c,path=/tmp/disk.sock -device vhost-user-blk-pci,chardev=c,num-queues=2 \
    -kernel <bzImage> -initrd build/initramfs.cpio.gz -append "console=ttyS0"
```

反过来，让 qemu-storage-daemon 给本 VMM 提供磁盘：

```sh
qemu-storage-daemon --blockdev driver=file,node-name=f,filename=disk.img \
    --export type=vhost-user-blk,id=e,node-name=f,addr.type=unix,addr.path=/tmp/disk.sock,writable=on,num-queues=2
```

判断一个后端停环时等不等在途请求：给它限速，让 Guest 发出几个请求后立刻复位设备，看 `GET_VRING_BASE` 的回复是在 `used.idx` 追上 `avail.idx` 之前还是之后到达。

## 参考资料

- QEMU `docs/interop/vhost-user.rst`：Message Specification、Ring states、Multiple queue support、Inflight I/O tracking、`VHOST_USER_PROTOCOL_F_REPLY_ACK`、Backend program conventions
- OASIS VirtIO Specification：Device Status Field、Virtqueues、Block Device 一章
- `include/uapi/linux/vhost_types.h`：`struct vhost_vring_state`、`struct vhost_vring_addr`
- `include/uapi/linux/virtio_blk.h`：`struct virtio_blk_config`
- Linux `drivers/block/virtio_blk.c`：驱动的初始化和请求处理
- QEMU `subprojects/libvhost-user/libvhost-user.c`、`util/vhost-user-server.c`、`hw/block/vhost-user-blk.c`：两端的另一份实现
- `unix(7)`：`SCM_RIGHTS`、`SO_PEERCRED`；`memfd_create(2)`、`eventfd(2)`
