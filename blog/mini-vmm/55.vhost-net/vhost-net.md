# vhost-net

一台 4 个 CPU 的虚拟机，网卡已经有 4 对队列，有四条连接同时接收数据。按理说收包已经并行，可是四个 CPU 都没有用满，速度也上不去。

在 host 上用 `top -H` （以线程为单位显示 CPU 使用情况）查看虚拟机监控程序（VMM）的各个线程：

```text
   %CPU COMMAND
   99.6 io
   29.3 vcpu0
   28.3 vcpu2
   28.0 vcpu3
   23.6 vcpu1
```

`io` 是 VMM 的 I/O 线程，它占满了一个 CPU，四个 vCPU 都在等它。再用 `strace` 统计它的系统调用，几乎全是 `read`、`write` 这一类搬运数据的调用。

**这个线程既不解析包，也不修改包，为什么会成为瓶颈？** 本章从这个现象出发，回答四个问题：

1. I/O 线程的时间花在哪里？
2. 这份工作能不能交给 host 内核？
3. 交出去时，VMM 要告诉内核什么？
4. 哪些工作不能交出去？



## 一、I/O 线程的时间花在哪里

guest 要收一个网络帧，数据要从 TAP 到达 guest 内存。**TAP** 是 host 内核提供的虚拟网卡，一端接入 host 网络栈，另一端是 VMM 打开的一个 fd。guest 内存里有一条 RX 队列，里面是驱动准备好的空 buffer。

VMM 的 I/O 线程负责中间这一段：

![用户态后端：I/O 线程每收一个帧都要进出一次内核](./assets/images/scheme-user.svg)

看一看每一步发生在哪里：

- **数据的来源**（TAP）在内核里。
- **中断的去处**（KVM）也在内核里。
- 只有“把帧放进队列”这一步在用户态。

为了这一步，I/O 线程要不断进出内核，由此产生三种开销：

| 开销 | 原因 |
| --- | --- |
| 系统调用 | TAP 的 fd 一次 `read` 只能取一个帧，收多少帧就要调用多少次 |
| 多一次复制 | `read` 之前不知道下一个帧有多长，难以预先挑好 guest 的 buffer，所以常见的做法是先读进 VMM 自己的缓冲，再复制到 guest |
| 等待调度 | 空闲之后来了新的帧，要先唤醒 I/O 线程，等它回到用户态，才能开始处理 |

前两种开销限制吞吐量，第三种增加延迟。

另外，这里只有一个 I/O 线程，它要处理全部四对队列。这不是用户态后端固有的限制，VMM 也可以使用多个 I/O 线程，但每个线程仍然有上面三种开销。



## 二、谁都可以处理队列

virtio 的队列只是 guest 内存里的几个数组。怎样取出 buffer、怎样归还、什么时候发通知，规则都写在 virtio 规范里。**只要能访问这段内存，并且遵守规则，谁来处理都可以**，guest 分辨不出来。

所以“由谁处理队列”是一个可以自由选择的问题。下面三种方案从 I/O 线程出发，依次减少它的开销。



### 方案一：I/O 线程批量提交系统调用

处理队列的仍然是 I/O 线程，但它把多次读写合成一批，一次提交给内核，例如使用 `io_uring`。

**解决了一部分系统调用开销**：每个帧平均不到一次。

**问题是跨越内核和用户态的往返还在**。数据和通知的两端都在内核里，I/O 线程仍然要被唤醒，回到用户态放好数据，再进入内核发通知。



### 方案二：内核线程处理队列

既然两端都在内核里，就把中间这一步也放进内核。host 内核里有一个线程，它按照 virtio 的规则读写 guest 的队列，直接从 TAP 取帧。这就是 **vhost-net**，这个线程叫作 vhost 线程：

![vhost-net：处理队列的线程在内核里，收发不再跨越边界](./assets/images/scheme-kernel.svg)

**解决了三种开销**：

- 从 TAP 取帧是内核里的函数调用，不需要系统调用，而且可以一次取出一批。
- vhost 线程能先看到下一个帧的长度，再挑选 guest 的 buffer，所以只复制一次。
- 唤醒之后直接开始处理，不需要先回到用户态。

**剩下的开销是 host 的网络协议栈**。帧在到达 TAP 之前，仍然要经过 host 的协议栈和网桥。对大多数虚拟机来说这是优点：防火墙、网桥、抓包这些 host 的功能都能照常使用。

> [!note]
> Linux vhost-net 早在 2011 年就引入过实验性的 TX 零拷贝支持。但是，这会产生一个新的问题：**什么时候才能把 descriptor 归还给 Guest？** 这就引入了更复杂的引用计数、页面管理和异步完成机制，所以它曾经默认开启过几年，后来才改回默认关闭。




### 方案三：另一个用户态进程直接控制物理网卡

如果连 host 协议栈的开销也不能接受，就由一个专门的用户态进程直接控制物理网卡，同时处理虚拟机的队列。它不等待中断，而是在独占的 CPU 上不停检查有没有新的帧，这种方式叫作轮询：

![另一个用户态进程直接控制物理网卡，收发不经过内核](./assets/images/scheme-bypass.svg)

**解决了协议栈开销**，也没有唤醒的延迟。

**代价是独占资源**：没有流量时，轮询的 CPU 也是占满的；物理网卡交给这个进程之后，host 的防火墙、网桥和抓包工具都看不到这些帧，需要的功能要由这个进程自己实现。



### 三种方案对比

| | I/O 线程批量提交 | vhost-net | 用户态交换进程 |
| --- | --- | --- | --- |
| 谁处理队列 | VMM | host 内核线程 | 另一个进程 |
| 每批帧的往返 | 有 | 没有 | 没有 |
| host 的网络功能 | 可用 | 可用 | 不可用 |
| 空闲时占用 CPU | 不占用 | 不占用 | 占满 |
| 适合 | 功能优先，流量不大 | 一般的虚拟机 | 专门处理网络流量的机器 |

本章讲方案二。



## 三、VMM 要告诉内核什么

vhost 线程要代替 I/O 线程，就需要知道 I/O 线程所知道的事情。逐个列出它工作时会遇到的问题，就得到了要交接的内容：

![vhost 线程工作所需的五样东西，都由 VMM 在开始时交给它](./assets/images/handover.svg)

驱动启动网卡时，VMM 把这五样东西交给 vhost，之后就不再参与收发。



### 内存表：为什么内核可以放心使用 guest 给的地址

队列里的每个 buffer 都有一个地址，它由 guest 填写，是 GPA。内核线程要按照这个地址写数据，而 guest 可以填任何值。如果 guest 填了一个恶意的地址，会不会让内核写坏别的数据？

不会。VMM 交给 vhost 一张**内存表**，说明哪一段 GPA 对应 VMM 的哪一段虚拟地址。vhost 只使用能在表里查到的地址：

![guest 写的地址经内存表翻译，表里没有的地址被拒绝](./assets/images/memtable.svg)

这里有两层保护：

- **表里只有 guest 的内存。** 查不到的地址会被拒绝，所以 guest 碰不到 VMM 的代码和数据。
- **查到的结果是 VMM 的虚拟地址。** vhost 线程在 VMM 的地址空间里访问它，所以即使 VMM 给了一张错误的表，vhost 能访问的也只有这个 VMM 进程自己的内存。



### 两个 eventfd：vhost 和 KVM 为什么不需要认识对方

guest 放好 buffer 之后要通知 vhost，vhost 处理完又要向 guest 发中断。这两件事都要经过 KVM，但是 vhost 不调用 KVM 的任何接口。

连接它们的是 **eventfd**，内核里的一个计数器，一方写入，另一方就被唤醒：

- **kick**：guest 写网卡的通知寄存器时，KVM 写这个 eventfd，vhost 线程被唤醒。
- **call**：vhost 处理完一批帧后写这个 eventfd，KVM 向 guest 注入中断。

VMM 创建两个 eventfd，一端交给 KVM，另一端交给 vhost。双方都只看到一个 eventfd，不知道另一端是谁，所以 vhost 也可以用在不使用 KVM 的虚拟机上。

> [!question] VMM 不参与收发，那么它退出时会怎样？
>
> vhost 实例是 VMM 打开的一个 fd。VMM 不论怎样退出，内核都会关闭这个 fd，同时停止对应的 vhost 线程。



## 四、什么留在 VMM

网卡的工作可以分成两类：

| | 数据面 | 控制面 |
| --- | --- | --- |
| 内容 | 收发每一个帧 | 复位、协商功能、修改 MAC 地址、改变队列数量 |
| 频率 | 每秒可能有几十万次 | 启动时几次，之后很少 |
| 逻辑 | 简单，固定 | 复杂，随功能增加 |
| 由谁处理 | vhost 线程 | VMM |

只有数据面值得放进内核。控制命令快一毫秒没有意义，而它的代码更多，还要解析 guest 给的内容。内核里的代码出错会影响整台机器，所以留在外面更安全。

这种划分也决定了 vhost-net 不是一个完整的网卡。guest 看到的 PCI 设备、寄存器和控制队列全部由 VMM 提供，vhost 只处理收发队列。



### 划分带来的问题：VMM 看不到帧

有些设置要对每一个帧生效。例如 guest 告诉网卡“只接收发给这个 MAC 地址的帧”。I/O 线程处理收发时，每收到一个帧就检查一次。现在帧不经过 VMM，vhost 也不检查 MAC 地址，这条规则由谁执行？

解决办法是把规则交给数据经过的另一个位置。TAP 自己有一个 MAC 地址过滤器，VMM 收到 guest 的命令之后，把规则设置到 TAP 上，不符合的帧在进入队列之前就被丢弃。

这是数据面和控制面分离之后的普遍做法：**控制面不再处理每一个数据，而是把决定变成规则，安装到数据面上。**



### 修改设置时的次序

规则变化时，还有一批帧在路上。例如 guest 要求“不再接收大于 MTU 的合并帧”，这时 TAP 的队列里可能已经排着几个这样的帧。I/O 线程可以逐个检查，把它们挑出来；vhost 不检查，会原样放进 guest 的队列。

所以 VMM 要按下面的次序修改：

1. 停止 vhost 接收。
2. 修改 TAP 的设置。
3. 清空 TAP 里排队的旧帧。
4. 恢复接收。

代价是丢失几个帧，换来的保证是：命令完成之后，guest 不会再收到不符合新设置的帧。



## 五、怎样安全地停下来

guest 卸载 virtio_net 驱动，此时 guest 内核需要收回队列和 buffer 占用的内存，用来存放别的数据。

如果这时 vhost 线程还在运行，它会继续把收到的帧写进原来的 buffer。那里现在可能是另一个 guest 程序的数据，或者是 guest 内核的 page cache，结果是 guest 内存被随机破坏，而且错误出现的位置和网卡毫无关系，很难查找。

所以驱动在收回内存之前，要先**复位**网卡，也就是要求网卡停止工作，不再使用这些内存。网卡答复“复位完成”，驱动才能动手收回。

没有 vhost 时，这很容易做到：收发和复位都由 VMM 自己的代码处理，用一把锁就能保证先后。有了 vhost，收到复位命令的是 VMM，正在写内存的却是 vhost 线程。VMM 必须先确认 vhost 线程已经停下，才能答复驱动。

因此，**停止不能只是一个请求，必须能够确认，或者说，这里有一个同步点**。vhost 的接口保证了这一点：VMM 摘下 TAP 时，这个操作要等 vhost 线程做完手上的工作才返回。

![复位时必须先等 vhost 停下，再告诉驱动复位完成](./assets/images/stop.svg)

摘下 TAP 也可以只是临时暂停。vhost 停下时会记住处理到了队列的哪个位置，再次接上 TAP 就从那里继续。

`virtqueue` 的数据在 Guest 内存中，但 vhost 处理队列的进度，还记录在 Host 内核中。虚拟机迁移时，Guest 内存可以复制到目标机器，所以 `avail.idx`、descriptor table 和 ring 中的数据都可以跟着迁移。但 vhost 的位置也要迁移。所以 VMM 把这个位置读出来，连同 guest 内存一起交给目标机器，由那里的 vhost 接着处理。



## 六、什么时候会变快

换成 vhost-net 不一定提高速度。它减少的是**系统调用、一次接收复制和线程切换**，并且让每对队列有自己的线程。只有瓶颈正好在这些地方，才能看到效果：

![选择一种负载，看包在哪里堆积，是谁慢](./assets/html/where-stuck.html)

图中红色标出两处：包堆在哪里，是谁慢。**整条路的速度由最慢的一站决定**，vhost-net 改变的只有中间这一站：

- 慢的是中间这一站，换成 vhost-net 就会变快，直到另一站成为最慢的。
- 慢的是 guest 程序，中间这一站再快，也只是让包更早地开始排队。

图中紫色的点是中断。后端不为每个包都发一次中断：它一直取包，直到 TAP 空了，或者已经取够一批，才发一次。

判断方法和开头一样：在 host 上用 `top -H` 查看哪个线程占满了一个 CPU。如果是 I/O 线程，换成 vhost-net 会有帮助；如果是 vCPU，就没有帮助。



### 为什么有时反而变慢

guest 处理得慢时，换成 vhost-net 不只是没有提高，有时速度还会下降。原因在于通知的次数。

中断和 kick 都有固定的开销，和这一次通知包含多少个帧无关，所以每次通知包含的帧越多越划算。帧能不能攒成一批，取决于后端处理得有多快：

- **I/O 线程很忙时**，它处理其他队列的这段时间里，新的帧在 TAP 里排队。等它回来，就能一次取出好几个，只发一次中断。
- **vhost 线程很空闲时**，每来一个帧就立即处理，立即发中断。guest 收到一个帧，就回复一个 ACK，这又是一次 kick。

于是后端越快，每一批就越小，guest 花在通知上的时间就越多。如果 guest 本来就是瓶颈，总的速度就会下降。在虚拟机里再运行虚拟机时（嵌套虚拟化，WSL2 就是这种情况），每次通知的开销更大，这个现象也更明显。

这是批处理系统的普遍规律：**立即处理能减少等待，攒成一批能减少总开销，两者不能同时做到最好。** 物理网卡为此提供了中断合并功能，让用户决定最多等待多久，virtio-net 后来也加入了这个功能。



## 七、整体结构

![数据面走内核里的 vhost 线程，控制面留在 VMM](./assets/images/model.svg)

| 问题 | 做法 |
| --- | --- |
| 数据的两端都在内核里 | 处理队列的线程也放进内核 |
| 内核不知道队列和内存在哪里 | VMM 在启动时交给它 |
| guest 可能给出错误的地址 | 只使用内存表里能查到的地址 |
| 通知要经过 KVM | 用 eventfd 连接，双方不需要认识对方 |
| 逐帧检查没有了执行者 | 把规则安装到 TAP 上 |
| 内存收回之前必须停下 | 停止操作等工作做完才返回 |

> **核心规则只有一条：VMM 决定怎样收发，内核负责收发。**



## 八、本质复杂度和历史包袱

| 本质的：换个设计也存在 | 历史的：重新设计可以避免 |
| --- | --- |
| 处理者要知道队列、内存和通知的位置 | 一个 vhost-net 实例固定只有一对队列 |
| guest 给的地址必须检查 | vhost 线程算在谁的头上，前后改过几次 |
| 停止必须能够确认 | |
| 修改设置时要处理路上的帧 | |

**一个实例只有一对队列**，是因为 vhost-net 出现时，virtio-net 还没有多队列。后来增加多队列时，没有修改 vhost-net 的接口，而是为每对队列打开一个实例，所以 4 对队列的网卡要打开 4 次，把同一张内存表交 4 遍。

**vhost 线程算在谁的头上**，指它用掉的 CPU 时间由谁承担。它在内核里运行，做的却是某一台虚拟机的工作，所以应该由这台虚拟机承担：

| 做法 | 效果 |
| --- | --- |
| 所有 vhost 共用内核的工作队列 | 分不清哪台虚拟机用了多少 CPU |
| 内核为每个实例创建一个线程，再放进 VMM 所在的 cgroup | CPU 时间算对了。但是线程由内核创建，不计入 VMM 的线程数量，管理员对 VMM 设置的线程数上限管不到它 |
| vhost 线程成为 VMM 进程的一个线程 | CPU 时间和线程数量都算在 VMM 头上。但是它不再单独出现在进程列表里，依赖旧行为的管理工具会受影响：以前 `vhost-1234` 在进程列表里单独占一项，现在要在 VMM 的线程列表里才能看到 |

现在的内核默认采用最后一种，同时保留了第二种供选择，因为两种行为都已经有程序依赖。这也说明了一条设计原则：**代替别人工作的线程，从一开始就应该归属于委托它的一方。**



## 九、如果今天重新设计

vhost-net 出现的时候，用户态批量提交系统调用的 io_uring 还不存在，直接支持 virtio 队列的物理网卡也很少见。今天“谁来处理队列”有了更多的选择：

| 谁处理队列 | 优点 | 代价 |
| --- | --- | --- |
| VMM，使用 io_uring | 不需要在内核里增加处理 guest 数据的代码 | 仍然有内核和用户态之间的往返 |
| 内核线程（vhost-net） | 能使用 host 的网络功能，空闲时不占用 CPU | 内核里多了一段处理 guest 数据的代码 |
| 另一个用户态进程（vhost-user） | 绕过协议栈，可以独立升级和重启 | 通常独占 CPU 和物理网卡 |
| 物理网卡（vDPA） | host 的 CPU 不参与收发 | 需要特定的硬件，迁移更困难 |

它们要交接的内容几乎相同：队列在哪里、内存怎样翻译、两个方向怎样通知、怎样停下。所以 vhost-user 和 vDPA 都沿用了 vhost 的这套接口。**vhost 留下来的不只是一个内核线程，还有一份“把队列交给别人”的约定。**

如果只去掉历史包袱，我会做两处修改：

- **vhost 线程从一开始就属于 VMM 进程。**
- **把队列和线程拆开。** 一个实例管理网卡的全部队列，内存表只交一次；用几个线程、每个线程处理哪些队列，由 VMM 决定。

![把队列和线程拆开：一个实例管理全部队列，线程怎样分配由 VMM 决定](./assets/images/split.svg)

拆开之后，VMM 可以按负载选择：流量小时，很多队列共用一个线程；流量大时，一对队列的接收和发送各用一个线程。内核的 vhost-scsi 已经能这样分配线程，vhost-net 还不能。

### 同样的思路在其他系统中

vhost-net 的核心方法是：**数据的两端都在内核里，就不要让它绕道用户态；用户态只决定规则。** 很多系统采用同样的方法：

| 系统 | 用户态决定 | 内核完成 |
| --- | --- | --- |
| vhost-net | 队列和内存在哪里，过滤规则 | TAP 与 guest 之间收发每个帧 |
| `sendfile` | 发送哪个文件，发给哪个 socket | 从文件缓存到 socket 的数据传输 |
| 内核 TLS（kTLS） | 握手，协商密钥 | 加密并发送每一条数据 |
| Open vSwitch | 一条新的流应该转发到哪里 | 按缓存的规则转发之后的包 |

它们也有同样的限制：需要用户态查看或修改数据内容时，数据仍然要交回用户态。



## 十、动手实践

### 准备

开两个终端，都进到 mini-vmm 目录。终端 1 启动虚拟机，之后它就是 **guest**；终端 2 留在 **host**。

测试工具是 iperf3，它在 guest 和 host 之间收发数据，报告速度。guest 用的 BusyBox 系统里没有它，所以用 `--add-program` 把 host 上的 iperf3 放进根文件系统，它需要的动态库会一起打包：

```sh
# 编译 guest 内核，已经有 guest-kernel/vmlinux 时跳过；--src 换成你的 Linux 源码目录
tools/build_guest_kernel.sh --src ~/upstream/src/linux

# 编译 VMM，准备带有 iperf3 的根文件系统
make
tools/build_initramfs.sh build/iperf.cpio.gz --add-program iperf3
```

在终端 2 确认 host 支持 vhost-net，并且当前用户可以读写它：

```sh
ls -l /dev/vhost-net
```

如果没有这个文件，用 `sudo modprobe vhost_net` 加载模块；如果没有权限，用 `sudo setfacl -m u:$USER:rw /dev/vhost-net` 授权。

建一块多队列的 TAP，再启动 iperf3 的服务端（`-D` 让它在后台运行）：

```sh
sudo ip tuntap add dev tap0 mode tap multi_queue user $USER
sudo ip addr add 10.0.2.1/24 dev tap0
sudo ip link set tap0 up
iperf3 -s -D
```



### 1. 找到瓶颈

先用普通的用户态后端，在终端 1 启动虚拟机：

```sh
build/vmm --mode linux --smp 4 --mem 512M --append quiet \
  --netdev tap,id=n0,ifname=tap0,queues=4,vhost=off \
  --device virtio-net-pci,netdev=n0 \
  --initrd build/iperf.cpio.gz guest-kernel/vmlinux
```

下面用 `guest#` 和 `host$` 表示命令在哪一边敲。看到 `[guest ~]#` 以后，给网卡配上地址：

```text
guest# ip link set eth0 up
guest# ip addr add 10.0.2.15/24 dev eth0
```

第一项测试：guest 用 4 条连接（`-P 4`）接收数据（`-R`），持续 3 秒（`-t 3`）。`[SUM]` 那一行是 4 条连接的总和：

```text
guest# iperf3 -c 10.0.2.1 -P 4 -t 3 -R | grep receiver
[SUM]   0.00-3.00   sec  5.44 GBytes  15.6 Gbits/sec                  receiver
```

第二项测试：guest 发送 UDP 小包（`-u`），每个包 64 字节（`-l 64`），不限速度（`-b 0`）：

```text
guest# iperf3 -c 10.0.2.1 -P 4 -t 3 -u -l 64 -b 0 | grep receiver
[SUM]   0.00-3.00   sec  24.7 MBytes  68.9 Mbits/sec  0.104 ms  0/404332 (0%)  receiver
```

第三项测试：让接收在后台运行 60 秒，趁这段时间在 host 上查看各个线程。下面只列出 VMM 的线程和其中三列，按 `q` 退出：

```text
guest# iperf3 -c 10.0.2.1 -P 4 -t 60 -R > /dev/null &
host$  top -H
    PID  %CPU COMMAND
   1715  99.8 io
   1717  28.3 vcpu1
   1719  28.3 vcpu2
   1716  28.0 vcpu0
   1720  27.3 vcpu3
```

`io` 占满了一个 CPU，它就是瓶颈。记下它的 PID，用 `strace` 看它在做什么，等几秒再按 Ctrl-C，就会得到一张统计表：

```text
host$  sudo strace -c -p 1715
% time     seconds  usecs/call     calls    errors syscall
------ ----------- ----------- --------- --------- ----------------
 58.35    0.462237          27     16840      1110 read
 23.66    0.187412          38      4902           writev
 13.48    0.106796          33      3171           write
  3.12    0.024711          33       741           epoll_wait
  1.39    0.011044          22       490           epoll_ctl
```

其中 `read` 是从 TAP 收帧，`writev` 是向 TAP 发帧，`write` 是通知 KVM 注入中断。`strace` 会让被跟踪的线程变慢，所以只看各种调用的比例。



### 2. 换成 vhost-net

先结束测试，等 1 秒再关闭虚拟机。如果测试没有结束就关机，iperf3 的服务端会以为它还在进行，拒绝之后的测试：

```text
guest# killall iperf3
guest# poweroff -f
```

把 `vhost=off` 改成 `vhost=on`，其他参数不变：

```sh
build/vmm --mode linux --smp 4 --mem 512M --append quiet \
  --netdev tap,id=n0,ifname=tap0,queues=4,vhost=on \
  --device virtio-net-pci,netdev=n0 \
  --initrd build/iperf.cpio.gz guest-kernel/vmlinux
```

重复同样的测试：

```text
guest# ip link set eth0 up
guest# ip addr add 10.0.2.15/24 dev eth0
guest# iperf3 -c 10.0.2.1 -P 4 -t 3 -R | grep receiver
[SUM]   0.00-3.00   sec  9.38 GBytes  26.8 Gbits/sec                  receiver
guest# iperf3 -c 10.0.2.1 -P 4 -t 3 -u -l 64 -b 0 | grep receiver
[SUM]   0.00-3.00   sec   119 MBytes   331 Mbits/sec  0.032 ms  1159/1942712 (0.06%)  receiver
```

两项都提高了，小包提高得更多。再看各个线程：

```text
guest# iperf3 -c 10.0.2.1 -P 4 -t 60 -R > /dev/null &
host$  top -H
    PID  %CPU COMMAND
   1749  99.8 vcpu2
   1746  99.5 vcpu0
   1747  99.5 vcpu1
   1750  99.5 vcpu3
   1743  42.6 vhost-1+
   1744  41.6 vhost-1+
   1741  41.3 vhost-1+
   1742  41.3 vhost-1+
   1745   0.0 io
```

出现了四个 `vhost-` 开头的线程，每对队列一个，`io` 空闲了。现在占满 CPU 的是四个 vCPU，瓶颈转移到了 guest。

再看一次 I/O 线程的系统调用，同样等几秒再按 Ctrl-C。重新启动的虚拟机，`io` 的 PID 也变了：

```text
host$  sudo strace -c -p 1745
strace: Process 1745 attached
strace: Process 1745 detached
```

没有统计表，因为这几秒里 I/O 线程**一次系统调用也没有**，而数据一直在传输。



### 3. 瓶颈在 guest 时没有效果

iperf3 默认每次读取 128 KB。很多普通程序每次只读几 KB，读同样多的数据要多做几十次系统调用，guest 就更容易成为瓶颈。用 `-l 4K` 模拟这种程序：

```text
guest# killall iperf3
guest# iperf3 -c 10.0.2.1 -P 4 -t 3 -R -l 4K | grep receiver
[SUM]   0.00-3.00   sec  6.76 GBytes  19.4 Gbits/sec                  receiver
```

提高的部分大半消失了。用 `vhost=off` 启动虚拟机再测这一项，两者相差不多，有时甚至是 `vhost=off` 更快。

具体数字因机器而异，关注两种后端之间的差别。



### 4. 故意拖慢 I/O 线程

这个实验直接显示哪些工作留在 VMM，哪些已经交给内核。`strace` 可以给系统调用增加延迟，让 I/O 线程每次醒来都多等 0.1 秒。

先从 host ping 虚拟机，记下正常的时间：

```text
host$  ping -c 3 10.0.2.15
64 bytes from 10.0.2.15: icmp_seq=1 ttl=64 time=0.385 ms
64 bytes from 10.0.2.15: icmp_seq=2 ttl=64 time=0.373 ms
64 bytes from 10.0.2.15: icmp_seq=3 ttl=64 time=0.488 ms
```

然后拖慢 I/O 线程。它平时在 `epoll_wait` 里等待，有事情做才返回，所以让每次返回都多等 100000 微秒。`-o /dev/null` 是不显示跟踪的过程：

```text
host$  sudo strace -o /dev/null -e inject=epoll_wait:delay_exit=100000 -p 1745
```

保持它运行，再开一个 host 终端 ping 一次，并在 guest 里把队列改成 1 对：

```text
host$  ping -c 3 10.0.2.15
64 bytes from 10.0.2.15: icmp_seq=1 ttl=64 time=0.661 ms
64 bytes from 10.0.2.15: icmp_seq=2 ttl=64 time=0.587 ms
64 bytes from 10.0.2.15: icmp_seq=3 ttl=64 time=0.656 ms
guest# time ethchan eth0 1
CHANNELS max=4 combined=1
real    0m 0.10s
```

- **ping 没有变慢**，因为收发由 vhost 线程处理，不经过 I/O 线程。
- **修改队列数量变慢了**，因为控制命令仍然由 I/O 线程处理。`ethchan` 是 mini-vmm 自带的小工具，相当于 `ethtool -L`。

这段时间在 guest 终端打字也会有延迟，因为串口同样由 I/O 线程处理。看完之后按 Ctrl-C 结束 `strace`。

用 `vhost=off` 启动虚拟机，重复这一组命令，ping 的时间会变成 200 毫秒左右：收到请求和发出应答，I/O 线程各要醒来一次。



### 5. 用在日常的虚拟机上

vhost-net 是 host 内核的功能，任何 VMM 都可以使用。QEMU 也只需要加上 `vhost=on`。先关闭 mini-vmm 的虚拟机，再用同一块 TAP、同一个 guest 内核启动 QEMU：

```text
guest# poweroff -f
```

```sh
qemu-system-x86_64 -accel kvm -cpu host -smp 4 -m 512M -nographic \
  -netdev tap,id=n0,ifname=tap0,script=,downscript=,queues=4,vhost=on \
  -device virtio-net-pci,netdev=n0,mq=on \
  -kernel guest-kernel/arch/x86/boot/bzImage -initrd build/iperf.cpio.gz -append "console=ttyS0 quiet"
```

在 host 上可以看到同样的四个线程：

```text
host$  ps -eLo pid,tid,comm | grep vhost-
1165358 1165360 vhost-14134
1165358 1165361 vhost-14134
1165358 1165362 vhost-14134
1165358 1165363 vhost-14134
```

用 libvirt 管理的虚拟机，网卡是 virtio 并且 host 支持时，默认就会使用 vhost-net。用上面这条 `ps` 命令检查自己的虚拟机，如果没有看到 `vhost-` 线程，通常是 `/dev/vhost-net` 不存在或者没有权限。

> [!tip] 实际用途
>
> 虚拟机网络慢的时候，先在 host 上用 `top -H` 看哪个线程占满了 CPU：
>
> - VMM 的 I/O 线程占满：换成 vhost-net。
> - 只有一个 `vhost-` 线程占满：增加队列数量。
> - vCPU 占满：瓶颈在 guest 里，修改网卡后端没有帮助。

最后关闭虚拟机，再清理 TAP 和 iperf3 服务端：

```text
guest# poweroff -f
host$  killall iperf3
host$  sudo ip link del tap0
```



## 附录：查得到的细节

### 三个容易混淆的名字

| 名字 | 是什么 |
| --- | --- |
| vhost | host 内核里处理 virtio 队列的公共代码，以及用户态配置它的一组 ioctl |
| vhost-net | 建立在 vhost 上的网络后端，字符设备是 `/dev/vhost-net`，数据的另一端是 TAP |
| vhost-user | 同样的约定，但处理队列的是另一个用户态进程，配置通过 unix socket 而不是 ioctl 传递 |

### 交接用到的 ioctl

每次打开 `/dev/vhost-net` 得到一个实例，其中 0 号队列接收，1 号队列发送，由同一个 vhost 线程处理。网卡的第 k 对队列（k 从 0 开始）对应第 k 个实例。

| ioctl | 作用 |
| --- | --- |
| `VHOST_SET_OWNER` | 把实例绑定到当前进程，创建 vhost 线程 |
| `VHOST_GET_FEATURES`、`VHOST_SET_FEATURES` | 告诉 vhost 驱动协商了哪些会影响队列读写方式的 feature |
| `VHOST_SET_MEM_TABLE` | 内存表 |
| `VHOST_SET_VRING_NUM`、`VHOST_SET_VRING_BASE`、`VHOST_SET_VRING_ADDR` | 队列的长度、起始位置、三个数组的地址 |
| `VHOST_SET_VRING_KICK`、`VHOST_SET_VRING_CALL` | 两个方向的 eventfd |
| `VHOST_SET_VRING_ERR` | 队列内容非法时写的 eventfd |
| `VHOST_NET_SET_BACKEND` | 接上 TAP 队列，开始收发；传入 -1 则停止，返回时保证已经停下 |

队列本身的地址是 VMM 的虚拟地址，由 VMM 翻译好再交给 vhost；buffer 的地址是 GPA，由 vhost 用内存表翻译，因为它们由 guest 在运行中写入，VMM 看不到。

### mini-vmm 的做法

| 项目 | 说明 |
| --- | --- |
| 命令行 | `--netdev tap,...,vhost=on`，默认是 `off` |
| 不能用于 e1000 | vhost 只会处理 virtio 队列，e1000 使用自己的描述符环 |
| 不能和 `packed=on` 一起使用 | vhost-net 没有实现 packed 格式的队列 |
| 收发队列和控制队列 | 逐条决定由谁处理。没有协商多队列时，2 号队列是控制队列；协商了多队列时，它是第 1 对的接收队列。所以每次协商完成后重新决定，复位时全部收回 |
| 减少队列时 | 先停止 vhost 接收，再停用 TAP 队列，因为 vhost 会一次取出一批帧，只停用 TAP 队列挡不住已经取出的帧 |
| MAC 过滤 | TAP 只能精确匹配 8 个地址，放不下时放宽规则，宁可多收，guest 的协议栈会丢弃多余的帧 |
| 中断不能直接交给 KVM 时 | 例如 guest 屏蔽了中断，vhost 改为通知 I/O 线程，由它按照当时的状态处理 |

vhost 线程的名字是 `vhost-` 加上创建它的线程号。线程号按最外层的 PID namespace 计算，在容器或 WSL 里可能和 `ps` 显示的 VMM 进程号不同。它是 VMM 的线程还是单独的内核线程，由 `vhost` 模块的参数 `fork_from_owner_default` 决定。

### 对应的代码

| 内容 | 位置 |
| --- | --- |
| 实例、内存表、交出和收回队列 | `src/vhost/vhost.c`：`vhost_instance_setup`、`vhost_vq_hand_over`、`vhost_call_sync` |
| 接上和摘下 TAP | `src/vhost/net.c`：`start_all`、`set_backend`、`vn_stop` |
| 控制命令和复位 | `src/virtio/net.c`：`set_pairs`、`net_reset` |
| 过滤和清空 TAP | `src/net/netdev.c`：`netdev_rx_drain`；`src/net/tap.c` |
| 内核的收发 | `drivers/vhost/net.c`：`handle_rx`、`handle_tx_copy`、`vhost_net_set_backend` |
| 内核的地址翻译和线程 | `drivers/vhost/vhost.c`：`translate_desc`、`vhost_worker_create` |

### 参考资料

- Linux 头文件 `include/uapi/linux/vhost.h`、`include/uapi/linux/vhost_types.h`：各个 ioctl 和它们的参数。
- Linux 提交 `3a4d5c94e959`（vhost_net: a kernel-level virtio server）：最初的设计，目标是减少收发过程中的系统调用，并且不假设 guest 怎样发出通知。
- Linux 提交 `c23f3445e68e`（vhost: replace vhost_workqueue with per-vhost kthread）、`6e890c5d5021`（vhost: use vhost_tasks for worker threads）和 `7d9896e9f6d0`（vhost: Reintroduce kthread API and add mode selection）：vhost 线程归属的三次变化。
- 本仓库的 `tests/net_iperf.py`：用 iperf3 比较不同后端在各种负载下的吞吐量，“什么时候会变快”一节的对比可以用它重现。
