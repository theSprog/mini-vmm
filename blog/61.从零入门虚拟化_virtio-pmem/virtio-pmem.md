# 从零入门虚拟化：virtio-pmem

## 一、同一份数据，为什么在内存里存了两次？

### 1. 两个页缓存

Guest 里的程序读一个文件，文件在 virtio-blk 磁盘上，磁盘是 Host 上的一个镜像文件。数据会经过两个页缓存：

- Host 内核读镜像文件，内容留在 Host 的页缓存里；
- VMM 把它拷贝到 Guest 的内存，Guest 内核把那几页留作自己的页缓存。

同样的内容在同一台机器的内存里占了两份。而且两个内核互不知情：Host 内存紧张时，它不知道 Guest 手里那一份只是缓存，可以随时丢掉。

![virtio-blk 有两份页缓存，virtio-pmem 只有 Host 的一份](./assets/images/pagecache.svg)

### 2. 把文件变成内存

VMM 的 Guest RAM 本来就是一段 `mmap` 出来的内存，登记给 KVM，Guest 就把它当物理内存用。`mmap` 也能映射文件。那么把镜像文件映射进来，同样登记给 KVM，会怎样？

Guest 会多出一段物理内存，它的每一页就是 Host 页缓存里的一页。Guest 对它 load，读到的是文件内容；对它 store，改的是文件的页缓存。没有请求，没有拷贝，没有第二份。

virtio-pmem 就是这样一个设备。名字里的 pmem 是 persistent memory，持久内存。

### 3. 名字来自一种真实的硬件

持久内存（NVDIMM）插在内存插槽上，CPU 用普通的 load/store 访问，断电后内容还在。Linux 为它准备了完整的支持：`nd_pmem` 驱动把它变成 `/dev/pmem0`，文件系统用 DAX 直接访问它。virtio-pmem 借用了这套现成的软件，但是它和真的持久内存有一处根本的不同：

| | 真的持久内存 | virtio-pmem |
|---|---|---|
| 访问方式 | load/store | load/store |
| 背后是什么 | 不丢数据的介质 | Host 的页缓存，是普通内存 |
| 写怎样算持久 | CPU 把 cache line 写出去 | Host 把脏页写到磁盘 |
| 谁能做到这件事 | Guest 自己，用几条指令 | 只有 Host |

最后一行决定了这个设备长什么样。

## 二、设备还剩下什么事？

### 1. 告诉 Guest 内存在哪里

数据面已经没有设备的事了，设备只剩两件事。第一件，配置空间里有两个数：

| 字段 | 含义 |
|---|---|
| `start`，8 字节 | 这段内存的起始 GPA |
| `size`，8 字节 | 长度，字节 |

### 2. 替 Guest 落盘

第二件，一个队列，一种请求：

| 方向 | 内容 | 字节 |
|---|---|---|
| 设备可读 | `type`，0 表示 FLUSH | 4 |
| 设备可写 | `ret`，0 成功，-1 失败 | 4 |

请求里没有地址，也没有长度。规范的要求是：请求之前完成的**所有**写，在回答之前必须做到断电也不丢。Host 上能做到这一点的就是对镜像文件 `fdatasync`。

为什么可以这样做？通过 `MAP_SHARED` 映射做的修改，和 `write()` 写进去的一样，都是页缓存里的脏页。KVM 把 Host 的页映射给 Guest 写时，按可写映射处理，文件系统因此知道这一页脏了。`fdatasync` 不关心它是谁弄脏的。

如果没有这个请求，一切看上去都正常：Guest 重启数据在，VMM 退出数据也在，因为 Host 内核还活着，迟早会写回。只有 Host 断电时数据才会丢，而 Guest 里的数据库刚刚对用户说过“已保存”。

## 三、这段内存放在哪里？

### 1. 它不能是 RAM

Guest 启动时从 E820 表得知哪些物理内存归它分配。这段内存不能写进 E820，否则内核会把它分给进程、放进 slab，镜像文件随即变成一堆随机内容。

所以它对启动代码是不可见的，要等 `virtio_pmem` 驱动读到 `start` 和 `size` 之后，才把它热添加进来，类型是 `ZONE_DEVICE`：有对应的 `struct page`，但是不进分配器。

由此有三个后果：

- **要对齐。** x86 上热添加内存以 2 MiB 的 subsection 为单位，凑不满的尾部用不了，所以本实现要求镜像大小是 2 MiB 的整数倍。
- **不是免费的。** 每 4 KiB 需要一个 64 字节的 `struct page`，放在 Guest 的 RAM 里，大约是容量的 1/64。给一个小内存的 Guest 接很大的 pmem，光是这些结构就可能装不下。
- **能做 DMA 的目标。** 有 `struct page`，别的驱动就能把它交给别的设备。

### 2. 选一个地址

本实现把它放在所有已有内存和 4 GiB 之上，向上取整到 1 GiB。4 GiB 之上除了 RAM 没有别的东西，PCI BAR 在 32 位窗口里；按 1 GiB 对齐，将来两级页表想用大页时不会因为地址不齐而用不上。

两个 pmem 设备就依次往上排。在 512 MiB 内存的 Guest 上挂一个 64 MiB 和一个 6 MiB 的，得到的是：

```text
virtio-pmem-mmio: drive r0 at GPA 0x100000000, 64 MiB
virtio-pmem-pci: drive s0 at GPA 0x140000000, 6 MiB
```

地址按命令行的顺序分配，`/dev/pmem0`、`/dev/pmem1` 这些名字却按 Guest 探测设备的顺序分配。Linux 先探测 virtio-mmio 总线，再探测 PCI，所以两种总线混用时，名字的顺序可能和命令行相反。

### 3. 别的设备也要看得见它

假设 Guest 从 virtio-blk 磁盘用 `O_DIRECT` 读数据，目标 buffer 是 DAX 映射出来的。磁盘驱动把这些页的 GPA 放进描述符，于是磁盘设备要往 pmem 里写。

由 VMM 自己处理的设备用统一的 GPA → HVA 查表，新内存登记过就能找到。麻烦的是把 virtqueue 交给别人的设备：vhost 在内核里，vhost-user 在另一个进程里，它们手里是一份启动时给的内存表。表里只有 RAM，它们碰到 pmem 的地址就会报错。

这个错误的发现条件很苛刻：要同时有 pmem 和 vhost 设备，还要恰好对 DAX 映射做直接 I/O。所以规则应该是“能访问 Guest 内存的，就给它全部内存”，而不是等谁出错了再补：

| 表给谁看 | 应该包含 |
|---|---|
| Guest 的分配器（E820） | 只有 RAM |
| 代替设备访问内存的一方（vhost、vhost-user、vDPA 的 IOTLB） | RAM 和设备内存 |

对 vhost-user 还要多做一步。另一个进程看不到 VMM 的地址空间，每一段都要附上文件描述符和文件内偏移，让它自己映射。RAM 的几段来自同一个 memfd，pmem 这段来自镜像文件，所以每一段必须记住自己的文件，不能假设大家共用一个。

最后，内存表是一份拷贝，发出去之后新增的内存对方不知道。本实现让“发表”这个动作锁住布局，之后再加内存就报错，要求把 pmem 设备写在命令行的前面。在启动时明确失败，好过在运行时某一次 DMA 上失败。

## 四、Guest 怎样使用它？

### 1. 首先它是一个块设备

`/dev/pmem0` 可以像磁盘一样分区、格式化、`dd`。但是它的“读写请求”有些特别：`nd_pmem` 收到之后，直接在当前 CPU 上 `memcpy`，做完就返回。没有队列，没有中断，也不经过 VMM。

所以把它当普通磁盘挂载也能用，而且省掉了 virtqueue 往返。只是文件系统照旧会把内容放进 Guest 的页缓存，第二份又回来了。

### 2. DAX：跳过页缓存

DAX（direct access）让文件系统不用页缓存。`mount -o dax` 之后，进程访问 `mmap` 的文件：

| 步骤 | 普通挂载 | DAX |
|---|---|---|
| 1 | 缺页，内核分配一页 | 缺页 |
| 2 | 发请求把文件内容读进这一页 | 文件系统查出内容在设备的哪个偏移 |
| 3 | 把这一页映射给进程 | 把**设备内存的那一页**映射给进程 |
| 4 | 之后修改这一页，稍后再写回 | 之后修改的就是设备内存 |

第 3 步有一个前提：文件里的一页要正好是设备内存里的一页。所以 ext4 要求文件系统的块大小等于页大小。小的文件系统 `mke2fs` 默认用 1 KiB 的块，挂载时会被拒绝：

```text
EXT4-fs (pmem0): unsupported blocksize for DAX
EXT4-fs (pmem0): DAX unsupported by block device.
```

第二行容易误导人：设备是支持的，原因在第一行。建文件系统时加 `-b 4096` 即可。

### 3. 两级缺页

进程第一次访问某一页时，会发生两次互相独立的缺页：

1. Guest 的页表里没有，Guest 内核处理，就是上面的表。这一次 Host 不知道。
2. 两级页表里没有这个 GPA，退出到 KVM。KVM 找到对应的 HVA，Host 内核从镜像文件里取出这一页，填进两级页表。

第 2 步可能要读磁盘。用 virtio-blk 时，等磁盘是 Guest 自己知道的事，它让出 CPU 去运行别的进程；而 pmem 在 Guest 看来只是一条 load 指令，它不知道这条指令要等多久。

KVM 为此有一个半虚拟化机制 async page fault：发现要等磁盘，就不在原地等，而是给 Guest 一个特殊的缺页异常，意思是“这一页还没好，先做别的”，读完再用一个中断通知它。它只在访问来自 Guest 用户态时有效，因为内核代码不能随便在任意一条指令上被切走。所以：

| 访问来自 | 等磁盘时的 vCPU |
|---|---|
| 进程直接读 DAX 映射 | 运行别的进程 |
| 内核替进程拷贝，例如 `read()`、直接读 `/dev/pmem0` | 停下，直到这一页读完或者有中断要处理 |

## 五、从 fsync 到磁盘

### 1. 一次 store 走到哪里

| 位置 | 怎样到达 | 能扛住什么 |
|---|---|---|
| vCPU 的 cache 或 Host 的页缓存 | store 指令本身 | Guest 崩溃、Guest 复位、VMM 退出 |
| 磁盘 | FLUSH 请求，`fdatasync` | Host 断电 |

第一行有个有趣的结果。Guest 里改一个映射的文件，不 `fsync`，直接 `reboot -f`：virtio-blk 上改动丢失，因为它还在 Guest 的页缓存里；pmem 上改动还在，因为它从来不在 Guest 里。

不要因此认为 pmem 更安全。**Guest 崩溃后仍在，不等于断电后仍在。** 程序仍然必须 `fsync`。

### 2. fsync 触发的路径

```text
进程 fsync / msync
  文件系统：把 cache line 写出去，需要时提交日志，发出带 REQ_PREFLUSH 的 bio
    nd_pmem：看到 PREFLUSH 或 FUA，调用这个区域的 flush 回调
      virtio_pmem：放一个 FLUSH 请求进队列，睡眠
        VMM：fdatasync(镜像)，写 ret，中断
      醒来，检查 ret，非 0 就变成 -EIO
  文件系统把错误交给进程
```

真的持久内存在第三行执行几条 CPU 指令就完了，virtio-pmem 在那里换成一次往返。Linux 用区域上的 `ND_REGION_ASYNC` 标志记住这个差别。

启动时的内核日志里可能有一行 `unable to guarantee persistence of writes`。它来自 `nvdimm_has_flush()`：这个函数先检查区域背后有没有登记 DIMM，virtio-pmem 没有，于是得到“不知道能不能刷”，还没有看到驱动其实提供了 flush 回调。上面这条路径不受影响，用 `strace` 看 VMM 的 `fdatasync` 就能确认。

### 3. 有一种用法必须拒绝

为真的持久内存写的程序可以用 `MAP_SYNC` 映射文件，内核保证文件系统的元数据已经落盘，之后程序只用 CPU 指令就能让数据持久，完全不进内核。

在 virtio-pmem 上，程序执行的那几条指令只能把数据送到 Host 的内存，它却以为已经持久了。所以 Linux 对 `ND_REGION_ASYNC` 的区域拒绝 `MAP_SYNC`，`mmap` 返回 `EOPNOTSUPP`。宁可让程序启动失败，也不能让它得到假的保证。

## 六、和 virtio-blk 比，快在哪里？

### 1. 只读，文件反复被访问

同一个 Guest、同一个 192 MiB 的文件，ext4，fio 用 `mmap` 引擎做 10 万次 4 KiB 随机读。下面是一次运行的例子，绝对值取决于机器，应该看的是两行之间的关系：

| 每次访问 | KVM exit | 中断 | IOPS | Guest 页缓存增长 |
|---|---|---|---|---|
| virtio-blk | 1.36 | 0.68 | 13812 | 202 MiB |
| virtio-pmem | 0.61 | 0.04 | 89445 | 8 MiB |

- virtio-blk 的 exit 是通知和中断带来的，每次没有命中页缓存都要一次往返。文件全部读进来之后，页缓存的增长就是整个文件的大小。
- virtio-pmem 的 exit 是两级缺页，**每一页只有第一次访问才有**。随机访问的次数越多，平均值越低，全部碰过一遍之后就降到零。剩下的 8 MiB 是文件系统的元数据，它们仍然用页缓存。

要公平一点：文件全部进入 Guest 页缓存之后，virtio-blk 也没有 exit 了，两者的速度会一样，差别只剩内存占用。

### 2. 每次写都要持久

换成 2000 次 4 KiB 随机写，每次写之后 `fsync`：

| 每次写 | 用户态 exit | 设备寄存器 exit | IOPS |
|---|---|---|---|
| virtio-blk | 0.83 | 0 | 72 |
| virtio-pmem | 2.79 | 2 | 69 |

优势完全消失。时间都花在 Host 的 `fdatasync` 上，不论数据是怎样送到 Host 页缓存的，落盘一样慢。

pmem 甚至多出两次用户态 exit。每次 `fsync` 在 ext4 上引起两次 flush（日志内容一次，提交标记一次），而 `virtio_pmem` 驱动每次发请求之前，先读一次设备状态寄存器，看设备有没有要求复位。这个寄存器由 VMM 模拟，读一次就是一次完整的用户态往返。virtio-blk 的驱动不做这个检查。

### 3. 结论

| 负载 | 适合 |
|---|---|
| 很多 Guest 共用同样的内容，或者 Guest 内存小而文件大 | pmem，缓存只在 Host 有一份 |
| 随机读，大量 `mmap` | pmem，没有请求 |
| 每次写都落盘 | 没有区别，瓶颈在磁盘 |
| 数据远大于 Host 内存，经常要等磁盘 | virtio-blk，多个请求可以同时在路上；pmem 一次缺页只读一处 |

## 七、代码

设备本身很小，值得看的是周围的改动：

```text
src/virtio/pmem.c        配置空间、FLUSH 请求、--device 的两个类型
src/block/blockdev.c     blk_map：把整个镜像映射成可写内存
src/mem.c                mem_add_file 登记设备内存；mem_free_gpa 选地址；
                         mem_next_slot 遍历全部内存，mem_next_ram_slot 只有 RAM；
                         mem_share_layout 锁住布局
src/vhost/               内存表用 mem_next_slot，vhost-user 每段用自己的 fd 和偏移
```

处理请求的部分只有这么多：

```c
if (type != VIRTIO_PMEM_REQ_TYPE_FLUSH) {
    /* 不认识的请求，ret 保持 -1 */
} else {
    if (blk_flush(p->blk) == VMM_OK)
        resp.ret = 0;
}
```

`ret` 先填成 -1，只有成功时才改成 0。反过来写，任何一条忘记处理的失败路径都会变成“已经落盘”。

落盘可能要很久，所以它在 I/O 线程上执行，发出请求的 vCPU 可以去运行别的进程。

不支持只读的镜像。设备没有任何字段可以告诉驱动“这段内存不能写”，Guest 会照常挂载，直到第一次写时才出问题，所以在启动时就拒绝。

## 八、反直觉的地方

- **数据面的代码是零行。** 设备统计里读写次数都是 0，只有 flush。
- **`fdatasync` 能刷掉不是 `write()` 写的数据。** 共享映射里的修改就是文件的脏页。
- **没有 flush 也看不出问题。** 重启 Guest、杀掉 VMM 都不会丢数据，只有 Host 断电会。所以测试不能靠“重启后数据还在”来判断 flush 是否正确。
- **错误没有地方可去。** 块设备的读写可以返回失败，load 指令不行。镜像在运行中被截短，或者磁盘满了而 Guest 第一次写到文件的空洞，Host 就拿不出这一页，VM 只能停止。
- **pmem 会消耗 Guest 的 RAM。** 每一页都要有一个 `struct page`。
- **flush 比 virtio-blk 更贵。** 多一次寄存器读，而且驱动用一把锁让请求一个一个发。

## 九、为什么验证是充分的？

| 判据 | 覆盖什么 |
|---|---|
| Host 直接看镜像 | 先用 `debugfs` 查出文件在镜像里的偏移。Guest 只执行 store，没有任何系统调用，Host 随即在那个偏移读到新内容；反过来 Host 改镜像，Guest 的映射里也看到 |
| virtio-blk 作对照 | 同一个镜像、同样的步骤，store 之后 Host 看不到，`fsync` 之后才看到。没有这一组，上一条可能只是因为 Guest 碰巧写回了 |
| 让 `fdatasync` 变慢 | 用 `strace` 把 VMM 的每次 `fdatasync` 推迟 0.5 秒，Guest 的 `fsync` 至少也要 0.5 秒。提前回答的实现会在这里露馅 |
| 让 `fdatasync` 失败 | 注入 `EIO`，Guest 的 `fsync` 必须报告 I/O 错误 |
| 对 pmem 做 DMA | 磁盘直接读进 DAX 映射，再从映射写到磁盘；一块盘由 VMM 处理，一块由另一个进程处理 |
| 单元测试 | 请求的每种切分、过短的请求、未知类型，以及内存布局锁住之后的拒绝 |

第三、四行针对的是“没有 flush 也看不出问题”：既然不能真的断电，就去改变 `fdatasync` 本身，看它的耗时和结果有没有原样传到 Guest 的应用。

## 十、自己动手

准备一个里面有文件的镜像。文件在建文件系统时就放进去，便于查出它的位置：

```sh
mkdir -p tree; head -c 16M /dev/urandom > tree/data
truncate -s 64M p.img; mke2fs -q -F -t ext4 -b 4096 -d tree p.img
echo $(( $(debugfs -R 'bmap /data 0' p.img 2>/dev/null) * 4096 ))     # data 在镜像里的偏移
strace -f --seccomp-bpf -e trace=fdatasync -o flush.txt \
    ./build/vmm --mode linux --smp 2 --mem 512M \
    --drive id=p0,file=p.img --device virtio-pmem-pci,drive=p0 \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

Guest 里：

```sh
grep -i persistent /proc/iomem                  # 这段物理内存
mkdir -p /m; mount -t ext4 -o dax /dev/pmem0 /m
grep Cached /proc/meminfo; sha256sum /m/data; grep Cached /proc/meminfo
```

不要退出 Guest，在 Host 的另一个终端里数一下到目前为止有多少次落盘：`wc -l flush.txt`。然后在 Guest 里改映射的内容：

```sh
mapfile store /m/data hello-from-guest          # 只有 store，没有 msync
```

在 Host 上看镜像，把 `OFF` 换成刚才的偏移：

```sh
dd if=p.img bs=1 skip=OFF count=16 status=none; echo
wc -l flush.txt
```

内容已经在文件里了，而 `flush.txt` 没有增加，没有人为它落过盘。再回到 Guest 执行 `mapfile write /m/data hello-from-guest`（它会 `msync`），`flush.txt` 就多出一行。

把 `virtio-pmem-pci` 换成 `virtio-blk-pci`，挂载 `/dev/vda` 并去掉 `-o dax`，重复以上步骤，比较 `Cached` 的变化和 Host 看到内容的时机。

测量和测试：

```sh
tests/blk_fio.py --devices virtio-blk-pci,virtio-pmem-pci --fs --engine mmap --depths 1 --rw randread
tests/blk_fio.py --devices virtio-blk-pci,virtio-pmem-pci --fs --engine psync --depths 1 --rw randwrite --fsync 1 --ios 2000
make test unit virtio-pmem
tests/mutate.py virtio-pmem
```

## 十一、参考资料

- OASIS Virtual I/O Device (VIRTIO) Version 1.4，PMEM Device：配置空间、FLUSH 请求、持久化的要求
- Linux `Documentation/filesystems/dax.rst`：DAX 的挂载选项与限制
- Linux `drivers/nvdimm/virtio_pmem.c`、`drivers/nvdimm/nd_virtio.c`：驱动与 flush 请求；`drivers/nvdimm/pmem.c`：`/dev/pmem0`
- Linux `include/uapi/linux/virtio_pmem.h`；`mmap(2)` 的 `MAP_SHARED`、`MAP_SYNC`
