# virtio-fs

在 host 上写代码，在虚拟机里试运行，这是用虚拟机做开发最常见的方式。如果虚拟机看不到 host 的文件，每改一次代码，就要重新编译，重新打包 guest 的根文件系统，再重启虚拟机。

更方便的做法是让 guest 直接使用 host 上的一个目录。host 上编译完，guest 里就能运行新的程序：

```text
guest# /mnt/hello
version 1
host$  gcc -static -o build/share/hello build/share/hello.c
guest# /mnt/hello
version 2
```

虚拟机没有重启，也没有复制任何文件。

虚拟机已经可以有磁盘和网卡，**为什么共享一个目录还需要一种新的设备？** 本章从这个问题出发，回答四个问题：

1. 两个系统怎样同时使用同一个目录？
2. guest 里打开、读取一个文件，怎样变成 host 上的操作？
3. host 改了文件，guest 什么时候能看到？
4. guest 能不能看到共享目录以外的文件？



## 一、怎样共享一个目录

### 方案一：两边挂载同一个磁盘镜像

把目录做成磁盘镜像交给 guest，host 也挂载这个镜像，两边看到的似乎就是同一批文件。

可是磁盘只认识编号的块，“哪些块属于哪个文件”是内核里的文件系统管理的。为了不每次都去读磁盘，它把这些记录放在自己的内存里。现在有两个内核，各有一份记录。两边都认为 100 号块空闲，于是分给了两个不同的文件：

![两个内核同时挂载一个镜像，各自把同一块分给了不同的文件](./assets/images/scheme-image.svg)

后写入的内容覆盖了先写入的，文件系统就损坏了。

**这个方案行不通**，原因是同一批块由两个内核管理。所以，**文件系统只能有一个，另一边不能直接操作块，只能请它代为操作文件**。host 要使用这个目录，文件系统就留在 host，guest 发出的请求从“读第 100 号块”变成“读 hello.c”。



### 方案二：网络文件系统

这正是网络文件系统（例如 NFS）的做法：host 运行文件服务端，guest 作为客户端，通过网络发送“打开”“读取”“改名”这样的请求。

![文件请求穿过两套网络协议栈](./assets/images/scheme-nfs.svg)

**解决了两个内核冲突的问题**，真正操作磁盘的只有 host。

**留下的问题是网络**。guest 要先有网卡、地址和路由，host 要开放一个端口。每个请求都要经过两套 TCP/IP，处理分段、校验、确认和重传。两边明明在同一台机器上，这些工作都是为不可靠的网络准备的。



### 方案三：把文件请求直接放进 virtio 队列

guest 和 host 之间已经有一条更直接的通道：virtio 队列。它在 guest 内存里，guest 把请求放进去，host 上的程序直接取出来。

![文件请求直接放进 virtio 队列](./assets/images/scheme-virtiofs.svg)

这就是 **virtio-fs**。host 上的文件服务端通常是一个独立的程序，叫作 **virtiofsd**。

**解决了网络的问题**：不需要网卡和地址，也不经过协议栈。guest 里只要一条命令就能使用：

```text
guest# mount -t virtiofs share /mnt
```

`share` 是启动虚拟机时给这个共享目录起的名字。

**剩下的问题是两边各有一份缓存**，host 改了文件，guest 不一定立刻知道。



### 三种方案对比

| | 共享磁盘镜像 | 网络文件系统 | virtio-fs |
| --- | --- | --- | --- |
| guest 发出的请求 | 读写某个块 | 读写某个文件 | 读写某个文件 |
| 谁管理磁盘上的块 | 两个内核各管各的 | host | host |
| 能否同时使用 | 不能，会损坏 | 能 | 能 |
| 需要网络 | 不需要 | 需要 | 不需要 |
| 能否跨机器 | 不能 | 能 | 不能 |

> [!question] 既然这样，为什么虚拟机的系统盘不用 virtio-fs？
>
> 系统盘只有 guest 自己使用，没有共享的需要。用磁盘时，guest 的文件系统可以自己决定一切，查找文件名、打开文件大多在 guest 内存里就能完成，不需要询问 host。



## 二、一个文件请求是什么样的

“打开”“读取”“改名”这样的操作有几十种，每一种都要规定参数、结果和错误码。virtio-fs 没有重新设计，它使用 Linux 已有的 **FUSE** 协议。

FUSE 原本的用途是让普通程序实现文件系统。例如 `sshfs` 把远程机器的目录挂载到本地：程序读取文件时，内核把“读文件”编码成一条消息，通过 `/dev/fuse` 交给 `sshfs`，`sshfs` 取得内容后再交回内核。

virtio-fs 只更换了消息的通道：

![普通 FUSE 和 virtio-fs：客户端相同，只换了传送消息的通道](./assets/images/fuse.svg)

guest 内核因此不需要新的文件系统，已有的 FUSE 客户端可以直接使用。设备本身也很简单，它只负责传送消息，不需要理解消息的内容。



### 读一个文件，要三个请求

在 guest 里执行 `cat /mnt/hello.c`，guest 内核依次发出查找、打开、读取三个请求：

![cat /mnt/hello.c：guest 内核发出三个请求，virtiofsd 对 host 的目录执行操作](./assets/images/request.svg)

读完以后还有关闭文件的请求，图里省略了。

文件名只在第一个请求里出现。virtiofsd 找到文件后，给它分配一个**节点编号**，后面的请求都使用这个编号，共享目录自己固定是 1。

**为什么不每次都发送完整的路径？** 因为路径会变。假设 guest 打开了 `hello.c`，这时有人把它改名为 `old.c`，又新建了一个 `hello.c`。按照路径去读，读到的就是另一个文件。Linux 的规则是：文件打开以后，改名不影响已经打开它的程序。编号指向文件本身，不受改名影响，才能遵守这条规则。

代价是 **virtiofsd 必须记住每个编号对应哪个文件**，这些记录只在它自己的内存里。



### 什么时候可以忘记一个编号

virtiofsd 为每个编号保留一个打开的 fd。guest 遍历一次源码目录，就可能产生几万个编号，而一个进程能打开的 fd 是有限的。

virtiofsd 不能自己决定忘记哪一个，因为它不知道 guest 会不会再用。所以协议里有一条“忘记”消息：guest 内核把某个文件从自己的缓存里清除以后，告诉 virtiofsd，这个编号不会再使用了。

这条消息不放进普通的请求队列，而是使用一条专门的队列。普通队列可能排满了很慢的读写，如果“忘记”也排在后面，guest 正需要回收内存的时候，反而要等待这些读写完成。因此 virtio-fs 设备至少有两条队列：第一条专门传送这类消息，其余的传送普通请求。



### 符号链接由 guest 解释

共享目录里有一个符号链接 `link`，指向 `/proc/version`。这个文件两边都有，在 guest 里读 `/mnt/link`，读到的是哪一边的？

答案是 **guest 的**。virtiofsd 只告诉 guest “这是一个链接，内容是 `/proc/version`”，接下来由 guest 内核在**自己的**目录树里查找。

这会带来一个常见的意外：共享目录里的链接如果指向目录以外，例如 `/home/me/data`，在 guest 里就会报告文件不存在，尽管 host 上一切正常。**要在 guest 里也能使用，链接就要指向共享目录内部，而且使用相对路径。**



## 三、host 改了文件，guest 什么时候看到

guest 读过的文件内容保存在 guest 的页缓存里，再读一次时直接从内存返回。host 也有自己的页缓存。同一个文件在内存里就有了两份。

两个方向的情况不同：

- **guest 修改，host 读取**：默认情况下，guest 的每次写入都立刻作为请求发给 virtiofsd。`write` 返回时，数据已经写进了 host 的文件，host 上的程序马上就能读到。这里采用的是 `write-through` 策略。
- **host 修改，guest 读取**：没有人通知 guest。guest 只有在自己询问 host 时，才会发现文件变了。

所以关键在于 guest **什么时候会去询问**。



### 重新打开文件：内容是新的，长度可能是旧的

打开文件一定要发送请求。guest 内核利用这个时机丢掉旧的缓存，之后的读取都从 host 重新取得：

![重新打开文件：旧缓存被丢掉，读到 host 上的新内容](./assets/images/cache-open.svg)

丢不丢由服务端决定：它在打开文件的答复里带上 `FOPEN_KEEP_CACHE` 标志，内核就保留缓存。virtiofsd 默认不带这个标志，所以每次打开都会丢掉。

每运行一次 `/mnt/hello`，都会重新打开这个文件，所以重新编译以后，运行的是新的程序。

但是**丢掉的只有文件内容**。文件大小是另外保存的，virtiofsd 答复时给它附上了一秒的有效期（`attr_valid`），重新打开并不会让它提前失效。所以 host 刚刚在文件末尾追加了一行，guest 立刻重新打开，可能看不到这一行；文件变长了，也可能只读到前面一部分。过了一秒就完整了。

还要注意**文件被替换**的情况。许多编辑器保存文件时，不修改原来的文件，而是新建一个文件，让它使用原来的名字。这时改变的不是文件内容，而是“这个名字对应哪个文件”。virtiofsd 答复名字的查找结果时，会附上另一个有效期（`entry_valid`），默认也是一秒，guest 内核在有效期内不再询问。所以在一秒之内重新打开，得到的可能仍然是旧文件。



### 文件一直开着：最多晚一秒

`tail -f /mnt/log` 打开一次文件，之后反复读取。如果每次读取都要询问 host，缓存就没有意义了。折中的方法是规定一个期限：**从 host 得到的文件大小、修改时间等信息，一秒之内直接使用，超过一秒就重新询问。** 这个期限同样由 virtiofsd 在答复里给出，guest 内核负责遵守。

这个期限只管大小、修改时间这些信息，文件内容没有自己的期限。guest 重新询问以后，发现大小或修改时间变了，才丢掉缓存的内容。其中“修改时间变了就丢掉”是 FUSE 的一项可选功能，叫作 `FUSE_AUTO_INVAL_DATA`，在挂载时由双方协商，virtiofsd 启用了它。

按名字查看一个文件也受期限的影响。host 删除 `a.txt` 以后，guest 里的 `stat /mnt/a.txt` 在一秒之内可能仍然成功，显示的是旧的大小和修改时间。

列出目录则不同。guest 默认不保存目录里有哪些文件，每次执行 `ls -l /mnt` 都重新询问 host，答复里还附带每个文件当前的大小和修改时间，所以立刻就能看到变化。



### 文件被映射进内存：可能一直看不到

程序还可以用 `mmap` 把文件映射进自己的地址空间。第一次访问某一页时会触发缺页，内核把页缓存里的那一页映射给程序，缓存里没有才向 host 读取。之后再访问这一页，就是普通的内存读取，不再进入内核：

![已经映射的文件：程序直接读页缓存，没有请求，一直看到旧内容](./assets/images/cache-map.svg)

不进入内核，就没有机会询问 host。缺页时虽然进入了内核，但只要页缓存里有这一页，内核就直接使用，不检查期限。所以如果没有别的程序访问这个文件，它看到的内容可以一直是旧的。

这时只要 guest 里有**任何一个**程序打开这个文件，内核就会丢掉旧的缓存页，并把它们从所有映射里移除。第一个程序再次访问时，就会得到新的内容。

如果 host 正在原地修改文件，写到一半时 guest 里有程序打开了它，映射里就会是一半新、一半旧，而且 host 写完以后也不会自己恢复，要等到下一次有程序打开这个文件。所以会被映射的文件不要原地修改：先写成一个新文件，写完再用改名替换旧的。



### 怎样选择

| 程序的用法 | host 修改以后多久能看到 | 例子 |
| --- | --- | --- |
| 每次重新打开，文件被原地修改，长度不变 | 立刻 | 修改固定长度的数据文件 |
| 每次重新打开，文件被原地修改，长度变了 | 最多约一秒 | 用 `cat` 查看追加过的日志 |
| 每次重新打开，文件被替换 | 最多约一秒 | 编译刚用编辑器保存的源文件 |
| 一直开着，反复读取 | 最多约一秒 | `tail -f` |
| 按名字查看一个文件的大小、时间 | 最多约一秒 | `stat`、`make` 检查修改时间 |
| 列出目录 | 立刻 | `ls -l /mnt` |
| 映射以后只读内存 | 不保证 | 数据库、共享内存 |

这个期限可以修改。启动 virtiofsd 时用 `--cache=never` 关闭缓存，每次读取都询问 host，最准确也最慢；用 `--cache=always` 则几乎不再询问，最快，但只适合 host 不会修改的目录。

**两边同时修改同一个文件仍然是不安全的**，谁的内容留下来取决于先后次序。virtio-fs 适合一边写、另一边读，例如在 host 上编译、在 guest 里运行。



### 能不能只留一份缓存

两份缓存带来了两个问题：内容可能不一致，还占用两倍的内存。更彻底的方法是让 guest 直接映射 host 的页缓存，两边看到的就是同一批物理页，host 的修改不需要通知，guest 自然就能看到。virtio-fs 规范里有这个可选功能，叫作 **DAX**。

它的困难在于，guest 访问哪个文件，就要在虚拟机运行的过程中把这个文件接进 guest 的物理地址空间，再不断更换。这件事只有 VMM 能做，文件却在 virtiofsd 手里，两个进程需要新的消息来配合。mini-vmm 没有实现它，guest 发现设备不支持，就使用普通的读写请求。



### 自己试一试

下面左边是 guest 内核的缓存，右边是 host 上真正的文件。每一格是文件的一页，`v1`、`v2` 表示这一页是第几版的内容。点一个操作，就能看到发出了哪些请求、哪些缓存被丢掉、程序最后读到的是新内容还是旧内容。关闭文件时的请求和这里无关，没有画出来。

名字和属性旁边的“未到期”表示 guest 可以直接使用它们，不表示它们和 host 一致。两边不同的时候，这一行会变成橙色。

![修改或读取同一个文件，看请求怎样来往、缓存怎样变化](./assets/html/who-is-fresh.html)

可以先试这几组，每组开始前点“重来”：

- `cat`，host 追加一页，再 `cat`：少了末尾。点“过一秒”，再 `cat`：完整了。
- `cat`，host 换成新文件，再 `cat`：仍然是旧文件。点“过一秒”，再 `cat`：换成了新文件。
- C 读内存，host 改内容，点几次“过一秒”，C 再读：一直是旧的。执行一次 `cat`，C 再读：变成了新的。



## 四、guest 能看到共享目录以外的文件吗

guest 里的系统可能被攻破，所以要假设它会发送任意的请求，例如“在节点 1 里查找 `../../etc/passwd`”。virtiofsd 当然会检查文件名，但只依靠检查并不够：几十种请求都带有文件名或编号，只要漏掉一处，host 的文件就暴露了。

更可靠的方法是，**让 virtiofsd 自己也看不到其他文件**。Linux 可以给一个进程单独准备一棵目录树（mount namespace）。virtiofsd 启动后、接受请求之前，先把共享目录变成自己的根目录：

![同一棵目录树：host 看到全部，virtiofsd 只看到共享目录，并把它当作根目录](./assets/images/sandbox.svg)

从此以后，即使 virtiofsd 的检查有漏洞，它也打不开 `/etc/passwd`，因为在它的目录树里，这个文件不存在。

这也是把文件服务端放在独立进程里的主要理由：VMM 自己需要使用磁盘镜像、网卡等许多资源，不能这样限制自己，单独的进程却可以只保留一个目录。



### 共享目录里的文件属于谁

两边各有自己的用户：你自己、别的用户、root。guest 里的 root 在共享目录创建了一个文件，host 上它属于谁？host 上 root 的文件，guest 的 root 能不能修改？

guest 在每个请求里都写明了是哪个用户发出的。如果 virtiofsd 以 host 的 root 身份运行，并照着执行，guest 的 root 就可以在 host 上创建属于 root、带有 setuid 权限的程序，host 上的普通用户一运行它，就得到了 root 权限。

最简单也最安全的安排是**以普通用户的身份运行 virtiofsd**。这时只有一条规则：**对共享目录来说，只存在一个用户，就是运行 virtiofsd 的你。** 假设你在 host 上的用户编号是 1000。

guest 创建的文件：

| guest 里谁创建 | host 上的属主 |
| --- | --- |
| root | 你（1000） |
| 编号也是 1000 的用户 | 你（1000） |
| 其他用户 | 创建失败，报告 `Invalid argument` |

其他用户会失败，是因为 virtiofsd 没有权限创建属于别人的文件。出于同样的原因，guest 的 root 也不能用 `chown` 把文件改成别人的。

host 创建的文件：

| host 上谁创建  | guest 里看到的属主  | guest 的 root 能做什么                                                |
| ---------- | ------------- | ---------------------------------------------------------------- |
| 你（1000）    | 1000          | 读写                                                               |
| root 或别的用户 | 65534（nobody） | 和你在 host 上一样：权限是 644 时只能读，600 时不能读写，只有 666 这样允许所有人写的才能写；不能改权限和属主 |

65534 的意思是“这个用户在这里没有对应的编号”。

去打开文件的是 virtiofsd，host 内核按照你的身份检查权限，所以你在 host 上改不了的文件，guest 的 root 也改不了。

删除和改名不看文件属于谁，而是看它所在的目录，这是 Linux 一贯的规则：目录是你的，guest 的 root 就能删除里面的任何文件，哪怕文件属于 host 的 root，而且不允许别人读写。

所以 **guest 的 root 在共享目录里并不是 root**，它能做的事，和你自己在 host 上能做的一样多。guest 被攻破以后，在共享目录里最多也只能做到这些。因此不要把重要的文件放进共享目录，属于 root 也保护不了它。

对于“在 host 上编译，在 guest 里运行”，这已经足够。如果 guest 里需要有许多不同的用户，可以给 virtiofsd 分配一段 host 上不使用的用户编号，把 guest 的用户一一对应过去。



## 五、virtiofsd 突然退出

mini-vmm 会立刻发现连接断开，并报告错误。虚拟机继续运行，没有使用共享目录的程序不受影响。

正在访问 `/mnt` 的程序会一直等待，**而且杀不掉**。请求已经交给了设备，设备随时可能把结果写进请求指定的内存。内核不能让进程先退出，否则这块内存被收回并用在别处，迟到的结果就会破坏它。

`sync` 也会一起停住，因为它要等待每一个文件系统写完，包括这一个。普通的关机命令会先执行 `sync`，所以此时要用 `poweroff -n -f` 跳过它。



### 为什么不能重新启动 virtiofsd，接着使用

virtiofsd 重新启动后，共享目录还在，文件也都在。可是 guest 手里只有编号：

![virtiofsd 重新启动后，节点编号的含义丢失了](./assets/images/lost.svg)

编号对应哪个文件，只记录在原来那个进程的内存里。新的 virtiofsd 收到“读节点 3”，完全不知道该读哪个文件。

磁盘就没有这个问题。“读第 100 号块”这个请求是完整的，任何时候交给任何程序，含义都相同。**请求里使用的名字如果只在一个进程的内存里有意义，这个进程就不能随意更换。**



### 虚拟机重启为什么没有问题

反过来，虚拟机突然重启时，guest 没有机会逐个归还编号。协议规定：guest 重新挂载时发送的第一条消息，表示一次新的会话开始，virtiofsd 收到后就清除全部旧的记录。两边都从空白开始，编号自然一致。



## 六、mini-vmm 做了什么

![mini-vmm 只提供 PCI 设备和少量设置，请求由 guest 内核和 virtiofsd 直接来往](./assets/images/model.svg)

virtiofsd 通过 **vhost-user** 协议接管队列：mini-vmm 在开始时把 guest 内存和用于通知的 eventfd 交给它，之后请求和数据都不经过 mini-vmm。

| 内容 | 由谁负责 |
| --- | --- |
| guest 看到的 PCI 设备、复位、协商 | mini-vmm |
| 共享目录的名字、队列的数量 | mini-vmm |
| 取出请求、执行文件操作、归还结果 | virtiofsd |
| 检查文件权限 | 先由 guest 内核检查，再由 host 内核检查 |

所以 mini-vmm 里**没有一行代码理解文件请求**。vhost-user 的实现原本是为磁盘写的，换成文件系统，只需要说明“这是什么设备、有几条专门的队列”。



### 名字为什么由 VMM 决定

guest 挂载时用名字来找设备，因为它不像磁盘那样有 `/dev/vda`。这个名字写在设备的配置里，由 mini-vmm 提供，而不是由 virtiofsd 提供。

同一个目录可以给许多虚拟机使用，在这台里叫 `share`，在那台里叫 `src`。叫什么是虚拟机的设置，和目录本身没有关系。



### 队列数量不能照搬磁盘

磁盘的每条队列都相同，所以默认每个 CPU 一条。照搬到 virtio-fs，只有一个 CPU 的虚拟机就只得到一条队列，而第一条队列是专门传送“忘记”消息的，普通请求没有队列可用，一个文件也读不了。

因此要把两类队列分开计算：专门的队列数量固定，普通的队列才随 CPU 数量增加。



## 七、历史

| 时间 | 变化 |
| --- | --- |
| 2005 年 | FUSE 进入 Linux，普通程序可以实现文件系统 |
| 2007 年 | 9P 协议可以通过 virtio 传送，QEMU 在 2010 年用它共享目录 |
| 2019 年 | virtio-fs 进入 Linux |
| 2020 年 | guest 内核支持 DAX |
| 2023 年 | QEMU 删除自带的 C 语言版 virtiofsd，改用独立的 Rust 项目 |

**9P** 来自 Plan 9 操作系统，是一种网络文件协议。它也可以通过 virtio 队列传送，不需要网卡。既然如此，为什么还要 virtio-fs？

virtio-fs 的作者给出的理由是：9P 是为网络设计的，它假设两边只能互相发送消息。而虚拟机和 host 在同一台机器上，可以共享内存，DAX 就利用了这一点。另外，FUSE 是按照 Linux 的文件操作设计的，含义和本地文件系统更接近。

**用 Rust 重写 virtiofsd** 的原因和它的位置有关：它直接处理 guest 发来的任意数据，又能访问 host 的文件，内存错误的后果特别严重。



## 八、如果今天重新设计

我会保留“文件请求放进 virtio 队列”和“直接使用 FUSE”，考虑修改三处：

- **host 修改文件后，能主动通知 guest。** 现在的“最多晚一秒”，是因为只有 guest 能发起请求。FUSE 本来就有“请丢掉这个文件的缓存”这种反方向的消息，virtio-fs 规范也为它留了一条通知队列，但是 Linux 的驱动没有实现。有了它，guest 可以放心地一直使用缓存，既快又准确。
- **编号在 virtiofsd 重新启动后仍然有效。** NFS 就是这样做的：它的编号由文件系统生成，服务端重启以后，仍然能根据编号找到同一个文件，所以客户端只需要等待和重试。FUSE 没有考虑这一点，因为它假设文件系统程序退出，挂载也就结束了。
- **请求可以取消。** 现在杀不掉等待中的程序，是因为没有办法要求设备放弃一个请求。

这三处修改都来自同一个原因：FUSE 原本假设客户端和服务端在同一个内核上，一起启动，一起结束。**换一条传送消息的通道很容易，原来的假设却会跟着一起过来。**



### 同样的选择在其他系统中

共享文件时，总要决定“缓存的内容多久核对一次”：

| 系统 | 怎样知道文件变了 | 结果 |
| --- | --- | --- |
| virtio-fs（默认） | 打开时重新读取内容，大小等信息保留一秒 | 简单，可能短暂地看到旧内容 |
| NFS | 打开时核对，信息保留几秒到一分钟 | 同上，可以承受更慢的网络 |
| SMB（Windows 共享） | 服务端允许客户端独占缓存，别人要用时再收回 | 准确，服务端要记住每个客户端 |
| 浏览器缓存网页 | 网站规定期限，过期后询问是否有变化 | 和 virtio-fs 相同的思路 |



## 九、动手实践

### 准备

开两个终端，都进到 mini-vmm 目录。终端 1 启动虚拟机，之后它就是 **guest**；终端 2 留在 **host**。

需要安装 virtiofsd。它不在 PATH 里，不同的发行版放在 `/usr/lib/virtiofsd` 或 `/usr/libexec/virtiofsd`，下面使用前一个。

```sh
# 编译 guest 内核，已经有 guest-kernel/vmlinux 时跳过；--src 换成你的 Linux 源码目录
tools/build_guest_kernel.sh --src ~/upstream/src/linux

# 编译 VMM，准备 guest 的根文件系统
make
tools/build_initramfs.sh

# 要共享的目录
mkdir build/share
```



### 1. 在 host 上编译，在 guest 里运行

把下面的程序保存为 `build/share/hello.c`：

```c
#include <stdio.h>

int main(void)
{
    puts("version 1");
    return 0;
}
```

下面用 `guest#` 和 `host$` 表示命令在哪一边敲，输出较长时只列出有关的几行。

编译它，再启动 virtiofsd。`-static` 让程序不依赖动态库，因为 guest 里没有；末尾的 `&` 让 virtiofsd 在后台运行。它会打印几行 `WARN`，说明自己不是 root，不影响使用：

```text
host$  gcc -static -o build/share/hello build/share/hello.c
host$  /usr/lib/virtiofsd --socket-path=build/fs.sock --shared-dir=build/share &
```

启动虚拟机。`tag=share` 是共享目录的名字，`--mem-backend memfd` 让 virtiofsd 可以访问 guest 内存：

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --mem-backend memfd \
  --device virtio-fs-pci,vhost-user=build/fs.sock,tag=share \
  --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

```text
guest# mkdir /mnt
guest# mount -t virtiofs share /mnt
guest# /mnt/hello
version 1
```

在 host 上把源文件里的 `version 1` 改成 `version 2`，重新编译，guest 里运行的就是新的程序：

```text
host$  gcc -static -o build/share/hello build/share/hello.c
guest# /mnt/hello
version 2
```

反过来也可以，guest 里产生的结果直接留在 host 上：

```text
guest# dmesg > /mnt/boot.log
host$  head -n 1 build/share/boot.log
```

关机。virtiofsd 只为一台虚拟机服务一次，虚拟机退出后它也退出，所以下次要重新启动：

```text
guest# poweroff -f
```



### 2. 看一条命令变成哪些请求

`--log-level=debug` 让 virtiofsd 打印每个请求，用 `grep` 只留下请求的名字和编号：

```text
host$  /usr/lib/virtiofsd --socket-path=build/fs.sock --shared-dir=build/share --log-level=debug 2>&1 | grep -o "opcode.*"
```

它停在这里等待连接。启动虚拟机：

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --mem-backend memfd \
  --device virtio-fs-pci,vhost-user=build/fs.sock,tag=share \
  --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

```text
guest# mkdir /mnt
guest# mount -t virtiofs share /mnt
guest# cat /mnt/hello.c
```

终端 2 里出现了 `cat` 产生的请求，`inode` 就是节点编号，`pid` 是 guest 里 `cat` 的进程号：

```text
opcode=Lookup (1), inode=1, unique=8, pid=72
opcode=Open (14), inode=2, unique=10, pid=72
opcode=Read (15), inode=2, unique=12, pid=72
opcode=Flush (25), inode=2, unique=14, pid=72
opcode=Release (18), inode=2, unique=16, pid=0
```

立刻再执行一次 `cat`，少了 `Lookup`，因为文件名的查找结果在一秒内有效；等几秒再执行，它又出现了。

让 guest 内核清除缓存里的文件，就能看到“忘记”消息。要执行两次：内核清理时，会先放过反复用过的文件。第一次只取消它的“最近用过”标记，第二次才真正清除：

```text
guest# echo 2 > /proc/sys/vm/drop_caches
guest# echo 2 > /proc/sys/vm/drop_caches
```

```text
opcode=Forget (2), inode=2, unique=38, pid=0
```

```text
guest# poweroff -f
```



### 3. host 改了文件，guest 什么时候看到

准备两个文件，再启动 virtiofsd 和虚拟机：

```text
host$  echo "line 1" > build/share/log
host$  echo AAAA > build/share/data
host$  /usr/lib/virtiofsd --socket-path=build/fs.sock --shared-dir=build/share &
```

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --mem-backend memfd \
  --device virtio-fs-pci,vhost-user=build/fs.sock,tag=share \
  --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

先看一直开着的文件。在 guest 里运行 `tail -f`，再从 host 追加一行，guest 里一两秒后出现 `line 2`：

```text
guest# mkdir /mnt
guest# mount -t virtiofs share /mnt
guest# tail -f /mnt/log
line 1
host$  echo "line 2" >> build/share/log
```

按 Ctrl-C 结束 `tail`。

再看映射。`mapfile` 是 mini-vmm 根文件系统里的小工具，这里让它映射 `data`，不停地查看开头的内容，直到变成 `BBBB`，最多等 20 秒：

```text
guest# mapfile wait /mnt/data BBBB 20 nostat &
mapped AAAA
host$  echo BBBB > build/share/data
```

等几秒，没有任何输出：映射里仍然是 `AAAA`。现在让另一个程序打开这个文件：

```text
guest# cat /mnt/data
BBBB
mapped BBBB
```

`cat` 让内核丢掉了旧的缓存页，`mapfile` 的映射也随之更新。

```text
guest# poweroff -f
```



### 4. 符号链接和属主

`/proc/version` 是内核的版本，两边各有一份。创建一个指向它的链接：

```text
host$  ln -s /proc/version build/share/link
host$  /usr/lib/virtiofsd --socket-path=build/fs.sock --shared-dir=build/share &
```

```sh
build/vmm --mode linux --smp 2 --mem 512M --append quiet \
  --mem-backend memfd \
  --device virtio-fs-pci,vhost-user=build/fs.sock,tag=share \
  --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

同一个链接，两边读到的内容不同：

```text
guest# mkdir /mnt
guest# mount -t virtiofs share /mnt
guest# cat /mnt/link
host$  cat build/share/link
```

再看 guest 的 root 创建的文件属于谁：

```text
guest# touch /mnt/new
host$  ls -l build/share/new
guest# chown 5 /mnt/new
chown: /mnt/new: Invalid argument
```

在 host 上，它属于你自己。



### 5. 暂停文件服务端，再杀掉它

保留这台虚拟机。暂停 virtiofsd，然后在 guest 里列出目录：

```text
host$  killall -STOP virtiofsd
guest# ls /mnt
```

命令没有反应，按 Ctrl-C 也不能结束。让 virtiofsd 继续运行：

```text
host$  killall -CONT virtiofsd
```

提示符立刻回来了。请求有了结果，`ls` 才能响应刚才的 Ctrl-C。

再杀掉 virtiofsd，这次把 `ls` 放在后台：

```text
host$  killall -9 virtiofsd
guest# ls /mnt &
guest# uptime
```

mini-vmm 报告了是哪一个服务端断开，`uptime` 正常，虚拟机没有受到影响，只有 `ls` 永远等待。关机时用 `-n` 跳过 `sync`，否则关机命令也会停住：

```text
guest# poweroff -n -f
```



### 6. 用在日常的虚拟机上

同一个 virtiofsd 也可以给 QEMU 使用：

```text
host$  /usr/lib/virtiofsd --socket-path=build/fs.sock --shared-dir=build/share &
```

```sh
qemu-system-x86_64 -accel kvm -cpu host -smp 2 -m 512M -nographic \
  -object memory-backend-memfd,id=mem,size=512M -machine q35,memory-backend=mem \
  -chardev socket,id=c,path=build/fs.sock -device vhost-user-fs-pci,chardev=c,tag=share \
  -kernel guest-kernel/arch/x86/boot/bzImage -initrd build/initramfs.cpio.gz -append "console=ttyS0 quiet"
```

```text
guest# mkdir /mnt
guest# mount -t virtiofs share /mnt
guest# /mnt/hello
version 2
guest# poweroff -f
```

> [!tip] 实际用途
>
> - virt-manager 和 libvirt 里的“共享文件系统”，驱动选择 virtiofs 时，后台运行的就是 virtiofsd。
> - 把源码目录共享给虚拟机，在 host 上用自己的编辑器写代码，在 guest 里编译和测试。
> - 让每次开机自动挂载，在 guest 的 `/etc/fstab` 里加一行：`share /mnt virtiofs defaults 0 0`。

最后清理：

```text
host$  rm -r build/share build/fs.sock build/fs.sock.pid
```



## 附录：查得到的细节

### 名字

| 名字        | 是什么                               |
| --------- | --------------------------------- |
| FUSE      | 文件操作的消息格式，以及内核里的客户端               |
| virtio-fs | 用 virtio 队列传送 FUSE 消息的设备          |
| virtiofs  | guest 里挂载时使用的文件系统类型               |
| virtiofsd | host 上的文件服务端                      |
| tag       | 共享目录的名字，最长 36 字节，正好 36 字节时没有结尾的 0 |

### 队列和配置

| 队列  | 名字      | 内容                                                 |
| --- | ------- | -------------------------------------------------- |
| 0   | hiprio  | `FUSE_FORGET`、`FUSE_BATCH_FORGET`、`FUSE_INTERRUPT` |
| 1 起 | request | 其余全部请求                                             |

配置空间是 `struct virtio_fs_config`：`tag[36]` 和 `num_request_queues`，后者不包括 hiprio，所以队列总数比它多 1。

规范还定义了通知队列，由 `VIRTIO_FS_F_NOTIFICATION` 开启。开启后它占用 1 号，request 队列从 2 号开始，所以驱动不支持时不能提供这个功能。

Linux 的驱动只在 hiprio 里发送 `FUSE_FORGET`，没有实现 `FUSE_INTERRUPT`。

### 一个读请求的内存布局

| 段 | 谁写 | 内容 |
| --- | --- | --- |
| `fuse_in_header` | 驱动 | 操作码、请求编号、节点编号、调用者的 uid、gid、pid |
| `fuse_read_in` | 驱动 | 打开的文件、偏移、长度 |
| `fuse_out_header` | 设备 | 错误码、总长度 |
| 数据 | 设备 | 直接写进 guest 页缓存的页 |

FUSE 的 in 和 out 是对服务端说的：in 是请求，out 是结果。

Linux 驱动按照队列长度限制一个请求的大小：每页数据占一个描述符，再留几个给头部。FUSE 一个请求最多传 1 MB，即 256 页，所以队列长度取 128 时，1 MB 的读取会被拆成好几个请求。mini-vmm 使用 1024。

### guest 的三种缓存

| 缓存 | 保存什么 | 什么时候失效 |
| --- | --- | --- |
| entry cache | 名字对应哪个节点 | 超过答复里的 `entry_valid` |
| attribute cache | 大小、修改时间、权限等属性 | 超过答复里的 `attr_valid` |
| page cache | 文件内容 | 没有期限，由下面三种情况触发 |

| 触发丢掉文件内容的情况 | 条件 |
| --- | --- |
| 打开文件 | 答复里没有 `FOPEN_KEEP_CACHE` |
| 重新取得属性，发现修改时间变了 | 协商了 `FUSE_AUTO_INVAL_DATA` |
| 重新取得属性，发现大小变了 | 没有协商 `FUSE_EXPLICIT_INVAL_DATA`（服务端用它声明由自己通知失效） |

修改内容以后如果把大小和修改时间恢复成原样，一直开着文件的程序就发现不了变化。

`FOPEN_KEEP_CACHE` 和 `FUSE_AUTO_INVAL_DATA` 可以同时使用。前者写在每次打开的答复里，只管打开的那一刻；后者在挂载时协商一次，只管重新取得属性的那一刻。两处分别判断，任何一处要求丢掉，内容就丢掉：

| `FOPEN_KEEP_CACHE` | `FUSE_AUTO_INVAL_DATA` | 文件内容什么时候丢掉 |
| --- | --- | --- |
| 不带 | 启用 | 每次打开时；开着时发现大小或修改时间变了。virtiofsd 默认如此 |
| 带 | 启用 | 只在发现大小或修改时间变了的时候 |
| 不带 | 不启用 | 每次打开时；开着时发现大小变了 |
| 带 | 不启用 | 只在发现大小变了的时候，适合不会修改的文件 |

同时使用的好处是，反复打开一个没有变化的大文件时，不必每次都从 host 重新读取。代价是属性还在有效期内时，重新打开也可能读到旧的内容，所以 `attr_valid` 越长，越晚发现变化。

### virtiofsd 的缓存策略

协议里没有“缓存策略”这个标志，内核不知道 virtiofsd 用的是哪一种。`--cache` 只决定 virtiofsd 在答复里填什么：

| `--cache=` | `entry_valid` 和 `attr_valid` | 打开文件的答复 | 打开目录的答复 |
| --- | --- | --- | --- |
| `never` | 0 | `FOPEN_DIRECT_IO` | 无标志 |
| `auto`（默认） | 一秒 | 无标志 | 无标志 |
| `metadata` | 一天 | `FOPEN_DIRECT_IO` | `FOPEN_CACHE_DIR`、`FOPEN_KEEP_CACHE` |
| `always` | 一天 | `FOPEN_KEEP_CACHE` | `FOPEN_CACHE_DIR`、`FOPEN_KEEP_CACHE` |

所以 `always` 就是“有效期很长，再加上打开时不丢掉内容”。四种策略都会协商 `FUSE_AUTO_INVAL_DATA`，但它要等重新取得属性时才起作用，有效期是一天时，几乎没有这样的机会。

挂载时协商的标志由其他参数决定：`--writeback` 对应 `FUSE_WRITEBACK_CACHE`，`--allow-mmap` 对应 `FUSE_DIRECT_IO_ALLOW_MMAP`。

### 这些标志在内核里对应什么

服务端有三个机会影响 guest 内核的缓存，标志名字的前缀说明了它属于哪一种：

| 什么时候 | 哪个答复 | 影响范围 | 内核保存在 |
| --- | --- | --- | --- |
| 挂载时，一次 | `FUSE_INIT`，标志以 `FUSE_` 开头 | 整个文件系统 | `struct fuse_conn`，每个标志一个同名的成员 |
| 每次打开 | `FUSE_OPEN`、`FUSE_OPENDIR`、`FUSE_CREATE`，标志以 `FOPEN_` 开头 | 这一次打开 | `struct fuse_file` 的 `open_flags` |
| 每次查找名字、取得属性 | `FUSE_LOOKUP`、`FUSE_GETATTR` 等，填写有效期 | 一个名字或一个文件 | `entry_valid` 在 `struct fuse_dentry` 的 `time`，`attr_valid` 在 `struct fuse_inode` 的 `i_time`，都换算成到期的时刻 |

| 名字 | 内核在哪里使用 | 做什么 |
| --- | --- | --- |
| `entry_valid` | `fuse_dentry_revalidate` | 到期后再用到这个名字，重新发送 `FUSE_LOOKUP` |
| `attr_valid` | `fuse_update_get_attr` | 到期后再用到属性，重新发送 `FUSE_GETATTR` |
| `FOPEN_KEEP_CACHE` | `fuse_open`、`fuse_dir_open` | 没有它时调用 `invalidate_inode_pages2`，丢掉这个文件的全部缓存页 |
| `FOPEN_DIRECT_IO` | `fuse_file_read_iter`、`fuse_file_write_iter`、`fuse_file_mmap` | 读写绕过页缓存，每次都发送请求；拒绝共享映射 |
| `FOPEN_CACHE_DIR` | `fuse_readdir` | 把目录里有哪些文件也保存在页缓存里，下次列出时直接使用 |
| `FUSE_AUTO_INVAL_DATA` | `fuse_cache_read_iter`、`fuse_change_attributes_i` | 每次读取前检查属性是否到期；取得新属性后，修改时间变了就丢掉缓存页 |
| `FUSE_EXPLICIT_INVAL_DATA` | `fuse_change_attributes_i` | 大小变了也不丢掉缓存页，由服务端自己通知 |
| `FUSE_WRITEBACK_CACHE` | `fuse_cache_write_iter` | 写入先留在页缓存里，合并后再发送。没有它时每次写入都立刻发送，即 write-through |
| `FUSE_DIRECT_IO_ALLOW_MMAP` | `fuse_file_mmap` | 带有 `FOPEN_DIRECT_IO` 的文件也允许共享映射 |

没有 `FUSE_DIRECT_IO_ALLOW_MMAP` 时，在 `never` 和 `metadata` 下用 `mmap(MAP_SHARED)` 映射文件，会返回 `ENODEV`。使用 `FUSE_WRITEBACK_CACHE` 时，`write` 返回后，host 不一定能立刻看到写入的内容。

### 用户编号的对应

下面假设 virtiofsd 由 host 上编号为 1000 的普通用户运行，格子里是 guest 用户创建的文件在 host 上的属主：

| virtiofsd 的参数 | guest 的 root | guest 的 5 号用户 | guest 的 1000 号用户 | 你的文件在 guest 里的属主 |
| --- | --- | --- | --- | --- |
| 不加参数 | 1000 | 失败 | 1000 | 1000 |
| `--uid-map=:0:1000:1:` | 1000 | 失败 | 失败 | 0 |
| 再加 `--uid-map=:1:100000:65535:` | 1000 | 100004 | 100999 | 0 |

`--uid-map` 的三个数字依次是 guest 的起始编号、host 的起始编号、数量。最后一行把 guest 的 1 号对应到 host 的 100000 号，所以编号 N 对应 100000 + N - 1。这时 guest 的 root 也可以用 `chown` 把文件改成其他用户的。

这一段编号来自 `/etc/subuid` 和 `/etc/subgid`，由系统分给当前用户。`--gid-map` 的用法相同，要同时加上。

创建设备文件总是失败，报告 `Operation not permitted`。

### mini-vmm 的做法

| 项目 | 说明 |
| --- | --- |
| 命令行 | `--device virtio-fs-pci,vhost-user=SOCKET,tag=NAME`，也有 `virtio-fs-mmio`；必须使用 `--mem-backend memfd` |
| 普通队列的数量 | CPU 数量和“后端的队列数减去专门队列数”中较小的一个，后端的队列不够时拒绝启动 |
| 名字 | 由 mini-vmm 提供，不使用 virtiofsd 的 `--tag` |
| virtiofsd 断开 | 报告 socket 路径和进程号，设备进入 `DEVICE_NEEDS_RESET`。Linux 的 virtiofs 驱动不处理这个状态 |
| 设备复位 | 先让 virtiofsd 停止队列，做完手上的请求，再答复驱动；重新协商后再次交出队列 |

### 源码和规范

- OASIS VirtIO Specification：File System Device 一章
- Linux：`fs/fuse/virtio_fs.c`（`virtio_fs_setup_vqs`、`virtio_fs_send_req`、`virtio_fs_send_forget`）、`fs/fuse/file.c`（`fuse_finish_open`、`fuse_cache_read_iter`）、`fs/fuse/inode.c`（`fuse_change_attributes_i`、`fuse_sync_fs`）、`fs/fuse/dev.c`（`request_wait_answer`）、`fs/fuse/dax.c`
- 头文件：`linux/virtio_fs.h`、`linux/fuse.h`
- Linux 提交 `a62a8ef9d97d`（virtio-fs: add virtiofs filesystem）：设计目标，以及和 9P、NFS 的比较
- QEMU `docs/interop/vhost-user.rst`：`VHOST_USER_BACKEND_SHMEM_MAP`，后端请求 VMM 把一段文件映射进 guest，DAX 需要它
- virtiofsd 的 README：`--cache`、`--uid-map`、`--sandbox`
- `mount_namespaces(7)`、`user_namespaces(7)`、`subuid(5)`
