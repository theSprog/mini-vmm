# vhost-user

mini-vmm 只认识 raw 格式的磁盘镜像，文件里的第 N 个字节就是磁盘上的第 N 个字节。你手里的镜像却常常是 qcow2 格式：它只保存写过的部分，还能存快照。把一个 2 GB 的 qcow2 镜像直接交给 mini-vmm，guest 看到的是这样一块盘：

```text
guest# fdisk -l /dev/vda
Disk /dev/vda: 0 MB, 196608 bytes, 384 sectors
```

mini-vmm 不懂 qcow2，把文件本身的字节当成了磁盘的内容，所以 2 GB 的盘变成了 192 KB。

要支持 qcow2，就得在 mini-vmm 里写一份解析它的代码。QEMU 的这部分代码有一万多行。可是 host 上已经有一个现成的程序 `qemu-storage-daemon`，它能读写 qcow2，也能使用远程磁盘。

**能不能让这个程序直接充当虚拟机的硬盘，而 mini-vmm 不增加任何 qcow2 代码？** 本章从这个问题出发，回答四个问题：

1. 磁盘的工作怎样交给另一个进程，才不会变慢？
2. 另一个进程怎样看到 guest 的内存？
3. 哪些工作还留在 VMM？
4. 那个进程突然退出了，虚拟机会怎样？



## 一、解析 qcow2 的代码放在哪里

先看 guest 怎样读写磁盘。guest 驱动把请求放进 virtio 的**队列**，每个请求说明要读写哪个位置、数据放在哪个 buffer 里。队列和 buffer 都在 guest 内存里。处理者取出请求，读写磁盘文件，再把请求归还给驱动，并发一个中断。

问题是处理者放在哪里。



### 方案一：放进 VMM

VMM 取出请求，在自己的进程里解析 qcow2：

![方案一：qcow2 的代码放进 VMM 进程](./assets/images/scheme-inside.svg)

**解决了功能问题**，guest 能用 qcow2 了。

**留下了两个问题：**

- **一起崩溃。** 镜像文件可能来自别人，请求由 guest 填写，两者都不可信。解析代码出一次错，整台虚拟机就没有了。如果被人利用，对方得到的是 VMM 进程的全部权限。
- **每个 VMM 各写一份。** 下一次需要的可能是远程磁盘，再下一次是高性能的存储程序，每一种都要写进 VMM。



### 方案二：VMM 把请求转发给另一个进程

VMM 仍然从队列里取请求，但不自己处理，而是经过 socket 发给另一个进程，等它答复：

![方案二：VMM 取出请求，经 socket 转发给另一个进程](./assets/images/scheme-forward.svg)

**解决了方案一的两个问题**：另一个进程崩溃，VMM 还在；任何程序只要遵守同样的 socket 协议，就能充当磁盘。网络磁盘协议 NBD 就可以这样用。

**留下的问题是转发的开销**。guest 读一次磁盘，数据要从另一个进程复制进 socket，再从 socket 复制出来；另一个进程要被唤醒，答复到达时 VMM 又要被唤醒一次。



### 方案三：另一个进程直接处理队列

方案二里，VMM 只是中间的一站。队列在 guest 内存里，格式和读写规则都写在 virtio 规范中，**只要能访问这段内存，并且遵守规则，谁来处理都可以**，guest 分辨不出来。那么就让另一个进程自己去取请求：

![方案三：另一个进程直接处理 guest 内存里的队列](./assets/images/scheme-direct.svg)

这就是 **vhost-user**。处理队列的进程叫作**后端**。VMM 和后端之间有一个 unix socket，但它只用来在开始时交接、在结束时停止，请求和数据都不经过它。

**解决了转发的开销**：和方案一相比，没有多出复制，也没有多出唤醒。

**剩下的问题是信任**。后端能读写 guest 的全部内存，VMM 也没有办法强迫它遵守规则。本章后半部分的停止和崩溃都由此而来。



### 三种方案对比

| | 放进 VMM | VMM 转发 | vhost-user |
| --- | --- | --- | --- |
| 谁处理队列 | VMM | VMM | 后端进程 |
| 每个请求多出的开销 | 没有 | 两次复制，两次唤醒 | 没有 |
| 处理代码崩溃时 | 虚拟机一起退出 | 虚拟机还在 | 虚拟机还在 |
| 更换处理程序 | 要修改 VMM | 不用修改 VMM | 不用修改 VMM |
| 后端能看到 | | 发给它的请求 | 全部 guest 内存 |

> [!question] 内核也能处理队列（vhost），为什么不把 qcow2 放进内核？
>
> 内核处理队列，是因为数据的另一端就在内核里，例如网卡。qcow2 的解析放进内核没有这个好处，代码一旦出错，崩溃的却是整台 host。



## 二、后端进程缺什么

后端是一个普通的进程，原本和虚拟机没有任何关系。它要处理队列，缺三样东西：

- 看到 guest 内存，才能读队列、读写 buffer。
- 知道什么时候有新的请求。
- 处理完以后，能让 guest 收到中断。



### 看到 guest 内存：两个进程映射同一个文件

进程之间的内存本来是隔离的。要让两个进程看到同一块内存，这块内存就要属于一个文件，两个进程各自把它映射进来。

**memfd** 是只存在于内存里的文件，没有路径，只有一个 fd。VMM 创建一个 memfd 当作 guest 内存，再把 fd 交给后端：

![两个进程各自映射同一个 memfd，看到同一批物理页](./assets/images/share.svg)

从此以后，后端写进这段内存的数据，guest 立刻就能看到，中间没有复制。

fd 怎样交给另一个进程？把 7 这个数字发过去没有用，因为 fd 的号码只在自己的进程里有意义。unix socket 提供了专门的功能：发送方在消息里附上一个 fd，内核就在接收方的进程里打开同一个文件，给它一个新的号码。**这是 vhost-user 能够成立的关键**，后面的两个通知也用同样的方法传递。



### 同一个字节，三个地址

guest、VMM、后端对同一个字节各有自己的地址。假设 guest 内存有 512 MB，VMM 把它映射在地址 H，后端把它映射在地址 K，那么 guest 眼中的 `0x5000`，在 VMM 里是 `H + 0x5000`，在后端里是 `K + 0x5000`。

后端收到的地址都不是自己的，要先换算。VMM 在交接时给它一张**内存表**，写明每段内存从哪个 guest 物理地址（GPA）开始、在 VMM 里从哪个地址开始、有多长：

![同一个字节有三个地址，后端用内存表互相换算](./assets/images/address.svg)

内存表也是一道检查。请求里的地址由 guest 填写，可以是任何值。后端只接受能在表里查到的地址，否则 guest 填一个错误的地址，就能让后端读写自己进程里的其他数据。

图里有一处奇怪的地方：buffer 用的是 GPA，队列的位置用的却是 VMM 的地址。这没有技术上的必要，只是沿用了内核 vhost 的习惯：内核线程直接在 VMM 的地址空间里工作，VMM 的地址对它来说就是现成的。



### 通知：交出两个 eventfd

guest 提交请求后要通知后端，后端处理完要让 guest 收到中断。这两件事都要经过 KVM，可是后端没有权限操作这台虚拟机的 KVM。

解决方法是 **eventfd**，内核里的一个计数器，一方写入，另一方就被唤醒。每条队列需要两个：

- **kick**：guest 写设备的通知寄存器时，KVM 写这个 eventfd，后端被唤醒。
- **call**：后端写这个 eventfd，KVM 向 guest 注入中断。

![两个 eventfd 在内核里，VMM 创建它们，KVM 和后端用它们互相通知](./assets/images/eventfd.svg)

VMM 做三件事：创建，接到 KVM 上，交给后端。省略错误处理后是这样：

```c
/* 创建两个计数器。得到的是普通的 fd，这时和 KVM、后端都没有关系 */
int kick = eventfd(0, 0);
int call = eventfd(0, 0);

/* 接到 KVM 上。vm 是这台虚拟机的 fd，只有 VMM 持有它 */
struct kvm_ioeventfd in  = { .addr = notify_addr, .fd = kick };
struct kvm_irqfd     out = { .gsi = irq, .fd = call };
ioctl(vm, KVM_IOEVENTFD, &in);     /* guest 写 notify_addr 时，KVM 给 kick 加 1 */
ioctl(vm, KVM_IRQFD, &out);        /* call 被加 1 时，KVM 注入中断 irq */

/* 交给后端。fd 附在 unix socket 的消息里，由内核在后端进程里打开同一个计数器 */
send_fd(sock, SET_VRING_CALL, queue, call);
send_fd(sock, SET_VRING_KICK, queue, kick);
```

后端收下两个 fd，号码和 VMM 里的不同，指向的却是同一个计数器。之后它只需要读一个、写另一个：

```c
int call = recv_fd(sock);
int kick = recv_fd(sock);
uint64_t n, one = 1;

for (;;) {
    read(kick, &n, sizeof(n));         /* 计数是 0 就睡眠，guest 通知后醒来 */
    handle_queue();                    /* 处理队列里的全部请求 */
    write(call, &one, sizeof(one));    /* guest 收到中断 */
}
```

后端始终没有接触 KVM：接线由有权限的 VMM 事先做好，后端拿到的只是两个普通的 fd。接好以后，VMM 也不需要在中间转达。



## 三、交接

VMM 和后端通过一个 unix socket 交谈。两边常常是不同的人写的程序，所以消息的格式由公开的 vhost-user 协议规定，QEMU、DPDK、SPDK 和 mini-vmm 都按它收发。mini-vmm 因此可以直接使用现成的后端，不需要专门为它写代码。

每条消息都是一个 12 字节的头，后面跟着内容，需要交出 fd 时再附带上。例如 VMM 把 guest 内存交给后端：

![一条请求和它的答复：12 字节的头，后面是内容，需要时附带 fd](./assets/images/message.svg)

交接就是按次序发送一串这样的消息：

![VMM 和后端的交接次序：先问能力，再给内存，再给队列，最后启动](./assets/images/handover.svg)

前两步在 VMM 启动时完成，后两步要等 guest 驱动准备好队列。驱动每次重新启动设备，后两步就重做一次。



### 为什么 kick 放在最后

后端拿到 kick 就可以开始处理队列。如果先给 kick，再给 call，后端可能已经做完了几个请求，却不知道该通知谁。所以次序是：先给全部参数，最后才允许开始。

VMM 在启动后还要自己写一次 kick。因为驱动可能在交接完成之前就放好了请求，那时的通知没有人接收。不补这一次，这个请求就一直停在队列里。



### 怎样知道对方做成了

假设后端映射 guest 内存失败。最初的协议里，“设置”类的消息没有回复，VMM 不知道出了错，继续往下走。最后看到的现象是 guest 里磁盘没有反应，完全看不出问题在内存上。

协议后来增加了一个可选功能：VMM 可以要求对方处理完再答复成功或失败。mini-vmm 要求后端必须支持它，并且**每一条设置都等到答复才继续**，这样出错时就知道是哪一步。



## 四、什么留在 VMM

vhost-user 交出去的只是队列。一块 virtio 磁盘还包括队列以外的部分：

| 内容 | 由谁负责 | 理由 |
| --- | --- | --- |
| PCI 设备、寄存器、中断的设置 | VMM | 它们是虚拟机的一部分，和磁盘的内容无关 |
| 复位、协商功能、启动 | VMM | guest 通过寄存器操作，VMM 再告诉后端 |
| 队列数量 | VMM，不超过后端的上限 | 取决于虚拟机有几个 CPU |
| 磁盘的容量、块大小 | 后端 | 只有后端打开了磁盘文件 |
| 处理请求 | 后端 | |

这种划分让同一个后端既能用于 PCI 设备，也能用于其他总线上的 virtio 设备，因为后端完全不知道 guest 看到的是什么设备。



### 为什么不能把后端的功能原样告诉 guest

后端会报告自己支持哪些功能，例如“支持 16 条队列”“允许修改缓存方式”。VMM 不能原样转给 guest：

- 后端说最多 16 条队列，而 VMM 只准备了 2 条。guest 看到 16，就会去找不存在的队列。
- 修改缓存方式，是由 guest 写设备的寄存器实现的。寄存器归 VMM 管，如果 VMM 不会把这次写入转告后端，guest 的修改就没有效果，而 guest 以为已经生效。

所以 guest 最后看到的功能，必须是**后端会做，并且 VMM 也知道怎样配合的**那一部分。



## 五、怎样安全地停下来

guest 卸载磁盘驱动，要收回队列和 buffer 占用的内存。收回之前，驱动先复位设备，也就是要求设备不再使用这些内存。收到“复位完成”的答复，驱动就把内存拿去存放别的数据。

如果这时后端还有一个读请求没有做完，几毫秒后磁盘返回数据，后端把它写进原来的 buffer，就破坏了 guest 的其他数据。

所以 VMM 答复驱动之前，要先让后端停下。协议规定了一条停止消息，后端必须做完手上的全部请求，才能回复它。**这个回复就是同步点**：VMM 收到它，才告诉驱动复位完成。



### 对方不遵守规则怎么办

规则写在协议里，遵守它的却是别人写的程序。有的后端收到停止消息后立刻回复，没有等手上的请求做完，VMM 无法从回复里看出来。

mini-vmm 因此自己再确认一次。队列里有两个计数：驱动一共放进了多少个请求，后端一共归还了多少个。VMM 发送停止消息之前，先等第二个数追上第一个数。两个数都在 guest 内存里，VMM 可以直接看到，不需要相信后端。

这种方法只适用于磁盘，因为磁盘请求总会做完。网卡的接收队列里总有空的 buffer 在等待数据，第二个数永远追不上，只能相信后端的回复。



### 一直等不到呢

后端卡住了但没有退出，VMM 就一直等下去，只在日志里提示。为什么不设一个超时？因为超时之后只能告诉驱动“复位完成”，而后端随时可能醒来继续写。虚拟机停住是看得见的错误，guest 内存被悄悄写坏却很难发现，两者相比，停住更好。



## 六、后端突然退出

后端崩溃或者被杀死时，内核会关闭它的 socket，VMM 立刻就能知道。VMM 报告错误，把这块盘标记为不可用，**虚拟机和其他设备继续运行**。这正是把它放进另一个进程想得到的结果。

正在等待这块盘的 guest 程序会一直等下去，因为它的请求没有人处理了。



### 为什么不能重新启动一个后端，接着做

看上去很容易：队列和 buffer 都在 guest 内存里，并没有随后端消失。新的后端连上来，把同样的参数再交接一次就可以了。

困难在于**从哪里接着做**。已经归还的请求不能再做，没有归还的必须做。磁盘同时处理多个请求，谁先完成就先归还谁，所以归还的次序和放入的次序不同。下面的后端同时处理三个请求，在任意时刻杀掉它，看新的后端会怎样做：

![在任意时刻杀掉后端，比较新后端的两种做法](./assets/html/who-remembers.html)

左边的做法只看归还了几个。它有时正确，有时漏掉一个请求，又把另一个做两遍，取决于被杀的时刻：

- **漏掉的请求**永远没有结果，guest 程序一直等待。
- **做了两遍的请求**更危险。第一遍归还之后，guest 已经把 buffer 拿去做别的事。如果它是写请求，第二遍就把不相干的内容写进了磁盘。

问题的根源是“取走了哪几个，还没有归还”只记在后端自己的内存里，进程没有了，记录也没有了。

解决方法是把记录放在双方共享的一块内存里：后端取走一个请求时记下，归还之后划掉。后端退出时，VMM 还保留着这块内存，把它交给新的后端。这是协议的一个可选功能，叫作 in-flight 记录。

这也是一条普遍的原则：**进程可以随时退出，所以恢复所需要的信息不能只放在这个进程里。**

QEMU 实现了这个功能，SPDK 这样的后端也支持它。两边都支持时，重新启动后端，磁盘就能继续用。但它是可选的，qemu-storage-daemon 就没有实现。

mini-vmm 也没有实现，所以后端退出之后不重新连接，只报告错误。没有记录就重新连接，可能漏掉请求，或者把已经归还的请求再做一遍。



## 七、多了一个进程，会不会更慢

不会。把处理一个请求的每一步列出来，两种情况完全对应：

| 步骤 | VMM 自己处理 | 后端进程处理 |
| --- | --- | --- |
| guest 发出通知 | KVM 写 eventfd，唤醒 VMM 的 I/O 线程 | KVM 写 eventfd，唤醒后端的线程 |
| 读写请求和数据 | 直接访问 guest 内存 | 直接访问同一块内存 |
| 通知 guest | 写 eventfd，KVM 注入中断 | 写 eventfd，KVM 注入中断 |

内核唤醒一个线程的开销，和它属于哪个进程没有关系。变化的只是 CPU 时间记在谁的名下：原来是 VMM 的 `io` 线程，现在是后端进程。

速度由后端自己的实现决定。比较两个后端时要让队列数量相同，否则比较的是队列数量，不是后端。



### 为什么它反而常用来提高速度

因为处理程序可以更换。例如存储程序 SPDK 独占一个 CPU，不停地检查队列里有没有新的请求，这种方式叫作轮询。它不需要被唤醒，guest 提交请求时也不需要通知它，省下了一次从 guest 切换到 KVM 的开销。代价是没有请求时，这个 CPU 也是占满的。

这种程序只适合专门的存储机器，不应该成为每个 VMM 的一部分。有了 vhost-user，需要它的人换一个后端就可以了。



## 八、整体结构

![VMM 提供 PCI 设备，后端处理请求；两者共享 guest 内存，通知经过 KVM](./assets/images/model.svg)

| 问题 | 做法 |
| --- | --- |
| 处理代码不想放进 VMM | 交给另一个进程，它直接处理队列 |
| 另一个进程看不到 guest 内存 | guest 内存放在 memfd 里，把 fd 传过去 |
| 同一个字节在各处的地址不同 | 内存表，同时用来检查地址 |
| 后端不能操作 KVM | 给它两个已经接到 KVM 的 eventfd |
| 不知道对方有没有做成 | 每条设置都要求答复 |
| 内存收回之前必须停下 | 后端做完手上的请求才回复停止消息 |
| 后端随时可能退出 | 未完成的请求记在共享内存里 |

> **核心规则只有一条：VMM 决定 guest 看到什么设备，后端决定请求怎样完成。**



## 九、本质复杂度和历史包袱

| 本质的：换个设计也存在 | 历史的：重新设计可以避免 |
| --- | --- |
| 内存必须能被两个进程共享 | 队列的位置用 VMM 的地址表示 |
| 地址要换算，也要检查 | 设置类的消息默认没有回复 |
| 停止必须能够确认 | 协议的版本协商借用了设备功能的编号 |
| 未完成的请求必须有记录 | 一条消息最多描述 8 段内存 |

历史包袱大多来自同一个原因：vhost-user 是把内核 vhost 的接口逐条改成消息得到的。

**队列的位置用 VMM 的地址**，对内核 vhost 来说很合适，因为不需要换算。换成另一个进程以后，这个地址不再能直接使用，接口却保留了下来，于是内存表要多一列，后端要多换算一种地址。

**设置没有回复**，也是改写时丢失的。原来的接口是系统调用，返回值就说明了成功还是失败。改成消息之后没有了返回值，两年以后才用可选功能补上。

**版本协商借用设备功能的编号**，是因为最初没有考虑以后怎样扩展。等到需要增加新消息时，已经有了不认识新消息的程序，只好在设备功能里挑一个没有人使用的编号，用来表示“我支持扩展”。这个编号只在 VMM 和后端之间使用，不能让 guest 看到。

这说明了一条设计原则：**把一个接口搬到新的环境时，原来由环境免费提供的东西，例如返回值和共享的地址空间，都要重新设计。**



## 十、如果今天重新设计

我会保留共享内存、两个 eventfd 和直接处理队列，做三处修改：

- **所有地址都用 GPA。** 内存表少一列，后端只换算一种地址。
- **每条消息都有回复。** 不需要协商，也不会有默默失败的设置。
- **in-flight 记录是必需的，而不是可选的。** 后端放在独立的进程里，就是因为它可能崩溃，所以崩溃后怎样继续，应该是基本功能。

另一个更大的问题是**把界线划在哪里**。vhost-user 交出去的是队列，所以只能用于 virtio 设备。近年出现的 vfio-user 交出去的是整个 PCI 设备，寄存器也由后端处理：

| | 界线划在 | 优点 | 代价 |
| --- | --- | --- | --- |
| vhost-user | 队列 | 后端简单，不需要了解 PCI | 只能用于 virtio 设备 |
| vfio-user | 整个 PCI 设备 | 任何设备都可以，例如 NVMe | 后端要自己模拟寄存器、复位和中断设置 |

界线越靠外，能用的设备越多，每个后端要重复实现的内容也越多。



### 隔离是单向的

后端崩溃影响不到虚拟机，host 也可以严格限制后端能打开哪些文件。但反过来，**后端能读写 guest 的全部内存**，一个被攻破的后端可以读走 guest 里的密码。

vhost-user 保护的是 host 和 VMM，不是 guest。要保护 guest，就只能让后端看到正在使用的那几个 buffer，这需要虚拟 IOMMU 在运行中不断告诉后端哪些地址可以访问，或者多复制一次，两种方法都有开销。



### 同样的思路在其他系统中

vhost-user 的核心方法是：**数据放在共享内存里，socket 只用来传递 fd 和少量的控制消息。** 两个不互相信任的进程要交换大量数据时，常常采用这种方法：

| 系统 | 共享的内容 | socket 里传递的内容 |
| --- | --- | --- |
| vhost-user | guest 内存 | memfd、eventfd、队列的位置 |
| Wayland（Linux 桌面） | 窗口的画面 | 画面所在内存的 fd，“画面已更新” |
| PipeWire（Linux 音频和视频） | 声音和图像的数据 | 数据所在内存的 fd，格式 |



## 十一、动手实践

### 准备

开两个终端，都进到 mini-vmm 目录。终端 1 启动虚拟机，之后它就是 **guest**；终端 2 留在 **host**。

需要 QEMU 附带的 `qemu-storage-daemon` 和 `qemu-img`，以及磁盘测速工具 fio。用 `--add-program` 把 host 上的 fio 放进 guest 的根文件系统：

```sh
# 编译 guest 内核，已经有 guest-kernel/vmlinux 时跳过；--src 换成你的 Linux 源码目录
tools/build_guest_kernel.sh --src ~/upstream/src/linux

# 编译 VMM 和后端，准备带有 fio 的根文件系统
make
tools/build_initramfs.sh build/fio.cpio.gz --add-program fio

# 创建一个 2 GB 的 qcow2 镜像
qemu-img create -f qcow2 build/disk.qcow2 2G
```



### 1. 让现成的程序充当硬盘

先看没有后端时的样子，把 qcow2 镜像直接交给 mini-vmm：

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --drive id=d0,file=build/disk.qcow2 \
  --device virtio-blk-pci,drive=d0 \
  --initrd build/fio.cpio.gz guest-kernel/vmlinux
```

下面用 `guest#` 和 `host$` 表示命令在哪一边敲，输出较长时只列出有关的几行。

```text
guest# fdisk -l /dev/vda
Disk /dev/vda: 0 MB, 196608 bytes, 384 sectors
guest# hexdump -C -n 4 /dev/vda
00000000  51 46 49 fb                                       |QFI.|
guest# poweroff -f
```

开头的 `QFI` 是 qcow2 文件的标记，guest 看到的是文件本身，不是里面的磁盘。

现在请 `qemu-storage-daemon` 来当硬盘。`--blockdev` 打开镜像，`--export` 把它以 vhost-user 的方式提供出来，`--daemonize` 让它在后台运行：

```text
host$  qemu-storage-daemon --daemonize --blockdev qcow2,node-name=disk,file.driver=file,file.filename=build/disk.qcow2 --export vhost-user-blk,id=e,node-name=disk,addr.type=unix,addr.path=build/disk.sock,writable=on
```

启动虚拟机，只需要把 socket 的路径告诉它。`--mem-backend memfd` 让 guest 内存可以共享：

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --mem-backend memfd \
  --device virtio-blk-pci,vhost-user=build/disk.sock \
  --initrd build/fio.cpio.gz guest-kernel/vmlinux
```

这次 guest 看到了 2 GB 的盘。格式化，再写一个文件：

```text
guest# fdisk -l /dev/vda
Disk /dev/vda: 2048 MB, 2147483648 bytes, 4194304 sectors
guest# mkfs.ext2 /dev/vda
guest# mkdir /disk
guest# mount /dev/vda /disk
guest# echo important > /disk/note
guest# sync
```

mini-vmm 仍然一点也不懂 qcow2，但是这里却把 `disk.qcow2` 用起来了。



### 2. 找到共享的内存

查出两个进程的 PID：

```text
host$  pgrep -l "vmm|qemu-storage"
2431 qemu-storage-da
2437 vmm
```

`/proc/PID/maps` 列出一个进程映射的全部内存。在两个进程里查找 guest 的内存：

```text
host$  grep guest-ram /proc/2431/maps /proc/2437/maps
/proc/2431/maps:72b7a8000000-72b7c8000000 rw-s 00000000 00:01 20422 /memfd:guest-ram (deleted)
/proc/2437/maps:702c9d800000-702cbd800000 rw-s 00000000 00:01 20422 /memfd:guest-ram (deleted)
```

两行开头的地址不同，就是正文里的 K 和 H；后面的文件编号（这里是 20422）相同，说明是同一个文件。`deleted` 表示它没有路径，只能通过 fd 得到。



### 3. 给硬盘存档

qcow2 的快照现在可以直接使用。先关机并停止后端，因为镜像同时只能由一个程序修改。`-w` 让 `killall` 等到它完全退出：

```text
guest# poweroff -f
host$  killall -w qemu-storage-daemon
host$  qemu-img snapshot -c clean build/disk.qcow2
```

`-c clean` 创建了一个名叫 clean 的存档。用同样的两条命令重新启动后端和虚拟机，然后把文件删掉：

```text
host$  qemu-storage-daemon --daemonize --blockdev qcow2,node-name=disk,file.driver=file,file.filename=build/disk.qcow2 --export vhost-user-blk,id=e,node-name=disk,addr.type=unix,addr.path=build/disk.sock,writable=on
```

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --mem-backend memfd \
  --device virtio-blk-pci,vhost-user=build/disk.sock \
  --initrd build/fio.cpio.gz guest-kernel/vmlinux
```

```text
guest# mkdir /disk
guest# mount /dev/vda /disk
guest# rm /disk/note
guest# sync
guest# poweroff -f
```

文件没有了。用 `-a clean` 回到存档的时刻：

```text
host$  killall -w qemu-storage-daemon
host$  qemu-img snapshot -a clean build/disk.qcow2
```

再启动一次后端和虚拟机：

```text
host$  qemu-storage-daemon --daemonize --blockdev qcow2,node-name=disk,file.driver=file,file.filename=build/disk.qcow2 --export vhost-user-blk,id=e,node-name=disk,addr.type=unix,addr.path=build/disk.sock,writable=on
```

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --mem-backend memfd \
  --device virtio-blk-pci,vhost-user=build/disk.sock \
  --initrd build/fio.cpio.gz guest-kernel/vmlinux
```

```text
guest# mkdir /disk
guest# mount /dev/vda /disk
guest# cat /disk/note
important
```

mini-vmm 有了快照功能，而它的代码一行也没有改。卸载磁盘，保留这台虚拟机，继续下一步：

```text
guest# umount /disk
```



### 4. 暂停硬盘，再杀掉硬盘

硬盘现在是一个进程，可以像其他进程一样暂停它：

```text
host$  killall -STOP qemu-storage-daemon
```

在 guest 里直接从磁盘读一个块（`iflag=direct` 表示不使用缓存）。命令没有反应，因为没有人处理请求：

```text
guest# dd if=/dev/vda of=/dev/null bs=4k count=1 iflag=direct
```

让后端继续运行，`dd` 立刻完成，显示的时间就是暂停的时间：

```text
host$  killall -CONT qemu-storage-daemon
```

再杀掉它：

```text
host$  killall -9 qemu-storage-daemon
```

mini-vmm 在终端 1 报告是哪一个后端断开了。按回车，guest 的 shell 还在，虚拟机没有受到影响：

```text
guest# uptime
guest# poweroff -f
```

如果解析 qcow2 的代码在 mini-vmm 里，崩溃的就是整台虚拟机。



### 5. 比较速度

这一步用 mini-vmm 自带的后端 `build/vhost-user-blk`。它和 mini-vmm 内部的磁盘使用同一份代码，区别只有代码在哪个进程里运行，所以适合比较。先创建一个有内容的 raw 镜像，再用内部的磁盘启动：

```text
host$  dd if=/dev/urandom of=build/raw.img bs=1M count=256
```

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --drive id=d0,file=build/raw.img \
  --device virtio-blk-pci,drive=d0,num-queues=2 \
  --initrd build/fio.cpio.gz guest-kernel/vmlinux
```

随机读取（`--rw=randread`），同时有 32 个请求（`--iodepth=32`），持续 20 秒。在后台运行，结果写进文件：

```text
guest# fio --name=test --filename=/dev/vda --direct=1 --ioengine=libaio --rw=randread --iodepth=32 --runtime=20 --time_based > /tmp/result &
host$  top -H
    PID  %CPU COMMAND
   2503  99.9 vcpu1
   2501  35.5 io
   2502   4.0 vcpu0
```

按 `q` 退出 `top`。fio 结束以后查看每秒完成的请求数：

```text
guest# wait
guest# grep IOPS /tmp/result
  read: IOPS=53.4k, BW=208MiB/s (219MB/s)(4169MiB/20001msec)
guest# poweroff -f
```

换成后端进程。`--num-queues=2` 让两边的队列数量相同，末尾的 `&` 让它在后台运行：

```text
host$  build/vhost-user-blk --socket-path=build/raw.sock --blk-file=build/raw.img --num-queues=2 &
```

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --mem-backend memfd \
  --device virtio-blk-pci,vhost-user=build/raw.sock,num-queues=2 \
  --initrd build/fio.cpio.gz guest-kernel/vmlinux
```

```text
guest# fio --name=test --filename=/dev/vda --direct=1 --ioengine=libaio --rw=randread --iodepth=32 --runtime=20 --time_based > /tmp/result &
host$  top -H
    PID  %CPU COMMAND
   2563  87.9 vcpu1
   2558  37.1 io
   2562  19.2 vcpu0
   2557   0.0 vhost-u+
   2559   0.0 vmm
   2561   0.0 io
guest# wait
guest# grep IOPS /tmp/result
  read: IOPS=59.4k, BW=232MiB/s (243MB/s)(4638MiB/20001msec)
guest# poweroff -f
```

速度相差不多，具体数字因机器而异。第二次有两个 `io` 线程：紧跟在 `vhost-u+` 后面的那个属于后端，它在忙；紧跟在 `vmm` 后面的那个属于 VMM，CPU 占用是 0。



### 6. 看见 fd 从一个进程传到另一个进程

`strace` 可以显示后端从 socket 收到的每一条消息，`-f` 包括所有线程，`-y` 显示每个 fd 对应的文件。用 `grep` 只留下附带了 fd 的消息：

```text
host$  strace -f -y -e trace=recvmsg build/vhost-user-blk --socket-path=build/raw.sock --blk-file=build/raw.img 2>&1 | grep -o "cmsg_data=.*]}"
```

它会停在这里等待连接。在终端 1 启动虚拟机：

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --mem-backend memfd \
  --device virtio-blk-pci,vhost-user=build/raw.sock \
  --initrd build/fio.cpio.gz guest-kernel/vmlinux
```

终端 2 里出现了四行：

```text
cmsg_data=[8</memfd:guest-ram>(deleted)]}
cmsg_data=[8<anon_inode:[eventfd]>]}
cmsg_data=[9<anon_inode:[eventfd]>]}
cmsg_data=[10<anon_inode:[eventfd]>]}
```

第一行是 guest 内存，接下来依次是 call、报告错误用的 eventfd，以及 kick。这四个 fd 就是后端处理一条队列需要的全部东西，而且 kick 确实是最后一个。

```text
guest# poweroff -f
```



### 7. 用在日常的虚拟机上

同一个后端也可以给 QEMU 使用。QEMU 默认让队列数量等于 CPU 数量，所以后端也要提供 2 条：

```text
host$  build/vhost-user-blk --socket-path=build/raw.sock --blk-file=build/raw.img --num-queues=2 &
```

```sh
qemu-system-x86_64 -accel kvm -cpu host -smp 2 -m 512M -nographic \
  -object memory-backend-memfd,id=mem,size=512M -machine q35,memory-backend=mem \
  -chardev socket,id=c,path=build/raw.sock -device vhost-user-blk-pci,chardev=c \
  -kernel guest-kernel/arch/x86/boot/bzImage -initrd build/fio.cpio.gz -append "console=ttyS0 quiet"
```

```text
guest# fdisk -l /dev/vda
Disk /dev/vda: 256 MB, 268435456 bytes, 524288 sectors
guest# poweroff -f
```

> [!tip] 实际用途
>
> 需要以下功能时，不用等 VMM 支持，先找有没有现成的 vhost-user 后端：
>
> - qcow2、快照、远程磁盘：`qemu-storage-daemon`。
> - 和 host 共享目录：`virtiofsd`。libvirt 的共享目录就是由它提供的。
> - 没有管理员权限也能联网：`passt`。
> - 专门的高性能存储和网络：SPDK、DPDK。

最后清理：

```text
host$  rm build/disk.qcow2 build/disk.sock build/raw.img
```



## 附录：查得到的细节

### 名字

| 名字 | 是什么 |
| --- | --- |
| vhost | host 内核里处理 virtio 队列的代码，以及配置它的一组 ioctl |
| vhost-user | 同样的步骤，但处理队列的是另一个用户态进程，配置通过 unix socket 上的消息 |
| front end | 拥有 virtio 设备的一方，通常是 VMM |
| back end | 处理队列的一方，正文里的“后端” |
| vhost-user-blk、vhost-user-net、vhost-user-fs | 用这个协议提供的磁盘、网卡和共享目录 |

谁监听 socket、谁去连接，和谁是 front end 没有关系，两种安排都允许。

### 消息格式

| 偏移 | 长度 | 内容 |
| --- | --- | --- |
| 0 | 4 | 请求编号 |
| 4 | 4 | 标志：第 0、1 位是协议版本 1，第 2 位表示这是回复，第 3 位表示要求回复 |
| 8 | 4 | 后面内容的长度 |
| 12 | 不定 | 内容 |

数字都用本机字节序，因为两个进程在同一台机器上。fd 作为辅助数据（`SCM_RIGHTS`）跟着消息的第一个字节传递。

### 一次交接用到的消息

| 时机 | 消息 | 作用 |
| --- | --- | --- |
| VMM 启动 | `GET_FEATURES` | 后端支持的 virtio 功能 |
| | `GET_PROTOCOL_FEATURES`、`SET_PROTOCOL_FEATURES` | 协议自己的可选功能 |
| | `SET_OWNER` | 会话开始 |
| | `GET_QUEUE_NUM`、`GET_CONFIG` | 队列数量的上限；磁盘的容量等 |
| | `SET_MEM_TABLE` | 内存表和 memfd |
| 驱动协商完成 | `SET_FEATURES` | 协商的结果 |
| 驱动就绪，每条队列一次 | `SET_VRING_NUM`、`SET_VRING_BASE`、`SET_VRING_ADDR` | 队列的长度、起始位置、三个数组的地址 |
| | `SET_VRING_CALL`、`SET_VRING_ERR` | 两个 eventfd：发中断；报告队列内容非法 |
| | `SET_VRING_ENABLE` | 启用 |
| | `SET_VRING_KICK` | kick eventfd，启动 |
| 驱动复位，每条队列一次 | `GET_VRING_BASE` | 停止，返回处理到的位置 |

启动和启用是两个独立的状态。多队列网卡用“启动但不启用”来临时减少队列，不需要重新交接。

正文里提到的可选功能：

| 正文里的说法 | 名字 |
| --- | --- |
| 要求答复成功或失败 | `VHOST_USER_PROTOCOL_F_REPLY_ACK` |
| 表示“我支持扩展”的编号 | `VHOST_USER_F_PROTOCOL_FEATURES`，第 30 位 |
| in-flight 记录 | `VHOST_USER_PROTOCOL_F_INFLIGHT_SHMFD` |
| 突破 8 段内存 | `VHOST_USER_PROTOCOL_F_CONFIGURE_MEM_SLOTS`，逐段发送 |
| 停止时不等待，只留下记录 | `VHOST_USER_PROTOCOL_F_GET_VRING_BASE_SKIP_DRAIN`，用于迁移，必须同时有 in-flight 记录 |

### mini-vmm 的做法

| 项目 | 说明 |
| --- | --- |
| 命令行 | `--mem-backend memfd`，`--device virtio-blk-pci,vhost-user=SOCKET[,num-queues=N]`；网卡用 `--netdev vhost-user` |
| 要求后端支持 | `REPLY_ACK`；磁盘还要能提供配置空间 |
| 停止磁盘队列 | 记下此刻的 `avail.idx`，写一次 kick，等 `used.idx` 追上它，再发送 `GET_VRING_BASE`。后端断开或报告队列出错时不再等 |
| 用轮询而不是中断来等 | 后端归还请求时发不发中断由驱动决定，等中断可能永远等不到 |
| 后端断开 | 报告 socket 路径、进程号和未完成的请求数，设备进入 `DEVICE_NEEDS_RESET`，之后拒绝驱动重新协商 |
| 自带的后端 | 复用 VMM 的磁盘代码，把 vhost-user 消息当作除 PCI、MMIO 之外的又一种 transport |
| 运行中更换内存表 | 旧的映射保留到所有队列都停止，因为正在运行的队列还在使用它 |

Linux 的 virtio_blk 驱动不处理 `DEVICE_NEEDS_RESET`，请求也没有超时，所以后端退出后，等待磁盘的 guest 程序一直处于不可中断的睡眠状态。

停止时没有等待在途请求的后端，例如 `qemu-storage-daemon`。判断方法：限制后端的速度，让 guest 发出几个请求后立刻复位设备，看 `GET_VRING_BASE` 的回复是在 `used.idx` 追上 `avail.idx` 之前还是之后。

### 对应的代码

| 内容 | 位置 |
| --- | --- |
| 收发消息 | `src/vhost/user_msg.c` |
| 交接、停止、断开 | `src/vhost/user.c`：`share_memory`、`vhost_user_ring_start`、`ring_drain`、`lose_backend` |
| 整台设备交给后端 | `src/vhost/user_dev.c`；磁盘的部分在 `src/vhost/user_blk.c` |
| 后端 | `src/vhost/user_backend.c`：`set_mem_table`、`map_gpa`、`user_to_gpa`；主程序 `src/vhost/user_blk_main.c` |
| QEMU 在后端断开后的做法 | `hw/virtio/vhost.c`：`do_vhost_virtqueue_stop` 取不到位置时，按归还的数量恢复 |

两端都是自己写的，互相测试只能证明两边一致，不能证明符合协议。所以测试还用 `qemu-storage-daemon` 对照 VMM 一侧，用 QEMU 对照后端一侧。

### 参考资料

- QEMU `docs/interop/vhost-user.rst`：协议的定义。其中 Ring states、Inflight I/O tracking 和 Backend program conventions 三节与本章关系最大。
- QEMU 提交 `5fc0e00291`（Add vhost-user protocol documentation）：最初的协议，说明它以内核 vhost 的 ioctl 接口为基础。
- QEMU 提交 `dcb10c000c`（vhost-user: add protocol feature negotiation）、`ca525ce561`（vhost-user: Introduce a new protocol feature REPLY_ACK）、`5ad204bf2a`（vhost-user: Support transferring inflight buffer between qemu and backend）和 `27598393a2`（Lift max memory slots limit imposed by vhost-user）：正文里几个后来补上的功能。
- QEMU `docs/system/devices/vfio-user.rst`：vfio-user 的用途。
- OASIS VirtIO Specification：Virtqueues、Device Status Field 和 Block Device 三章。
- Linux 手册页 `unix(7)`（`SCM_RIGHTS`）、`memfd_create(2)`、`eventfd(2)`。
