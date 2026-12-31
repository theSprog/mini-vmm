# 从零入门虚拟化：virtio-console

用过 VMware 的人大概都装过 VMware Tools：装上之后，host 和 guest 之间就能互相复制粘贴、拖放文件。这些事 host 没法从外面替 guest 做，得有一个普通的小程序跑在 guest 里面，听 host 的吩咐。本章把它叫作**助手程序**，QEMU 也有一个，叫 guest agent。

现在假设由你来写这一套：host 上一个管理程序，guest 里一个助手程序，前者让后者同步剪贴板、在做快照之前冻结文件系统。两个程序隔着虚拟机的边界，它们之间需要一条路。

这条路该是什么样子？本章从这个需求出发，每次只解决眼前的一个问题，最后走到的地方就是 virtio-console。沿途的推导是逻辑上的顺序，不是严格的历史。



## 一、为什么不直接用网络

最先想到的是给 guest 一块网卡，两边用 TCP。它能走通，但是有几个前提：guest 有 IP 地址，host 知道是哪个地址，路由和防火墙都放行，而且 guest 的用户没有改坏网络配置。

管理程序要做的事里，偏偏就有“帮用户修好网络”。一条依赖网络的路，在最需要它的时候用不上。有的 guest 出于隔离根本不给网卡，内核刚启动时网络也还不存在，这些时候同样需要和 host 说话。

所以要找的是一条**不需要配置、和 guest 的网络无关**的路。



## 二、手边就有一条：串口

每台 PC 都有这样一条路，就是串口。它没有地址，不用配置，内核启动的头几条指令就能用它打印。host 把它接到终端上，就成了虚拟机的控制台。

拿它给助手程序用，会碰到三个问题：

- **慢。** 模拟的串口是在假装一块真实的芯片。芯片一次收发一个字节，每个字节都要读写寄存器，而每次读写寄存器都是一次 VM exit，要从 guest 切到 VMM 再切回来。传几 MiB 的文件就是几百万次切换。
- **只有一条线。** 登录 shell 已经占着它。助手程序的数据混进去，两边都会读到不属于自己的内容。
- **不知道对面有没有人。** 真串口有几根信号线表示对方是否就绪，模拟的串口通常把它们固定成“在”。程序写出去的数据到底有没有人收，它不知道。

把这三个问题分开看，会发现第一个问题和“通信”毫无关系，它只来自“假装成一块芯片”。我们真正想要的东西只有一句话：**一条有序的、双向的字节流**。



## 三、去掉芯片，只留下字节流

既然 guest 知道自己在虚拟机里，也愿意装一个专门的驱动，就没有必要再假装。guest 和 VMM 能看到同一块内存，把一批字节放进内存，再通知对方一次就行。virtio 的队列（virtqueue）就是这个动作的通用做法：驱动把 buffer 挂到队列上，设备用完了还回来。

队列有一个容易忽略的特点：**buffer 永远由驱动提供**。这让两个方向变得不对称：

- guest 发给 host：驱动把装着数据的 buffer 挂上去，设备取走内容。
- host 发给 guest：设备手里没有 guest 的内存，只能等。所以驱动要**提前**挂好一批空 buffer，设备收到数据时往里填。

于是一条双向字节流需要两条队列，一条送出去，一条预先摆着空 buffer 等数据进来。这些预先摆好的空 buffer 不只是实现上的安排：摆了多少，对方就最多能发多少。

Linux 最早的 virtio console 驱动就只有这些：一台设备，一对队列，一个终端。

这一步也付出了代价。串口只要会写端口就能用；队列要先分配内存、加载驱动、和设备协商好才存在。所以内核最早的那段日志还是得靠串口，virtio console 取代不了它。规范后来补了一个应急用的寄存器，队列建好之前可以往里面一次写一个字符。这等于又放回去一个小小的串口。



## 四、不止一个程序要说话

登录 shell 要一条流，助手程序要一条，剪贴板的内容又多又急，最好也单独一条。有三种办法：

| 办法 | 问题 |
| --- | --- |
| 每个用途加一台设备 | 每台设备都占 PCI 位置、中断和一套初始化，而它们的内容完全一样 |
| 所有程序共用一条流，自己加标签区分 | guest 里要有一个总管程序来拆分，所有程序都得依赖它、信任它 |
| 一台设备提供多条独立的流 | 要由设备和驱动来区分它们 |

第三种把麻烦留在驱动和设备里，应用程序什么都不用管。每条流叫作一个**端口（port）**，在 guest 里就是一个设备文件，打开、读、写、关闭。



### 每个端口有自己的队列

端口之间怎样隔开？可以让所有端口共用一对队列，每个 buffer 标上端口号；也可以每个端口各用一对。virtio-console 选了后者。

![共用一条队列时，读得慢的端口会挡住后面的端口；各用一条队列时互不影响](./assets/images/own-queue.svg)

端口 A 的程序不读数据，它的内容就停在队列里。共用一条队列时，后面 B 的数据也过不去，尽管 B 的程序正等着。各用各的队列，A 只会塞满自己那一条。

代价是队列的数量要在驱动初始化时定下来，所以一台设备最多有多少个端口，创建设备时就定了；运行中增加端口，只是启用一对早就建好的队列。另外，每个端口都要压着一批空 buffer，哪怕它一直没有数据。



### 按名字找，不按号码找

Guest 应用如何知道哪一个 Port 对应自己要使用的服务？

假设你开发了三个 Guest 应用：

- A：负责剪贴板同步。
- B：负责虚拟机管理。
- C：负责文件传输。  

Host 创建了三个 Port，Guest Linux 中出现：

```
/dev/vport0p1
/dev/vport0p2
/dev/vport0p3
```

那么问题来了：**应用 A 应该打开哪一个？**仅凭端口编号，应用 A 无法知道哪条通道的另一端连接着剪贴板服务。

当然，可以规定 Port 1 永远用于剪贴板，Port 2 永远用于虚拟机管理。但这样就需要给所有业务统一分配编号，限制了 Host 自由配置设备的能力。换一台虚拟机，或者少配一个端口，编号就可能变，但名字不会。

因此，virtio-console 允许 Host 给每个 Port 附加一个业务名称：

```
Port 1 → clipboard
Port 2 → guest_agent
Port 3 → file_transfer
```

应用 A 只需要查找 `clipboard`，根本不需要知道自己的 Port ID 是多少。

例如 QEMU 的助手程序用 `org.qemu.guest_agent.0`。guest 的 udev 按名字在 `/dev/virtio-ports/` 下建链接，程序打开那个链接就行。号码给机器用，名字是两边程序的约定。



## 五、管理这些流，本身也要一条通道

**假设虚拟机已经启动了，现在 Host 想动态增加一条与 Guest 通信的通道。**

Guest 必须知道三件事：

- 新通道什么时候出现？
- 新通道的编号和用途是什么？
- 对方是否已经准备好通信？

这些信息不是通道里传输的业务数据，而是关于通道本身的管理信息。

所以需要发送明确的消息

```
PORT_ADD(id=5)
PORT_REMOVE(id=1)
```

控制队列传输的消息具有类似这样的结构：

```c
struct virtio_console_control {
    __virtio32 id;
    __virtio16 event;
    __virtio16 value;
};
```

- `id`：操作哪个 Port。
- `event`：进行什么操作。
- `value`：操作相关的参数。




所以 virtio-console 给整台设备另加一对队列，专门传消息，每条消息写明是哪个端口、发生了什么。搬字节的部分叫**数据面**，传这些消息的部分叫**控制面**。数据面每个端口一份，互不影响；控制面整台设备一份，因为消息很少，共用没有坏处。

一个新端口从出现到能用，两边的对话是这样的：

![一个新端口从出现到能用，驱动和设备之间的消息](./assets/images/port-handshake.svg)

中间的 `PORT_READY` 看起来多余。`PORT_ADD` 和 `PORT_NAME` 走的是同一条队列，驱动按顺序一条一条处理，处理到名字时端口早就建好了，何必再回一句？

单看先后次序，确实不需要。它现在的用处是**报告结果**：`PORT_ADD` 只是 host 提出的要求，guest 可能办不成，例如内存不够。值是 1 表示建好了，0 表示没建成，host 才能告诉管理程序“这个端口没加上”，而不是一直以为它必然在那里。VMM 收到成功的 `PORT_READY` 后，才发送端口名称、控制台属性、Host 端打开状态等后续消息。收到失败结果则报告错误。

不过在这个协议的第一版里，它非有不可。那时还没有 `PORT_ADD`，新端口靠配置空间里的一个数字 `nr_ports` 来通知。早期实现同时存在 `nr_ports`、`PORT_READY` 和 `PORT_NAME`，而尚未定义 `PORT_ADD`。

于是才出现 “端口数从 3 变成 4”。名字却走控制队列。**两条路之间没有先后**，名字可能比“有新端口”先到，那时它真的没有地方可记，所以 host 必须等驱动说一声“建好了”再发名字。后来 `PORT_ADD` 也改走控制队列，次序由队列保证，这个理由就消失了，消息留了下来，只剩下报告结果这一个用处。



## 六、控制台只是一种有脾气的端口

端口本来是为剪贴板、文件传输这类程序准备的。最早的那个用途，也就是登录 shell 和内核日志，能不能也用一个端口？

它同样是一条双向的字节流，看上去完全可以。但有两个地方对不上。



### 数据送不出去时，等还是丢

guest 往端口里写数据，设备收到之后，要交给 host 上的某个去处。如果去处就是 VMM 自己的终端，打印出来就完了

可是去处也可以是一个 unix socket，由别的程序连上来读：

```sh
--chardev socket,id=s1,path=/tmp/a.sock,server=on,wait=off
```

这时就有两种情况送不出去：

- 没有程序连在 socket 上，数据没有人收。
- 有程序连着，但它读得慢，socket 的缓冲已经满了。

设备手里拿着 guest 刚写的数据，只有两条路：让 guest **等**，或者把数据**丢掉**。选哪一条，要看写的人是谁：

![数据送不出去时，等和丢各有什么后果](assets/images/wait-or-drop.svg)

内核为什么等不起？打印日志的代码可能正拿着锁，不能睡觉，只能原地转圈。它不放锁，别人也走不动。

所以普通端口选择等，控制台选择丢。控制台也可以先存一小段，等对方跟上来再送，但存的地方总有限，满了还是得丢，不能一直等下去。

两边要的东西不同：文件传输要**数据完整**，内核日志要**系统能继续往前走**。设计任何一条数据通道时都要先问这一句：数据送不下去的时候，发送的一方等得起吗？



### 只有控制台才有“几行几列”

你在 host 上拖大了终端窗口，guest 里的 `vi` 要按新的行数和列数重画，所以得有人把新的大小告诉它。文件传输的端口根本没有“几行几列”这回事。怎么告诉 guest 这是控制台？

设备和驱动怎么知道某个端口该按哪一种方式对待？看字节是看不出来的，要由 host 明说。virtio-console 的办法很轻：不为控制台另造一种设备，只多发一条控制消息，“**这个端口是控制台**”。驱动收到后把它接到内核的终端层上：

|                 | 普通端口            | 控制台端口       |
| --------------- | --------------- | ----------- |
| guest 里的样子      | `/dev/vport0p1` | `/dev/hvc0` |
| guest 写的数据送不出去时 | 让 guest 等       | 丢掉          |
| 有没有几行几列         | 没有              | 有，窗口变了会通知   |
| guest 一侧什么时候算打开 | 程序打开它的时候        | 一直算打开       |

> [!note]
> 端口 0 不等于控制台。启用多端口之后，哪个端口是控制台由控制消息说了算，而且可以有好几个。只有在不启用多端口的单端口模式里，唯一的端口 0 才一定是控制台。

端口在 host 上接着什么，是另一件独立的事。控制台可以接你眼前的终端，也可以接一个 unix socket 供别的程序来读；普通端口也一样。guest 看不出区别。



## 七、合起来看

![三个端口各有一条双向的流，驱动和设备之间另有一条公用的控制通道](./assets/images/model.svg)

整个设计可以压成一句话：

> **一台设备上有若干条互不影响的双向字节流，每条流的两端各自打开和关闭；
>
> 另有一条公用的通道，负责增删这些流、说明它们是谁、告诉一端另一端在不在。**

如果只记一样东西，就记这句话。为什么要分成几条流、为什么管理要另走一条路、为什么两端的开关各是各的，都能从它重新推出来。



## 八、真正难的是两端各走各的

搬字节不难。难的是这条流的两端是两个独立的程序，谁先来、谁先走、谁读得慢，都没有约定。下面几个问题换成管道、TCP 或者消息队列一样会遇到，它们属于问题本身。

![一条流的两端：由你决定 host 程序、设备和 guest 程序谁先动](./assets/html/two-ends.html)



### 1. 两个开关

每个端口有两个互相独立的状态：host 一侧有没有人，guest 一侧有没有人。四种组合都会出现：

| host 一侧 | guest 一侧 | 会发生什么 |
| --- | --- | --- |
| 有人 | 有人 | 正常收发 |
| 有人 | 没人 | host 写的数据留在 host，等 guest 打开端口再送 |
| 没人 | 有人 | guest 的 `write` 等着；没有数据时 `read` 立即返回 0 |
| 没人 | 没人 | 什么都不发生 |

第二行里数据为什么留在 host，不先送进去放着？

因为 Linux 驱动在端口没被打开时，会把收到的数据直接扔掉。它这样做有道理：没人打开，就不知道数据该给谁，也不知道要替它存多久。所以设备要等到驱动说“guest 一侧有人了”再送。

第三行里有一个让人意外的地方：`read` 返回 0 通常表示“对方说完了”，在这里也可能是“对方还没来”。驱动只知道现在没人，分不出这两种情况，要等对方上线的程序得自己处理。



### 2. 读得慢怎么办？

假设我们在 Host 上运行一个文件发送程序，在 Guest 中运行一个文件接收程序。

Host 程序通过 socket 连接 QEMU，QEMU 再通过 virtio-console 将数据送入 Guest。

整个数据路径如下：

```
Host 程序
    ↓
Socket Buffer
    ↓
QEMU Backend
    ↓
Guest RX Virtqueue
    ↓
Guest 程序
```

现在，Host 要发送一个 50 MB 的文件，但 Guest 的程序迟迟没有调用 `read()`。这些数据应该放在哪里？

最直接的办法是缓存起来。但无论是 QEMU 的内存、socket 的缓冲区，还是 Guest 提供的接收缓冲区，容量都是有限的。如果接收方一直不读，再大的缓冲区也会被填满。

因此，在有限的存储空间下，如果既不想丢弃数据，也不想终止传输，就必须限制发送方的速度。

此时，QEMU 停止从 socket 中读取更多数据。socket 的缓冲区也会逐渐填满，最终 Host 程序的阻塞式 `send()` 将进入等待。

整个过程不需要 Guest 向 Host 发送一条专门的“停止发送”消息。每一级只需要根据自身的剩余容量，决定是否继续从上一级接收数据，压力就会自然地沿着数据路径反向传播。

这种机制称为**反压（Backpressure）**。

当 Guest 恢复读取时，空 buffer 被重新提交，QEMU 恢复消费 socket 中的数据，Host 程序也就可以继续发送。



### 3. 停下来容易，怎样保证还能继续？

反压解决了什么时候应该停止发送的问题，但还有另一个问题：发送方停止之后，如何知道 VMM 接收方又有空间了？

最简单的办法是 VMM 等待 Guest 的通知。然而，检查队列与进入等待之间存在一个竞态窗口：

1. 设备检查队列，发现没有空 buffer。
2. Guest 恰好提交了新的空 buffer，但此时设备仍处于通知抑制状态。
3. 设备开启通知，开始等待。
4. Guest 认为自己已经提交了 buffer，不一定会再产生新的通知。
    

结果是：队列中明明有可用 buffer，设备却可能一直等待。这就是**丢失唤醒（Lost Wakeup）**。



问题的根源在于，检查条件和进入等待不是一个原子操作。两者之间，条件可能已经发生变化。解决办法是调整顺序：

1. 先开启通知机制。
2. 再检查一次队列是否有可用 buffer。
3. 如果有，就继续处理；如果没有，才进入等待。
    

这样，在开启通知之前提交的 buffer，可以通过重新检查发现；在开启通知之后提交的 buffer，则可以通过通知机制发现。当然，这依赖于正确的内存顺序与通知机制。

这并不是 virtio-console 特有的问题。在等待队列、条件变量、事件循环等各种异步系统中，只要等待方和改变条件的一方并发执行，就需要考虑类似的竞态。



### 4. “我这边结束了”不能跑到数据前面

一个很平常的用法：host 的程序写完一段数据就关闭连接，guest 的程序读到结尾就退出。

在 virtio-console 里，数据走端口自己的队列，“host 一侧没人了”走控制队列。**两条队列之间没有先后关系**。如果设备一发现连接断开就发消息，而最后一段数据还没送进去（guest 的空 buffer 正好用完了），guest 就会先知道“对面没人了”，`read` 返回 0，程序以为读完了，退出，最后一段丢失。

所以两边都要遵守次序：

- 发布的一方**先放数据，后说关闭**：数据全部交进队列之后，才发“没人了”。
- 观察的一方反过来，**先看有没有关闭，再看有没有数据**：看到关闭时，数据必然已经在队列里，这时再查一遍，查不到才是真的结束。如果先查数据、后查关闭，两次检查之间数据和关闭一起到了，就会漏掉。

这个问题的根源是把数据和状态分到了两条路上。分开有分开的好处，数据堵住时管理消息还能走；代价就是凡是有先后要求的地方，都得自己把次序补回来。TCP 走的是另一条路：关闭标志和数据排在同一个序列里，它占一个序号，天然不会跑到数据前面。



### 5. “先看一眼再动手”的错误，为什么很难测出来

前面的两个错误长得都一样：一方**先看一眼，再根据看到的动手**，另一方恰好在这两步中间改变了情况。它看到的已经过时了，却还照着做。这就是**竞态**。

拿等空 buffer 来说：设备先看一眼有没有，没有就睡下，等 guest 来叫。guest 补 buffer 的时刻可能落在三个地方：

![只有夹在“看一眼”和“睡下”之间的那一次会出错](assets/images/missed-wakeup.svg)

只有中间那一段会出错，而它只有几条指令那么长。平时跑一万次可能都碰不到，碰到了也很难重现。

读数据的程序也会犯同样的错：先看有没有数据，没有；再看对方关了没有，关了；于是认定已经读完。可是最后一段数据和关闭，恰好是在这两眼之间一起到的，数据就这样丢了。

所以这类代码不能靠“跑了很多遍都没事”来相信。测试时要主动制造那个时刻：让设备停在“看一眼”和“睡下”之间，这时让 guest 动手，看它还醒不醒得过来。



### 6. 对面换了一个人，你却不知道

助手程序在 guest 里等命令。host 上的管理程序正在发一条命令，只发出一半就崩溃了：

```
{"execute": "guest-pi
```

管理程序重启，重新连上来，发了一条完整的命令：

```
{"execute": "guest-info"}
```

助手程序看到的是什么？它一直没有退出，在它眼里这始终是同一条流，于是两段接在了一起：

```
{"execute": "guest-pi{"execute": "guest-info"}
```

这句话谁也解析不了。

控制消息只告诉过它“没人了”“又有人了”，没有告诉它“**换了一个人，前面的不算数**”。端口没有“一次连接”的概念，这一点它自己补不上，只能由用它的程序想办法。QEMU 的助手程序为此专门准备了一条命令，管理程序每次连上来都先做两件事：

1. 发一个正常内容里不会出现的字节，意思是“前面读了一半的东西都扔掉”。
2. 发一个随机数，让对方原样送回来。收到这个随机数之前读到的内容，都是上一个人留下的，一律不看。

TCP 的程序不需要这样开场，因为每次连接都是一条新的流。看到一个协议非得这样开头，就知道它下面那一层少了“连接”。



## 九、哪些复杂来自问题，哪些来自历史

走到这里，可以把遇到的复杂度分成两类。换成任何设计都躲不掉的，是**本质复杂度**；因为当时的条件和后来的兼容而留下的，是**偶然复杂度**。

| 本质的：换个设计还在 | 历史的：重新来过可以没有 |
| --- | --- |
| 两端速度不同，要能让发送方停下 | 端口的队列编号没有规律 |
| 两端各自打开和关闭 | 终端大小有两条传递的路 |
| 关闭不能越过还没送到的数据 | 单端口和多端口两种模式 |
| 对方可能办不成，要有地方报告失败 | 设备叫 console，却主要用来传普通数据 |

右边这一列几乎都来自同一件事：先有了只带一个终端的设备，多端口是后来加的，而且不能让老的驱动用不了。

端口 0 的队列是 0 和 1，控制队列只好排在 2 和 3，其余端口从 4 开始，计算队列号时端口 0 永远是例外。终端大小原来写在配置空间里，只够一个终端用；端口多了以后改用控制消息，可是老的路不能拆，于是同一件事有两种做法，具体走哪条要看协商了什么。

终端大小还有一段后话。规范写的是先列数后行数，Linux 驱动却按先行后列去读，这个错误存在了十多年才被改正。能存在这么久，是因为 QEMU 在这些年里一直没有发过这条消息。等到终于有人实现它时，已经有大量带着这个错误的内核在用，QEMU 只好把这个功能默认关掉。**规范里写了但没有人走的路，等于没有验证过**，而且发现得越晚，改起来牵扯越多。



## 十、今天重新设计，会怎样选

最值得重新考虑的是“每个端口一对队列”。它让端口互不影响，也带来了端口数量的上限、闲置的 buffer，以及分在两条路上的数据和关闭。

换一种选法：所有的流共用一对队列，每一段数据前面加一个头，写明它属于哪条流；打开和关闭也变成带头的消息，和数据走同一条队列。好处很明显：流可以随时创建，数量不限；关闭排在数据后面，次序自然就对了；每次打开都是一次新的连接，不会和上一次混在一起。

那么，一个读得慢的流会不会挡住所有的流？会，所以这时需要在协议里写明每条流还能收多少，发送方自己算着，不够就不发。于是：

> **每条流独占队列，队列里的空 buffer 就是额度，流控藏在队列里；共用队列，额度就要写进协议。流控不会消失，只会换一个地方。**

这不是假想，它就是 virtio-vsock。比 virtio-console 晚了若干年出现，拿的正是这些新的需求。

| | 给 guest 看的是什么 | 几条流 | 对面有没有人、换没换人 |
| --- | --- | --- | --- |
| 串口 | 一块芯片 | 一条 | 不知道 |
| virtio-console | 几个带名字的设备文件 | 上限在创建设备时定下 | 知道有没有，不知道换没换 |
| virtio-vsock | socket，用一对数字当地址 | 随时创建 | 每次连接都是新的，连不上会报错 |
| virtio-net | 一块网卡 | 由上面的 TCP/IP 决定 | 由上面的 TCP/IP 决定 |

越往下能力越强，要求也越多。vsock 需要 guest 有 socket 这一层，它也不提供终端。要一个登录控制台，或者只有固定的一两条通道、程序只会打开文件读写，virtio-console 仍然更合适。一个服务同时接待很多客户，就该用 vsock。

如果保留“几条固定的、有名字的流”这个目标，只去掉历史包袱，我会这样改（这是设想，没有实现过）：

- 只有一种模式，单个终端就是只有一个端口的情况；控制队列排在最前面，端口的队列号按同一个公式算。
- 终端大小只有控制消息一条路。
- “打开”消息带一个每次加一的编号，对方看到编号变了，就知道换了人，该丢掉读了一半的东西。
- “关闭”消息带上“我一共发了多少字节”。接收方数到这个数才算结束，次序就不再依赖两条队列谁先谁后。

后两条只多了两个数字，就补上了“换没换人”和“关闭跑到数据前面”这两个最麻烦的问题。我们能这样改，是因为手里已经有了多年使用之后才看清楚的需求，最初的设计者面对的问题只是“怎样让一台设备带几条通道”。



## 十一、动手实践

### 准备

开两个终端，都进到 mini-vmm 目录。终端 1 启动虚拟机，之后它就是 **guest**；终端 2 留在 **host**。host 上要装好 `socat`。

```sh
# 编译 guest 内核，~/linux 换成你的 Linux 源码目录；已经有 guest-kernel/vmlinux 时跳过
tools/build_guest_kernel.sh --src ~/linux --any-version

# 准备根文件系统，编译 VMM
tools/build_initramfs.sh && make
```

```sh
# 终端 1
build/vmm --mode linux --mem 256M --monitor /tmp/vmm.mon \
  --chardev stdio,id=con \
  --chardev socket,id=s1,path=/tmp/chat.sock,server=on,wait=off \
  --chardev socket,id=s2,path=/tmp/bulk.sock,server=on,wait=off \
  --chardev socket,id=s3,path=/tmp/log.sock,server=on,wait=off \
  --device virtio-serial-pci,id=vs0 \
  --device virtconsole,chardev=con \
  --device virtserialport,chardev=s1,name=chat \
  --device virtserialport,chardev=s2,name=bulk \
  --device virtconsole,chardev=s3 \
  --cmdline 'console=hvc0' --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

看到 `[guest ~]#` 就可以开始了。下面用 `guest#` 和 `host$` 表示命令在哪一边敲。

### 1. 看看手里有几条线

```text
guest# tty
/dev/hvc0
guest# ls /dev/vport*
/dev/vport0p0  /dev/vport0p1  /dev/vport0p2  /dev/vport0p3
guest# cat /sys/class/virtio-ports/*/name
chat
bulk
```

`tty` 说你正坐在 `hvc0` 前面。也就是说，**你现在敲的每一个字，走的就是 virtio-console**。四条线分别是：

| 端口 | 种类 | 接到 host 的哪里 |
| --- | --- | --- |
| `vport0p0` | 控制台，也就是 `/dev/hvc0` | 终端 1 |
| `vport0p1`，名叫 `chat` | 普通端口 | `/tmp/chat.sock` |
| `vport0p2`，名叫 `bulk` | 普通端口 | `/tmp/bulk.sock` |
| `vport0p3` | 控制台，也就是 `/dev/hvc1` | `/tmp/log.sock` |

有四个端口，却只有两个名字，因为启动时没有给两个控制台写 `name=`。它们用不着：名字是给程序找端口用的，而控制台有自己的入口 `/dev/hvc0` 和 `/dev/hvc1`。

### 2. 隔着虚拟机聊两句

host 接上 `chat`，guest 开始听：

```text
host$  socat - UNIX-CONNECT:/tmp/chat.sock
guest# cat /dev/vport0p1
```

在 host 这边随便打一行字，回车，它就出现在 guest 里。再反过来：guest 按 Ctrl-C 停掉 `cat`，然后说一句：

```text
guest# echo hello from guest > /dev/vport0p1
```

这回字出现在 host 上。没有网卡，没有 IP 地址，也不用登录。

### 3. 对面没人，还说吗

host 按 Ctrl-C 挂断，然后 guest 再说一句：

```text
guest# echo anybody there > /dev/vport0p1
```

命令**卡住了**，提示符没有回来。现在 host 重新接上：

```text
host$  socat - UNIX-CONNECT:/tmp/chat.sock
anybody there
```

那句话立刻出现，guest 的提示符也同时回来了。`chat` 是**普通端口**，设备不知道你传的是闲聊还是文件，所以宁可让你等，也不丢。

换成**控制台端口**再试一次。`hvc1` 的对面现在也没有人：

```text
guest# echo anybody there > /dev/hvc1
guest#
```

这次命令**立刻返回**。host 按 Ctrl-C 挂断 `chat`，去接 `hvc1` 的对面：

```text
host$  socat - UNIX-CONNECT:/tmp/log.sock
```

什么也没有，那句话已经丢了。让 `socat` 继续开着，guest 再说一句：

```text
guest# echo now you hear me > /dev/hvc1
```

这句话出现在 host 上。有人接就送，没人接就丢，guest 都不用等。

### 4. 人走了，话还在

这次换 host 先说，而且说完就走。先按 Ctrl-C 挂断，再执行：

```text
host$  echo 'last words' | socat -u - UNIX-CONNECT:/tmp/chat.sock
```

命令马上就结束了，host 这边已经没有人。guest 过一会儿才来听，听两次：

```text
guest# cat /dev/vport0p1
last words
guest# cat /dev/vport0p1
guest#
```

第一次听到了那句话，第二次什么也没有，立刻返回。话先送到，然后才轮到“对面已经走了”这个消息。

### 5. 我不读，你能发多少

让 guest 打开 `bulk`，但先睡 30 秒，醒来以后才开始读，并数一数收到多少字节：

```text
guest# (sleep 30; wc -c) < /dev/vport0p2
```

在这 30 秒里，host 发 50 MB 过去，再看看有多少已经进了 guest：

```text
host$  head -c 50000000 /dev/zero | socat -u - UNIX-CONNECT:/tmp/bulk.sock &
host$  python3 tests/monitor_client.py /tmp/vmm.mon 'info virtio-serial'
    port 2 serial name=bulk chardev=s2 ready=1 guest-open=1 host-open=1 rx 524288 tx 0 tx-dropped 0
```

最后一条命令多执行几次，`rx` 一直是 524288，不再往上走，发送的命令也没有结束。整个过程没有一条“请停下”的消息。

30 秒过后，guest 开始读，打印出总数：

```text
50000000
```

一个字节也不少，host 的发送命令也跟着结束了。

> [!question]
>
> 发送方要发 50000000，为什么停在 524288？因为 guest 只准备了这么多空位：接收队列里有 128 个空 buffer，Linux 给每个 buffer 一页，也就是 4096 字节，128 × 4096 = 524288。装满以后，程序不读，驱动就不会补新的空 buffer，设备没有地方可放，只能停下。

### 6. 拖一拖窗口

让 guest 每秒报一次终端有几行几列：

```text
guest# while sleep 1; do stty size; done
24 80
24 80
40 120
```

一边看，一边用鼠标拖动终端 1 的窗口，数字会跟着变。guest 看不见你的窗口，是 host 每次都告诉它的。

### 7. 不关机，插一条新线

```text
host$  python3 tests/monitor_client.py /tmp/vmm.mon 'device_add virtserialport,id=p4,bus=vs0.0,name=extra'
guest# ls /dev/vport*
/dev/vport0p0  /dev/vport0p1  /dev/vport0p2  /dev/vport0p3  /dev/vport0p4
```

多了一条 `vport0p4`。再把它拔掉：

```text
host$  python3 tests/monitor_client.py /tmp/vmm.mon 'device_del p4'
guest# ls /dev/vport*
/dev/vport0p0  /dev/vport0p1  /dev/vport0p2  /dev/vport0p3
```

它又消失了，另外几条线，包括你正在打字的这一条，完全不受影响。

### 8. 自己做一个剪贴板

在虚拟机和 host 之间复制粘贴，靠的就是这样一条线。guest 里没有桌面，就用文件 `/tmp/clip` 当它的剪贴板。host 上用 `wl-paste` 读剪贴板，用 `wl-copy` 写剪贴板（桌面是 X11 的话，换成 `xclip -o -sel c` 和 `xclip -sel c`）。

**复制进去。** 先在 host 上随便复制一段文字，然后：

```text
host$  wl-paste | socat -u - UNIX-CONNECT:/tmp/chat.sock
guest# cat /dev/vport0p1 > /tmp/clip; cat /tmp/clip
```

你刚才复制的文字出现在 guest 里。

**复制出来。** guest 先往外送，它会停在那里，等 host 来取：

```text
guest# echo copied from guest > /tmp/clip
guest# cat /tmp/clip > /dev/vport0p1
host$  socat -u -T1 UNIX-CONNECT:/tmp/chat.sock - | wl-copy
```

现在在 host 上随便找个地方粘贴，出来的就是 `copied from guest`。

**让它自动。** 每次都要在 guest 里敲命令，还不像剪贴板。让 guest 一直听着，来一次就显示一次：

```text
guest# while sleep 1; do cat /dev/vport0p1; done
```

host 这边也循环起来，剪贴板一变就送过去。桌面支持的话，`wl-paste` 自己就会盯着剪贴板：

```text
host$  wl-paste --watch cat | socat -u - UNIX-CONNECT:/tmp/chat.sock
```

WSL 的桌面不支持 `--watch`，改成让 Windows 每秒查一次，变了才送：

```text
host$  powershell.exe -NoProfile -Command '[Console]::OutputEncoding = [Text.Encoding]::UTF8; while (1) { $n = Get-Clipboard -Raw; if ($n -cne $o) { $o = $n; $n }; sleep 1 }' | socat -u - UNIX-CONNECT:/tmp/chat.sock
```

现在随便在哪个窗口里复制一段文字，过一两秒，它就出现在 guest 的屏幕上。

guest 里的这个循环就是一个最小的**助手程序**。桌面虚拟机里的剪贴板共享，也是 guest 里的一个程序加上一个端口，只是它收到以后不显示，而是放进 guest 的剪贴板。

> [!question]
>
> 复制出来时，为什么要加 `-T1`？因为 host 挂断时 guest 会知道，guest 说完时 host 却不知道，只好约定“1 秒没有新内容，就当说完了”。真正的剪贴板程序不靠猜，它会先告诉对方这次一共有多少字节。



## 附录：查得到的细节

### 队列

![virtio console 的队列编号与两侧端点](./assets/images/queues.svg)

端口 0 用队列 0（设备到驱动）和 1（驱动到设备）。协商了多端口之后，2 和 3 是控制队列，端口 n（n ≥ 1）用 2n+2 和 2n+3。端口 0 是否存在、是不是控制台，都由控制消息决定；它的两条队列则总是保留着。

### feature 和配置空间

设备 ID 是 3。

| bit | 名字 | 含义 |
| --- | --- | --- |
| 0 | `VIRTIO_CONSOLE_F_SIZE` | 终端大小可以告诉驱动；配置空间里的 `cols`、`rows` 只管端口 0 |
| 1 | `VIRTIO_CONSOLE_F_MULTIPORT` | 多端口，有控制队列，`max_nr_ports` 有效 |
| 2 | `VIRTIO_CONSOLE_F_EMERG_WRITE` | 队列建好之前，可以往 `emerg_wr` 写一个字符输出 |

```c
struct virtio_console_config {
    le16 cols;
    le16 rows;
    le32 max_nr_ports;
    le32 emerg_wr;
};
```

### 控制消息

```c
struct virtio_console_control {
    le32 id;      /* 端口号 */
    le16 event;
    le16 value;
};
```

| event | 方向 | 含义 |
| --- | --- | --- |
| `DEVICE_READY` 0 | 驱动 → 设备 | 驱动可以收控制消息了（1 成功，0 失败） |
| `DEVICE_ADD` 1 | 设备 → 驱动 | 有一个新端口（Linux 叫 `PORT_ADD`） |
| `DEVICE_REMOVE` 2 | 设备 → 驱动 | 端口没了（Linux 叫 `PORT_REMOVE`） |
| `PORT_READY` 3 | 驱动 → 设备 | 端口建好了（1 成功，0 失败） |
| `CONSOLE_PORT` 4 | 设备 → 驱动 | 这个端口是控制台；驱动必须回一条 `PORT_OPEN` 1 |
| `RESIZE` 5 | 设备 → 驱动 | 终端大小，后面跟 `{le16 cols; le16 rows}` |
| `PORT_OPEN` 6 | 双向 | 发送方这一侧打开（1）或关闭（0） |
| `PORT_NAME` 7 | 设备 → 驱动 | 名字，后面跟 UTF-8 字节，没有结尾的 NUL |

### 对应的代码

| 内容 | 位置 |
| --- | --- |
| 设备、端口、控制消息 | `src/virtio/serial.c` |
| host 一侧的字节流：终端、unix socket、反压和断开的次序 | `include/chardev/chardev.h`、`src/chardev/` |
| Linux 驱动 | `drivers/char/virtio_console.c`：`handle_control_message`、`port_fops_read`、`port_fops_write`、`__send_to_port`、`in_intr` |
| QEMU 设备 | `hw/char/virtio-serial-bus.c`、`hw/char/virtio-console.c` |

命令行沿用 QEMU 的写法。mini-vmm 的 virtio 设备最多 32 条队列，所以 `max_ports` 最多 15。

### 参考资料

- [OASIS VirtIO 规范](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html) 的 Console Device 和 Socket Device 两节。
- [Fedora 的 VirtioSerial 功能说明](https://fedoraproject.org/wiki/Features/VirtioSerial)：多端口最初要解决的需求，例如剪贴板同步、guest 没有网络时的通信。
- Linux 提交 `f909f850d666`（virtio: console: Use a control message to add ports）：为什么从配置空间里的端口数改成控制消息。
- Linux 提交 `5326ab737a47`（virtio_console: fix order of fields cols and rows）：行列次序的错误。
- QEMU 源码 `qga/qapi-schema.json` 中 `guest-sync-delimited` 的说明：在没有连接概念的流上怎样重新对齐。
