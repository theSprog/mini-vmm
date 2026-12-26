# 从零入门虚拟化：VDUSE

## 一、一个进程怎样给 Host 自己当磁盘？

### 1. 问题

把磁盘的处理代码放进一个单独的进程，是存储软件常见的做法：镜像格式、缓存、网络协议都在用户态，崩溃了不影响别人。如果用磁盘的是一台 VM，路已经很多，VMM 把 virtqueue 交给那个进程就行。

容器没有 VMM。它用的是 Host 内核里的文件系统，而文件系统要的是一个块设备：`/dev/` 下的一个节点，背后是内核里的一个块驱动。于是问题变成：**怎样让一个普通进程出现在内核的块设备列表里？**

| 做法 | 协议 | 数据怎么过去 |
|---|---|---|
| NBD | 自己的网络协议 | 每个请求经 socket 拷贝 |
| FUSE 上放一个文件，再套 loop | 文件系统的协议 | 多走一层文件系统 |
| ublk | 自己的命令格式，走 io_uring | 只有块设备能用 |
| **VDUSE** | virtio | 共享内存里的 virtqueue |

VDUSE（vDPA Device in Userspace）的想法是不再发明协议：内核里本来就有 virtio-blk 驱动，它会往环里放请求，会等中断。只要一个进程能看到那个环，它就可以当设备。

### 2. 和直觉相反的方向

平时说 virtio，驱动在 Guest 里，设备在 Host 上。VDUSE 里**驱动在 Host 内核里，设备在 Host 的用户态进程里**：内核向一个进程发请求，等这个进程回答。

由此带来两个贯穿全文的后果：

- **不能相信设备。** 平时是设备提防驱动，这里内核还要提防设备。一个普通进程写错了数据，不能让内核崩溃；一个进程死了，不能让内核一直等。
- **设备的寿命不等于进程的寿命。** 块设备上可能挂着文件系统。进程退出时，内核不能让块设备凭空消失。

### 3. vDPA 总线：同一个设备，两种用法

VDUSE 设备不直接变成 `/dev/vdX`。它先出现在内核的 **vDPA 总线**上。总线把“设备能做什么”（设置环的地址、读写 status、通知）抽象成一组操作（`struct vdpa_config_ops`），上面有两个驱动可以选：

| 绑定的驱动 | 驱动 virtio 设备的是谁 | 结果 |
|---|---|---|
| `virtio_vdpa` | Host 内核自己的 virtio-blk | Host 上多出 `/dev/vdX` |
| `vhost_vdpa` | 打开 `/dev/vhost-vdpa-N` 的 VMM，再往里是 Guest 的 virtio-blk | VM 多出一块磁盘 |

```text
             容器 / 文件系统                         Guest 的 virtio-blk
                   |                                         |
             Host 的 virtio-blk                             VMM
                   |                                         |
              virtio_vdpa                               vhost_vdpa
                   +------------- vDPA 总线 -----------------+
                                     |
                                vduse 模块            （内核）
  ---------------------------- /dev/vduse/disk0 --------------------------
                                     |
                                vduse-blk 进程 --- disk.img
```

同一个进程、同一段代码，换一个绑定就从给容器用变成给 VM 用，进程自己甚至不需要重启。这是 VDUSE 相对于只做一头的方案的主要价值。

## 二、内核和进程怎样说话

### 1. 三个入口

| 入口 | 做什么 |
|---|---|
| `/dev/vduse/control` | 创建和删除设备 |
| `/dev/vduse/NAME` 上的 ioctl | 进程问内核：协商结果是什么，环在哪，这个地址对应哪段内存；进程通知内核：给驱动发中断 |
| `/dev/vduse/NAME` 上的 read/write | 内核问进程：一条消息，要求回答 |

创建时一次说清设备的全部静态信息：设备类型（2 是磁盘）、feature、队列数、配置空间的内容。之后驱动读写 feature 和配置空间都由内核直接应答，不打扰进程。这符合“不能相信设备”：能由内核应答的就不去等一个可能不回答的进程。

创建之后设备还没有接到总线上，要管理员执行：

```text
vdpa dev add name disk0 mgmtdev vduse
```

创建和接入分成两步，因为它们的权限不同。写数据面的程序只需要 `/dev/vduse` 的读写权限，而决定这个设备能不能成为系统里的一块磁盘，是 root 的事。

### 2. 只有三种消息

| 消息 | 什么时候来 | 进程要做什么 |
|---|---|---|
| `SET_STATUS` | 驱动写了 status | 见下表 |
| `GET_VQ_STATE` | 停下一个环之后 | 回答处理到了哪个位置 |
| `UPDATE_IOTLB` | 一段地址换了内存 | 丢掉旧的映射 |

环的地址、大小、是否启用都没有消息，内核记下来，等进程自己来问。什么时候问由 status 决定：

| status 里新出现的位 | 进程的动作 |
|---|---|
| FEATURES_OK | `VDUSE_DEV_GET_FEATURES` 读出协商结果，不能接受就回答失败 |
| DRIVER_OK | 对每个环 `VDUSE_VQ_GET_INFO`，用得到的地址启动它 |
| 变成 0 | 停下所有环，丢掉所有映射 |

virtio 规范保证驱动在 DRIVER_OK 之前把环配置好、之后才 kick，所以等到 DRIVER_OK 再一次读出全部参数是够的。

本实现因此很小：对 virtio 层来说，VDUSE 是又一种 transport，和 PCI、MMIO 并列。磁盘的代码（`struct virtio_blk`）和环的代码一行没有改。

### 3. kick 和中断

两个方向都不走消息，因为它们是每个请求都要发生的：

- **kick**：进程创建一个 eventfd，用 `VDUSE_VQ_SETUP_KICKFD` 登记。驱动通知时内核写它，进程的事件循环醒来。
- **中断**：进程调用 `VDUSE_VQ_INJECT_IRQ`。内核在一个工作队列里调用驱动的回调；驱动在 Guest 里时，回调写 VMM 登记的 eventfd，由 KVM 注入。

## 三、进程怎样看到驱动的内存

### 1. IOVA

环里的地址不是物理地址，更不是进程的指针，而是 IOVA：设备看到的地址，由内核定义它指向哪里。这也是 VDUSE 强制要求 `VIRTIO_F_ACCESS_PLATFORM` 的原因，这个 feature 的含义就是“设备访问内存要经过平台的翻译”。

进程遇到一个没见过的 IOVA，用 `VDUSE_IOTLB_GET_FD` 问内核。回答是一个 fd，加上它覆盖的范围 `[start, last]`、文件内偏移和允许的方向。进程 `mmap` 它，以后这个范围内的地址都用同一个映射。

### 2. bounce buffer：Host 内核不会把自己的内存交出去

驱动是 Host 内核时，一个 4 KiB 的读请求，目标可能是 page cache 里的任意一页。能不能把这一页映射给进程？

不能。mmap 的单位是页，而内核的 buffer 常常比页小，同一页里可能还有别的内核数据。把它映射给一个普通进程，等于让它读写不相干的内核内存。

所以 vduse 模块准备一块 **bounce buffer**，只把它给进程看：

```text
写磁盘：驱动的页  --内核拷贝-->  bounce buffer  --进程 pwrite-->  镜像
读磁盘：镜像  --进程 pread-->  bounce buffer  --内核拷贝-->  驱动的页
```

拷贝发生在驱动做 DMA map 和 unmap 的时候。代价是每个请求多一次拷贝，换来的是进程只能看到它该看的数据。

### 3. 给 VM 用时没有拷贝

绑定 vhost-vdpa 时，内存是 Guest 的，由 VMM 登记给内核。这时交给进程的 fd 就是承载 Guest RAM 的那个 memfd，IOVA 就是 GPA，进程直接读写 Guest 的 buffer。

这里进程能看到整个 Guest 的内存。和上面并不矛盾：是谁的内存，由谁来决定能不能给。VMM 登记时就同意了，Host 内核对自己的内存没有同意。

### 4. 映射什么时候失效

- 绑定 vhost-vdpa 时，VMM 换一次内存表，内核就发一条 `UPDATE_IOTLB`。进程把受影响的段标记为失效，新的地址重新去问；正在运行的环还映射在旧的段上，等环停下来才真正 `munmap`。
- 绑定 virtio-vdpa 时**没有这条消息**。环的内存在驱动离开时释放，下一次很可能在另一个地方，IOVA 却可以相同。所以复位（status 变成 0）时必须丢掉所有映射。漏掉这一步，第一次绑定一切正常，解绑再绑定之后设备读的是一段没人写的旧内存。

## 四、进程死了怎么办

### 1. 内核做了什么

进程死亡时，内核关闭它的文件描述符。vduse 模块在 `vduse_dev_release` 里只做一件事：把已经被读走、还没有回答的消息放回队列。设备不动，总线上的绑定不动，`/dev/vdX` 还在。

驱动看到的只是一块突然变慢的磁盘：请求放进环里，没有人取，也没有错误。virtio-blk 驱动没有给请求设超时，所以会一直等。对存储来说这是合理的选择：报错会让文件系统变成只读，而等待可以在进程重启之后继续，应用只觉得卡了一下。

### 2. 为什么接着做是可能的

新进程用同一个名字启动，创建时得到 `EEXIST`，于是知道自己是接管者。它需要三样东西，都还在：

| 需要 | 在哪里 |
|---|---|
| 协商的 feature、环的地址 | 内核记着，`GET_FEATURES`、`VQ_GET_INFO` |
| 请求本身 | 环里，环在共享内存里 |
| 前一个进程做到了哪里 | 环里的 `used.idx` |

第三样值得细想。设备自己的进度有两个数：从 avail 环取到了哪里（`last_avail`），往 used 环还到了哪里（`used.idx`）。前者只在死掉的进程的内存里，后者在共享内存里。

```text
           used.idx = 5            last_avail = 8（随进程消失）
               |                        |
 ... 3  4  |  5   6   7  |  8   9   ...
   做完了  |  取走了，没做完  |  没有取
```

如果从头问内核“avail 走到哪了”，请求 5、6、7 就永远没有人做，驱动会一直等。从 `used.idx` 开始，5、6、7 会被重新做一遍。

重做正确需要两个条件：

1. **按取的次序完成。** 否则 `used.idx = 5` 只说明做完了 5 个，不说明是哪 5 个。本实现一个线程逐个处理，天然满足。并行完成的后端要另外记一份在途请求的表。
2. **重做没有害处。** 磁盘的读和写都可以重做：驱动还没有收到完成，那段数据处在“写了一部分也合法”的状态。网卡发包就不满足，重做会多发一份。

packed 环没有 `used.idx`，设备的位置只存在于进程里，所以本实现不提供 packed 环。

### 3. 还有两样东西会丢

环里的状态是对的，通知却可能已经丢了：

- **死后才来的 kick。** 内核写的是前一个进程登记的 eventfd，没有人在读。驱动已经通知过，不会再通知一次。所以接管时要主动把每个环看一遍。
- **写好了 used，还没发中断就死了。** 驱动不知道有完成在等它。所以接管时给每个环补一个中断。多余的中断是合法的，驱动看一眼环，没有新东西就返回。

这两种情况的窗口都很窄，靠随机杀进程很难稳定碰到。本实现在单元测试里把环直接摆成这个样子，再启动服务端。

### 4. 怎么知道驱动在不在用

接管者要分清两种情况：驱动已经 DRIVER_OK，要立刻启动环；或者设备没有人用，等消息就好。VDUSE 没有“读 status”的接口。

可以从另一个接口推出来：`VDUSE_DEV_INJECT_CONFIG_IRQ`（通知驱动配置有变化）只有在 DRIVER_OK 之后才被接受，否则返回 `EINVAL`。发一次试试，成功就说明驱动在用。副作用是驱动把配置空间再读一遍，没有害处。

### 5. 内核什么时候放弃

请求可以一直等，控制消息不行。驱动复位设备时，内核发出 `SET_STATUS`，等进程回答。等待时间由 `/sys/class/vduse/NAME/msg_timeout` 决定（单位是秒，0 表示不限）。超时之后，内核把设备标记为坏的（`vduse_dev_broken`）：

- 当前这次操作失败，驱动得以继续往下走，例如完成解绑；
- 以后对它的每一个 ioctl 都返回 `EPERM`，每一次等待都立刻失败。

坏了的设备不能恢复，新进程接管不了，只能从总线上取下、删除、重新创建。本实现启动时如果遇到这样的设备，就自己删除再建一个；它还在总线上时删不掉，这时报错并说明先要做什么。

## 五、最难的地方：设备侧的故障会冻住内核

### 1. 一次看上去很普通的清理

服务进程崩溃了，管理员决定不要这块磁盘了：

```text
vdpa dev del disk0
```

如果这时有一个请求在环里，这条命令**不会返回**，用 Ctrl-C 和 `kill -9` 也停不下来。`msg_timeout` 救不了它。

原因在取下设备的次序里：

```text
vdpa dev del
  └─ virtio-blk 的 remove
       ├─ 1. 删除块设备：等所有在途请求结束      <- 停在这里
       └─ 2. 复位设备：发 SET_STATUS，有超时     <- 走不到
```

先等请求再复位，这个次序对正常的设备是对的，先复位会丢掉正在写的数据。但是设备死了，第一步就永远等不到。会超时的是控制消息，而第一步里没有控制消息。

解决办法反而是**先把服务进程重新启动**：请求做完，第一步结束，后面顺利走完。所以取下一块 VDUSE 磁盘的正确次序是：确认服务进程活着，取下设备，最后停进程。

### 2. 为什么测试要在 Guest 里做

卡住的命令处在 D 状态（不可中断的睡眠），内核线程和锁都留在那里，只能重启机器才能清掉。测试一个“服务进程死掉”的功能，写错一处就会在开发机上留下一个。

所以本实现把崩溃、超时、取下设备这些情形都放在一次性的 Guest 里：那个 Guest 的内核就是这里的“Host 内核”，服务进程在 Guest 里作为 root 运行。全部通过之后才在真正的 Host 上做一遍正常的流程，以及只有 Host 能做的那一项：交给另一台 VM（它需要 KVM）。

### 3. VMM 一侧：复位之后映射还在不在

绑定 vhost-vdpa 时，VMM 也多一条要处理的规则。VMM 启动时把 Guest 内存映射给设备，以后 Guest 每次重启都会复位设备。映射要不要重新下发？

vhost-vdpa 用后端 feature `VHOST_BACKEND_F_IOTLB_PERSIST` 回答：提供它的设备，复位不影响映射。VDUSE **不提供**它。这时：

- 不能假设映射还在：没有任何东西保证。
- 也不能直接重新下发：vhost-vdpa 自己还记着旧的映射，新的 UPDATE 和它重叠，会被拒绝。

所以对这样的设备，每次启动队列之前先逐段 INVALIDATE 再 UPDATE。实际的 VDUSE 复位之后映射恰好还在，漏掉这一步也能正常工作，这正是它容易被漏掉的原因：它依赖的是实现的巧合，不是接口的保证。

## 六、为什么验证是充分的

| 可能的错误 | 怎样暴露 |
|---|---|
| 数据错位、丢失 | 读写都用 direct I/O，绕过 page cache，再从镜像文件一侧比对，而不是写完读回来自己和自己比 |
| 接管后漏掉在途请求 | 四个进程同时写，杀进程之前先确认四个请求都停在环里，新进程启动之后四个都要完成 |
| 漏掉的写被旧数据掩盖 | 每个写入者交替写两份不同的数据，漏掉一次就会留下另一份的内容 |
| 复位后还用旧的映射 | 解绑再绑定同一个驱动，再读一遍 |
| 丢失的 kick 和中断 | 单元测试把环摆成“有请求没 kick”“有完成没中断”的样子，用真实的服务端代码接管 |
| 服务进程自己和自己一致，却不符合协议 | 驱动始终是 Linux 自己的 virtio-blk，中间是 Linux 自己的 vduse 和 vhost-vdpa |

此外，每个检查都用故意写错的代码验证过它会报错（`python3 tests/mutate.py vduse --e2e`）。例如让接管者从环的开头而不是 `used.idx` 开始，“杀五次”的用例就会失败。

## 七、自己动手

需要 Host 内核有 `CONFIG_VDPA_USER`、`CONFIG_VIRTIO_VDPA` 和 `CONFIG_VHOST_VDPA`，以及 iproute2 里的 `vdpa` 命令。普通用户先运行一次 `sudo tools/setup_privileges.sh`，它把 `/dev/vduse` 交给 kvm 组，并安装 `minivmm-vduse`，用来把名字以 `minivmm-` 开头的设备接到总线上。

### 1. 一块由进程提供的磁盘

```bash
make
truncate -s 64M disk.img
build/vduse-blk --name=minivmm-demo --blk-file=disk.img --verbose &
SERVER=$!
sudo minivmm-vduse attach minivmm-demo virtio
```

最后一条命令打印出 `/dev/vdX`。`--verbose` 的日志里能看到整个协商：status 一步步变化，DRIVER_OK 时环启动，第一个请求到来时进程去要 bounce buffer 的映射。

```bash
mkfs.ext4 /dev/vdX
file disk.img
```

`file` 报告 `disk.img` 是一个 ext4 文件系统：刚才 mkfs 写的每一个块，都是内核交给这个进程、由它写进文件的。

### 2. 杀掉它

```bash
kill -9 $SERVER
dd if=/dev/vdX of=/dev/null bs=1M iflag=direct &
```

`dd` 停住，没有报错。再启动一个：

```bash
build/vduse-blk --name=minivmm-demo --blk-file=disk.img &
SERVER=$!
```

日志里出现 `taken over from the previous server`，`dd` 随即完成。

### 3. 换给一台 VM

```bash
sudo minivmm-vduse detach minivmm-demo
sudo minivmm-vduse attach minivmm-demo vhost
```

服务进程没有重启。这次打印的是 `/dev/vhost-vdpa-N`，交给 VMM：

```bash
build/vmm --mode linux --mem 256M --mem-backend memfd \
    --device virtio-blk-pci,vdpa=/dev/vhost-vdpa-N \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

Guest 里的 `/dev/vda` 就是刚才那个文件系统。

### 4. 收尾

```bash
sudo minivmm-vduse detach minivmm-demo
kill $SERVER
```

次序不要反过来。先停进程的话，设备还接在总线上，它会说 `waits for a new server`，设备留着等下一个进程。

## 参考资料

- Linux `Documentation/userspace-api/vduse.rst`、`include/uapi/linux/vduse.h`
- Linux `drivers/vdpa/vdpa_user/vduse_dev.c`（消息、超时、`vduse_dev_release`）、`drivers/vdpa/vdpa_user/iova_domain.c`（bounce buffer）
- Linux `drivers/virtio/virtio_vdpa.c`、`drivers/vhost/vdpa.c`
- OASIS VirtIO Specification：Device Initialization、Split Virtqueues
