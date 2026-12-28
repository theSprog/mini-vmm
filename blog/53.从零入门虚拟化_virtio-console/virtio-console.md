# 从零入门虚拟化：virtio-console

guest 和 host 之间最朴素的通道是串口。8250 UART 每收发一个字节都要读写一次 I/O 端口，每次都是一次 VM exit；它只有一条通道，也没有“对面有没有人”的概念。virtio console 把这条通道搬到 virtqueue 上：字节成批地放进 buffer 里传，一个设备上可以开多个通道（端口），每个端口有名字，两侧各自知道对方是否打开。

guest 里它有两种样子。console 端口是 `/dev/hvc0` 这样的终端，可以接 `console=hvc0` 让内核日志和登录 shell 跑在上面；普通端口是 `/dev/vport0p1` 这样的字符设备，udev 按端口名建 `/dev/virtio-ports/<name>` 的链接，guest agent 一类程序靠名字找到自己的通道。

这一章讲 virtio console 的协议：队列怎样排、控制队列上的握手、两侧的打开状态、终端大小怎样传进去；再讲 mini-vmm 的实现：设备侧怎样排控制消息，host 侧的字节流（chardev）怎样做流控，端口怎样在运行时增删。



## 1. 一个设备，多个端口

![virtio console 的队列编号与两侧端点](./assets/images/queues.svg)

virtio console 的设备 ID 是 3。每个端口有一对队列：receiveq 由驱动放空 buffer，设备把 host 发来的字节写进去；transmitq 由驱动放装着数据的 buffer，设备读出来交给 host。

端口 0 的两条队列固定是 0 和 1。协商了 `VIRTIO_CONSOLE_F_MULTIPORT` 之后，2 和 3 是一对控制队列（2 是设备发给驱动，3 是驱动发给设备），端口 n（n ≥ 1）用 2n+2 和 2n+3。不协商 MULTIPORT 时设备只有端口 0，也没有控制队列。

feature 有三个：

| bit | 名字 | 含义 |
| --- | --- | --- |
| 0 | `VIRTIO_CONSOLE_F_SIZE` | config 里的 `cols`、`rows` 有效，终端大小可以告诉驱动 |
| 1 | `VIRTIO_CONSOLE_F_MULTIPORT` | 多端口，带控制队列；config 里的 `max_nr_ports` 有效 |
| 2 | `VIRTIO_CONSOLE_F_EMERG_WRITE` | 驱动可以在队列还没建好时写 config 的 `emerg_wr` 输出一个字符 |

config 空间是：

```c
struct virtio_console_config {
    le16 cols;
    le16 rows;
    le32 max_nr_ports;
    le32 emerg_wr;
};
```

队列数要在驱动初始化时一次定下来：Linux 驱动按 `(max_nr_ports + 1) × 2` 建队列，之后不会再加。所以端口可以运行时增删，但上限 `max_nr_ports` 在设备创建时就定了；热插拔只是在已经存在的队列上启用一个端口号。

mini-vmm 的 virtio 设备最多 32 条队列，`(15 + 1) × 2 = 32`，所以 `max_ports` 最多 15。QEMU 的默认值是 31，命令行照抄 QEMU 时要把它改小。



## 2. 控制队列上的握手

控制消息的格式两个方向一样：

```c
struct virtio_console_control {
    le32 id;      /* 端口号 */
    le16 event;
    le16 value;
};
```

| event | 方向 | 含义 |
| --- | --- | --- |
| `DEVICE_READY` 0 | 驱动 → 设备 | 驱动初始化完成（value 1）或失败（value 0） |
| `DEVICE_ADD` 1 | 设备 → 驱动 | 新端口 `id` |
| `DEVICE_REMOVE` 2 | 设备 → 驱动 | 端口 `id` 没了 |
| `PORT_READY` 3 | 驱动 → 设备 | 端口 `id` 建好了（value 1）或失败（value 0） |
| `CONSOLE_PORT` 4 | 设备 → 驱动 | 端口 `id` 是 console |
| `RESIZE` 5 | 设备 → 驱动 | console 端口的终端大小，消息后面紧跟 `{le16 cols; le16 rows}` |
| `PORT_OPEN` 6 | 双向 | 发送方这一侧打开（value 1）或关闭（value 0）了端口 |
| `PORT_NAME` 7 | 设备 → 驱动 | 端口名，消息后面紧跟 UTF-8 字节，不带结尾的 NUL |

Linux 驱动里 1 和 2 叫 `VIRTIO_CONSOLE_PORT_ADD` 和 `VIRTIO_CONSOLE_PORT_REMOVE`。

握手由驱动发起：probe 完成后发 `DEVICE_READY 1`。设备对每个端口回一条 `PORT_ADD`。驱动为端口建结构、给它的 receiveq 放满空 buffer，再发 `PORT_READY`。设备收到后把这个端口的其余信息发过去：是 console 就发 `CONSOLE_PORT`，知道终端大小就跟一条 `RESIZE`，有名字就发 `PORT_NAME`，host 一侧已经有人连着就发 `PORT_OPEN 1`。

这个顺序有讲究：`PORT_READY` 之前驱动还没有这个端口的结构，发给它的 `PORT_NAME` 没有地方放。规范也规定设备不能对一个已经加过的端口再发 `PORT_ADD`，不能删一个没加过的端口，端口号不能达到 `max_nr_ports`。

### 2.1 两侧的打开状态

一个端口两侧各有一个开关，彼此独立：

- host 一侧：设备用 `PORT_OPEN` 告诉驱动有没有人在 host 上接着这个端口。mini-vmm 里就是 chardev 有没有连上对端，例如 unix socket 有没有客户端。
- guest 一侧：驱动用 `PORT_OPEN` 告诉设备 guest 里有没有进程打开了它。普通端口在进程 open 设备节点时发 1、close 时发 0；console 端口一建好驱动就当它打开了，收到 `CONSOLE_PORT` 时直接回 `PORT_OPEN 1`。

Linux 驱动对这两个状态的使用决定了设备该怎么做：

- guest 侧没打开时，receiveq 里收到的数据被驱动直接丢掉。所以设备在 guest 侧打开之前不该送数据。
- host 侧没连上时，`read` 在没有数据可读时返回 0，进程把它当成 EOF；`write` 会阻塞，直到 host 侧连上。

### 2.2 驱动不检查控制 buffer 的长度

Linux 处理设备发来的控制消息时，直接按 `struct virtio_console_control` 读 buffer 开头，不看设备写了多少字节。所以设备写进控制队列的每一个 buffer 都必须至少装下一个完整的消息头；带名字的 `PORT_NAME` 和带尺寸的 `RESIZE` 还要更长。驱动放的控制 buffer 一般足够大，但设备不能假设：装不下时这条消息只能丢掉，并把 buffer 原样退回队列，不能把一个写了一半的 buffer 交回去。



## 3. 设备要发的消息：先排队

设备发控制消息要用驱动放在 q2 上的空 buffer。消息产生的时机由 host 决定（socket 连上、终端改尺寸、monitor 删端口），这时 q2 上未必有 buffer。所以 mini-vmm 先把消息排进一个 FIFO，有 buffer 时再发；驱动往 q2 补 buffer 会 kick 设备，设备在那时接着发。

FIFO 里排的不是编码好的字节，而是 `{端口号, event, value}` 三元组，名字和尺寸在真正发出时才从端口上读。于是有三条规则：

- 合并：同一端口、同一种消息只留一条。`PORT_OPEN` 留最新的 value，`RESIZE` 发的时候读最新的尺寸。连续改几次终端大小，驱动只看到最后一次；socket 连上又断开，驱动只看到最后的状态。
- 撤销：端口被删除时，它排着的消息全部丢掉；只有驱动已经收到过它的 `PORT_ADD`，才排一条 `PORT_REMOVE`。否则驱动可能收到一个从没见过的端口的 `PORT_REMOVE`，或者一个已经被删的端口的 `PORT_NAME`。
- 有界：合并之后，一个端口号上最多同时排着 `PORT_ADD`、`CONSOLE_PORT`、`RESIZE`、`PORT_NAME`、`PORT_OPEN` 五种，加上同一端口号上一个被删端口的 `PORT_REMOVE`，一共六种。FIFO 的容量是端口数的六倍，所以永远不会满。

驱动重发 `DEVICE_READY`（例如设备复位后重新初始化）时，设备对每个端口重新排 `PORT_ADD`。设备复位清掉 FIFO 和端口在 guest 一侧的状态（是否 ready、是否打开），host 一侧的连接不受影响；驱动重新握手之后，`PORT_OPEN 1` 会再发一次。



## 4. 不协商 MULTIPORT

不协商 MULTIPORT 时没有控制队列，也就没有握手。设备只有端口 0，它必须是 console，驱动在初始化时就把它当成两侧都打开的 hvc 终端。mini-vmm 在驱动写 `DRIVER_OK` 时把端口 0 标成 ready 和打开，开始送 host 的输入。

这种模式有两个用处：一是兼容只支持单端口的驱动；二是终端大小走 config 空间，和 MULTIPORT 时的 `RESIZE` 消息是两条不同的路，mini-vmm 用设备属性 `multiport=off` 把它单独拿出来测。

QEMU 的命令行规定 `virtserialport` 不能用端口号 0，这个号留给 `virtconsole`。mini-vmm 沿用这条规则：不支持 MULTIPORT 的驱动只看得到端口 0，并且把它当成 hvc 终端，它应当是一个能当终端用的端口。



## 5. 终端大小

console 端口接在 host 终端上时，guest 里的 `stty size` 应当和 host 终端的窗口一样大，否则全屏程序（`vi`、`top`）会画错位置。

host 一侧，终端窗口改变大小时内核给前台进程组发 `SIGWINCH`。信号处理函数里能做的事很少，mini-vmm 只往一个 eventfd 写一次；I/O 线程被唤醒后用 `TIOCGWINSZ` 读新尺寸，交给接着这个终端的端口。信号处理函数用 `SA_RESTART` 安装，被打断的系统调用会自动重启；vCPU 线程的 `KVM_RUN` 被信号打断时返回 `EINTR`，vCPU 循环本来就把它当成正常情况重新进入。

guest 一侧有两条路，取决于是否协商了 MULTIPORT：

- 没协商：设备更新 config 里的 `cols`、`rows`，再发配置变更中断。驱动在中断里读 config，调整 hvc 的大小。
- 协商了：驱动不看 config 里的尺寸，设备发 `RESIZE` 消息，消息后面跟 `{cols, rows}`。这条消息只对 console 端口有意义，而且要在端口 `PORT_READY` 之后才能发。

两条路都要求协商了 `VIRTIO_CONSOLE_F_SIZE`。端口刚建好时也要发一次：`PORT_READY` 之后如果已经知道尺寸，就跟在 `CONSOLE_PORT` 后面发一条 `RESIZE`，否则 guest 一开始的尺寸是 hvc 的默认值，直到 host 第一次改窗口大小。

规范里 `RESIZE` 后面的结构写成先 `cols` 后 `rows`，config 里也是这个顺序。Linux 驱动按这个顺序读；`stty` 输出的是“行 列”。测试里故意把行列设成不相等的值，两者写反就看得出来。



## 6. host 一侧：chardev

端口在 host 一侧接一个 chardev，也就是一条字节流。mini-vmm 的 chardev 有两种后端：

- `stdio`：VMM 进程自己的终端。只有一个，Linux 模式下总是存在。没有设备认领它时它接 COM1，这是原来的串口控制台；`--chardev stdio,id=con` 给它起名之后，`virtconsole,chardev=con` 就把它接到 console 端口上。
- `socket`：unix socket 服务端，一次接一个客户端。客户端断开之后重新监听，等下一个。

命令行写法沿用 QEMU：

```sh
--chardev stdio,id=con
--chardev socket,id=s1,path=/tmp/data.sock,server=on,wait=off
--device virtio-serial-pci,id=vs0
--device virtconsole,chardev=con
--device virtserialport,bus=vs0.0,chardev=s1,name=data
```

socket 要求显式写出 `server=on,wait=off`：QEMU 里不写 `server` 表示 VMM 去连别人，不写 `wait=off` 表示启动时阻塞等第一个客户端。mini-vmm 只实现了这一种组合，要求写全，同一条命令行在两边的意思就一样。

### 6.1 前端和后端之间的约定

chardev 和前端（virtio 端口或 COM1）之间只有三个动作：

- 输入：后端读到字节后调前端的 `receive()`，前端返回接受了多少。少于给它的，就是前端暂时放不下（端口还没打开、receiveq 里没有空 buffer）。剩下的字节留在后端的暂存里，后端停止读 fd，直到前端调 `chardev_resume()`。
- 输出：前端调 `chardev_write()`，后端返回写出了多少。少于要写的，就是后端暂时写不下（socket 的发送缓冲满了）；后端可写之后调前端的 `writable()`。后端没有对端时，输出被丢弃并计数，返回全部长度。
- 事件：对端连上（`OPENED`）、断开（`CLOSED`）、终端大小变了（`RESIZED`）。

输入方向停读 fd 是必须的：I/O 线程的 epoll 是水平触发，fd 里还有数据就一直报可读，不停读的话 I/O 线程会空转。停读之后，socket 的接收缓冲填满，对端的 `send` 就阻塞了：guest 读得慢，host 的发送方就被反压，字节一个也不丢。

“少收就是放不下”这条约定也约束后端：后端不能在前端少收之后立刻再问一次。virtio 端口在 receiveq 空了的时候会请驱动补了 buffer 再 kick，kick 到来时它调 `chardev_resume()`，那才是再试的时机。

### 6.2 不丢唤醒

`chardev_resume()` 可以在任何线程调用：virtio 端口在处理 kick 时调它，这时持着 `io_lock`。它只做一次原子交换和一次 eventfd 写，不回调前端，否则前端会在自己已经持有的锁上死锁。

难点在于停读和恢复之间的竞争。后端在前端少收之后才置 `blocked` 标志；如果 guest 恰好在“前端少收”和“置位”之间补了 buffer，那次 `chardev_resume()` 看到 `blocked` 还是假，什么也不做，输入就停在那里了。所以后端置位之后要再试一次交付：在置位之前补的 buffer，由这次重试接住；在置位之后补的，`chardev_resume()` 一定看得到标志，会写 eventfd 唤醒 I/O 线程。网卡的收包流控用的是同一个模式。

### 6.3 stdio 的特殊之处

stdio 还处理 Ctrl-A x：用户按下它，VMM 退出。这个转义必须在 guest 卡住时也能用，所以 stdio 和 socket 不同：它一直读 stdin，暂存满了之后丢掉后来的输入，而不是停读。终端输入是人敲的，丢掉的只是 guest 来不及收的按键。

stdin 保持阻塞模式。`O_NONBLOCK` 是打开文件描述的属性，在终端里启动时 stdin 和 stdout 通常是同一个打开文件描述，设了它 stdout 的 `write` 也变成非阻塞，终端一忙 guest 的输出就丢了。水平触发报可读之后只 `read` 一次，raw 模式下这次 `read` 会立即返回已有的字节，不会卡住 I/O 线程。

### 6.4 socket 的特殊之处

- 一次只接一个客户端。有客户端时监听 fd 从 epoll 里摘掉，后来的连接留在 backlog 里，等当前客户端断开再接。
- 客户端断开时，暂存里可能还有它最后发来的字节没交给前端。如果输入正停着，epoll 仍然会报 `EPOLLHUP`（这个事件不能用事件掩码屏蔽），水平触发下会一直报，所以这时把客户端 fd 整个从 epoll 摘掉，恢复输入时再加回来。
- 发送用 `MSG_NOSIGNAL`：对端已经关闭时 `send` 返回 `EPIPE`，而不是给 VMM 发一个默认会杀死进程的 `SIGPIPE`。
- 启动时 socket 路径上如果已经有一个 socket 文件（上次运行留下的），先删掉；是普通文件就报错，不去删用户的数据。



## 7. 断开的顺序

一个常见的用法是 host 程序往端口里写一段数据然后关闭连接，guest 里的程序读到 EOF 就结束。

数据和断开在 guest 里走两条不同的队列：数据进端口的 receiveq，断开是控制队列上的 `PORT_OPEN 0`。Linux 的 `read` 在没有数据可读、host 侧又没连上时返回 0。如果设备一看到 socket 的 EOF 就发 `PORT_OPEN 0`，而这时暂存里还有字节没送进 receiveq（receiveq 的 buffer 正好用完了），guest 的 `read` 就会先返回 0，进程把它当成 EOF 退出，最后一段数据丢了。

所以 chardev 的约定是：`CLOSED` 在对端断开前发来的字节全部交给前端之后才报。receiveq 没有空 buffer 时，后端带着 EOF 等着，驱动补了 buffer、数据交完，才报 `CLOSED`，设备这时才排 `PORT_OPEN 0`。

剩下的顺序由 virtqueue 保证：设备先在 receiveq 上发布数据，后在控制队列上发布消息。驱动处理 `PORT_OPEN 0` 时，数据已经在 receiveq 的 used ring 里；`read` 检查有没有数据时会去 used ring 里取，于是一定先读到数据，再读到 0。



## 8. 输出：没人接就丢，写不下就等

guest 往端口写的数据，设备从 transmitq 取出来，写给 chardev。

端口没接 chardev，或者 chardev 没有对端时，数据被丢掉，buffer 照样还给驱动。QEMU 也是这样。理由在驱动里：hvc console 的输出路径持着自旋锁，不能睡眠，Linux 驱动把 buffer 放进 transmitq 之后原地忙等设备把它还回来。设备要是扣着 buffer 等一个永远不来的读者，guest 的内核日志输出就卡死在那里。普通端口在 host 侧没连上时 `write` 本来就会阻塞，进不到 transmitq；能进来的数据，丢掉是唯一不卡住 guest 的做法。

socket 写不下时（发送缓冲满了），设备记下这个 buffer 已经写出了多少字节，把它退回 transmitq（`vq_rewind`），然后不再处理这条队列。socket 可写之后 chardev 调端口的 `writable()`，端口把这条队列重新排进 I/O 线程，从记下的位置接着写。这样一个 buffer 不会被写两次，后面的 buffer 也不会越过它先写出去。



## 9. 运行时增删端口

QEMU 的 monitor 用 `chardev-add` 加后端，`device_add` 加端口，`device_del` 删端口，`chardev-remove` 删后端。mini-vmm 的 monitor 提供同名命令：

```text
chardev-add socket,id=h3,path=/tmp/h3.sock,server=on,wait=off
device_add virtserialport,id=p3,bus=vs0.0,nr=3,name=hot3,chardev=h3
info virtio-serial
device_del p3
chardev-remove h3
```

`device_add` 加端口时，设备分配端口号，把 chardev 的前端登记成这个端口；驱动已经发过 `DEVICE_READY` 的话就排一条 `PORT_ADD`，握手照常进行，guest 里出现新的设备节点。`device_del` 撤掉前端，按撤销规则清掉它排着的消息，排一条 `PORT_REMOVE`，guest 里的节点消失。

几条规则：

- 只有端口类型（`virtconsole`、`virtserialport`）可以热插拔，其余设备类型回复“does not support hotplug”。PCI 设备的热插拔要模拟 PCI 的热插拔控制器，那是另一个题目。
- 设备有了 `id=` 之后才能被 `device_del` 指名。所有设备类型都接受 `id=`，同一台 VM 里不能重复。
- chardev 一次只能接一个前端。`device_add` 引用的 chardev 必须存在且还没被占用；被端口占着的 chardev 不能 `chardev-remove`。

monitor 命令失败时，回复里带具体原因。设备和 chardev 的解析代码把错误写到 VMM 的日志里，monitor 在执行命令期间截获这个线程打出的第一条错误，放进 `ERR` 回复，用户不必去翻日志。



## 10. 测试

单元测试分两块。chardev 的测试直接驱动后端：

| 类别 | 例子 |
| --- | --- |
| 交付和反压 | 前端少收时剩下的留在暂存，停读 fd；`chardev_resume` 之后接着交；少收之后不再追问前端 |
| 唤醒 | 置位之后的那次重试：前端第二次被问时多收一些，模拟 guest 恰好在窗口里补了 buffer |
| 断开 | 暂存交完之后才报 `CLOSED`；输入停着时对端断开，fd 摘掉，恢复时再交 |
| socket | 一次一个客户端；写不下时返回短计数并在可写后回调；没有对端时输出丢弃并计数；旧 socket 文件被删除，普通文件被拒绝 |
| stdio | Ctrl-A x 退出，Ctrl-A Ctrl-A 送一个 Ctrl-A；暂存满时丢输入但仍处理转义 |

virtio console 的测试用一块合成内存扮演驱动，按 Linux 驱动的做法放 buffer、发控制消息：

| 类别 | 例子 |
| --- | --- |
| 握手 | `DEVICE_READY` 之后每个端口一条 `PORT_ADD`；`PORT_READY` 之后依次是 `CONSOLE_PORT`、`RESIZE`、`PORT_NAME`、`PORT_OPEN`，内容逐字节核对 |
| FIFO | 没有控制 buffer 时消息排队，补了 buffer 后按序发出；同种消息合并；删端口时清掉它的消息，没发过 `PORT_ADD` 就不发 `PORT_REMOVE` |
| 短 buffer | 控制 buffer 装不下消息时丢掉这条消息、buffer 退回队列，后面的消息照常发 |
| 输入闸门 | 端口没 ready 或 guest 侧没打开时不接受输入；打开时恢复 chardev |
| 输出 | 写不全时退回 buffer，可写后从断点接着写；没有 chardev 时丢弃 |
| 尺寸 | MULTIPORT 时发 `RESIZE`、不协商 MULTIPORT 时写 config 并发配置变更中断；行列取不相等的值 |
| 复位 | 复位后端口的 guest 侧状态清零、输入重新关上；驱动重新握手时每个端口再发一次 `PORT_ADD` |
| 驱动出错 | 不存在或越界的端口号、未知 event、方向错的 buffer |

端到端测试用未改过的 Linux 驱动：

| 场景 | 判据 |
| --- | --- |
| console | `console=hvc0` 时 `/proc/consoles` 只有 hvc0，shell 在上面交互；host 终端改尺寸之后 guest 的 `stty size` 跟着变，MULTIPORT 开和关各测一次 |
| 数据 | PCI 和 MMIO 各测一次：两个方向各传几 MiB 随机数据，两边的 sha256 一致；host 断开之后 guest 读到 EOF；客户端重连后还能收 |
| 热插拔 | monitor 加 socket 和端口，guest 出现带名字的节点并能收数据；重复端口号、非端口设备、被占用的 chardev 都报错；`reboot -f` 之后热插的端口还在；删掉之后端口号可以复用 |
| 命令行 | `server=on,wait=off` 没写全、两个 stdio、端口号越界、`max_ports` 超过 15、名字重复或带 `/`、一个 chardev 接两个前端等，都在启动前报错 |
| 发行版 | 有 Arch Linux 镜像时：getty 在 hvc0 上登录；udev 建出 `/dev/virtio-ports/<name>`，删端口后链接消失 |

guest 一侧有一个等待没有现成的事件可等：数据测试要等驱动收到 host 侧的 `PORT_OPEN 1` 再读，否则 `read` 返回 0。驱动只在 debugfs 里报告 `host_connected`，测试在 guest 里轮询它，有上限。

变异测试把这些测试再检查一遍：故意改坏实现的一处（例如把 `RESIZE` 后面的行列写反、`SIGWINCH` 不转发、`device_del` 不撤端口），看有没有测试变红。



## 11. 自己动手

把 shell 放到 hvc0 上：

```sh
build/vmm --mode linux --mem 256M --chardev stdio,id=con \
  --device virtio-serial-pci --device virtconsole,chardev=con \
  --cmdline 'console=hvc0' --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

`--cmdline` 替换了默认的 `console=ttyS0`，内核日志和 shell 都在 hvc0 上。hvc 的 console 在注册时会把之前的日志补打出来，所以 virtio 驱动加载之前的日志也能看到。在 guest 里执行 `stty size`，拖动终端窗口之后再执行一次，看行列数怎样变化；再用 `vi` 打开一个文件，改窗口大小看它怎样重画。

加上 `multiport=off` 再试一次：尺寸改走 config 空间。

开一个带名字的端口，在 host 上用 socket 和它说话：

```sh
build/vmm --mode linux --mem 256M --monitor /tmp/vmm.mon \
  --chardev socket,id=s1,path=/tmp/data.sock,server=on,wait=off \
  --device virtio-serial-pci,id=vs0 --device virtserialport,chardev=s1,name=data \
  --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

host 上用 `socat - UNIX-CONNECT:/tmp/data.sock` 连上，guest 里 `cat /dev/vport0p1`，在 socat 里敲字。guest 的 initramfs 没有 udev，名字在 `/sys/class/virtio-ports/vport0p1/name` 里。断开 socat，guest 的 `cat` 结束。

再用 monitor 加一个端口：

```sh
python3 tests/monitor_client.py /tmp/vmm.mon \
  'chardev-add socket,id=h3,path=/tmp/h3.sock,server=on,wait=off' \
  'device_add virtserialport,id=p3,bus=vs0.0,nr=3,name=hot3,chardev=h3' \
  'info virtio-serial'
```

guest 里出现 `/dev/vport0p3`。`device_del p3` 之后它消失。在 guest 里 `mount -t debugfs none /sys/kernel/debug` 之后，`/sys/kernel/debug/virtio-ports/` 下每个端口一个文件，能看到驱动眼里的 `host_connected`、`guest_connected` 和收发计数，和 `info virtio-serial` 对照着看。



## 结语：一条字节流，两个开关

virtio console 的数据面很简单：每个端口一对队列，字节放进 buffer 里来回搬。复杂的部分都在控制面：端口的增删、名字、console 身份、终端大小、两侧的打开状态，都是控制队列上的消息，而且只有驱动放了 buffer，设备才发得出去。

实现里大部分判断都来自 Linux 驱动的具体行为：它在 guest 侧没打开时丢数据，所以设备要等；它不检查控制 buffer 的长度，所以设备宁可丢消息也不交回短 buffer；它在 host 侧断开后让 `read` 返回 0，所以断开必须排在数据后面；它的 console 输出忙等，所以没人接的输出只能丢。设备的规则写在规范里，但哪条规则会在什么地方咬人，要看驱动。

host 一侧的 chardev 把这些和 VMM 的其余部分隔开：前端只管“接受了多少、写出了多少”，后端只管 fd、反压和事件的顺序。同一个 stdio 后端既能接 COM1，也能接 virtio console。



## 参考资料

- [OASIS VirtIO 1.3 规范](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)：第 5.3 节 Console Device（队列编号、feature、config 布局、控制消息和设备/驱动的要求）。
- Linux 源码 `drivers/char/virtio_console.c`：`handle_control_message`（各种控制消息的处理）、`add_port`、`port_fops_read` / `port_fops_write`（host 侧未连上时的行为）、`__send_to_port`（console 输出的忙等）、`in_intr`（guest 侧未打开时丢数据）。
- Linux 源码 `include/uapi/linux/virtio_console.h`：feature 位、`struct virtio_console_config`、`struct virtio_console_control` 和 event 编号。
- QEMU 源码 `hw/char/virtio-serial-bus.c`：设备一侧的参考实现，`virtconsole` / `virtserialport` 的端口号规则。
