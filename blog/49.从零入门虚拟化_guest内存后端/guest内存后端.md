# 从零入门虚拟化：Guest 内存后端

之前的 mini-vmm 只用一种方式分配 Guest RAM：

```c
p = mmap(NULL, ram_size, PROT_READ | PROT_WRITE,
         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
```

VMM 再通过 `KVM_SET_USER_MEMORY_REGION` 把 GPA 范围与自己的 HVA 范围关联起来。Guest 运行时，CPU 通过 EPT/NPT 把 GPA 翻译成 HPA；如果二级页表尚未建立映射，KVM 根据 memslot 找到 HVA，再借助 Host 内存管理取得底层页，建立二级映射。

**HVA 是 KVM 管理普通 Guest RAM 时使用的地址，不是硬件每次 Guest 访存必经的一层翻译。**

对于普通非机密虚拟机，Guest RAM 的底层内存对象可以由 VMM 选择。这一章先问：为什么原来的私有匿名内存不够用？为什么共享以后又需要考虑大页、预留、预分配和锁页？



## 一、后端应该靠近数据的实际消费者

### 为什么要有 vhost-net？

最直接的 virtio-net 实现，是在 VMM 里完成设备模拟。Guest 提交 TX descriptor 后，QEMU 用户态后端解析 virtqueue，通过 TAP 将报文交给 Host 内核，再更新 used ring，通知 Guest。

即使已经有 ioeventfd 和 irqfd，普通用户态后端依然需要参与数据面：

1. Guest kick，KVM signal eventfd。
2. QEMU 后端线程处理通知，解析 virtqueue，构造 iovec。
3. QEMU 通过 `writev()` 等接口将报文交给 TAP。
4. QEMU 更新 used ring，并在需要时通知 Guest。

问题是：**报文本来最终就由 Host 内核消费，为什么还要绕到 QEMU 用户态去执行数据处理逻辑？**

vhost-net 将 virtqueue 消费、报文收发、完成通知等数据面工作交给 Host 内核中的 vhost worker。

QEMU 仍然负责设备配置、控制面和资源管理，但不需要逐批处理报文。它通过 `/dev/vhost-net` 的 ioctl 设置内存表、vring 地址、kick/call eventfd 和 TAP 后端。

vhost worker 自身仍可能需要唤醒、调度；省下的是 QEMU 数据面线程的参与、相关系统调用和不必要的执行域切换，而不是所有调度开销。

![三种 virtio-net 后端的执行域与 Guest RAM 的关系](./assets/images/backend-domains.svg)

这里的「后端在内核」并不意味着重新 `vmalloc()` 一份 Guest RAM。搬迁的是代码的执行位置，不是 RAM 的存放位置。

旧版 vhost worker 借用 VMM 的 `mm`，现代实现中的 `vhost_task_create()` 使用 `CLONE_VM` 共享地址空间（具体实现随内核版本而异）。

因此 vhost 可以使用 VMM 的用户态地址访问 virtqueue 和 buffer；页表中的用户态属性并没有消失，仍需遵守 uaccess、SMAP 等访问约束。



### vhost-net 并不等于 zero-copy

读取 avail index、读取 descriptor、更新 used ring 等操作，可以通过 `get_user`、`put_user`、`copy_from_user` 等接口直接访问原来的用户映射。把一个 descriptor 读到局部变量，并不是我们通常担心的大规模 payload 拷贝。

普通 TX copy 路径中，vhost 根据 descriptor 构造 iovec/iov_iter，再直接调用内核 socket 的 `sendmsg` 操作。TAP 等后端可能仍需将 payload 复制到 skb。普通 QEMU 后端也可以直接把指向 Guest RAM 的 iovec 交给 TAP，而不是先复制一份到 QEMU 自己的临时 buffer。

所以，两种优化必须分开理解：

| 优化 | 消除的主要开销 |
|---|---|
| ioeventfd / irqfd | 通知路径上的 VMM 用户态参与 |
| vhost-net | 数据面上的 VMM 用户态参与 |
| Zero-copy | payload 的内存复制 |

真正的 zero-copy 则可以让下游 skb 引用原始页（例如 vhost-net/TAP 中的相关路径，是否启用取决于内核版本、能力和配置）。这又带来了另一个问题：Guest 什么时候才能回收这个 buffer？

![Copy 与 zero-copy 的 buffer 占用时间](./assets/images/buffer-lifetime.svg)

Copy 路径在下游成功接收独立副本后，就可以归还 Guest buffer；zero-copy 必须等到下游不再使用原始 buffer，否则 Guest 收到完成通知后将其复用，原始报文可能被覆盖。后者还需要考虑页引用、异步完成、reset、teardown 和迁移。

**拷贝不仅是数据搬运，也是一种生命周期解耦机制。**

假设有 256 个可并发使用的 buffer，平均占用时间由 2 μs 延长到 20 μs，则仅由 buffer 周转决定的理论上限从 128 Mpps 降为 12.8 Mpps。这是一个假设模型（`吞吐上限 ≈ 并发 buffer 数 / 平均占用时间`），不是 vhost-net 实测数据。消除拷贝能否提升实际吞吐，取决于节省的 CPU 成本与延长占用、页引用、回调等成本之间的权衡。



### 为什么还要 vhost-user？

vhost-net 适合实际消费者位于 Host 内核的场景。但是如果真正处理报文的是 DPDK 用户态软件交换机，或者真正处理存储 I/O 的是 SPDK 用户态服务，将数据面塞入内核反而不一定合理。

vhost-user 允许独立的用户态进程消费 virtqueue，QEMU 通过 Unix domain socket 配置后端、传递内存描述和 eventfd。这样可以让专门的后端自行选择轮询、批处理、CPU 绑定等策略，也可以服务多个虚拟机，并将其实现与 QEMU 解耦。进程隔离有助于隔离故障，但共享 RAM 仍意味着后端具有广泛的数据访问能力，后端崩溃也不意味着设备一定能透明恢复。

vhost-net 与 DPDK 看似方向相反：一个绕过 VMM 用户态，另一个绕过传统内核网络数据面。背后的思想却相同：**让数据面尽可能靠近真正的消费者，减少不必要的执行域穿越。**

现在真正的内存问题出现了：QEMU 和 vhost-user 后端各有自己的 `mm_struct`。QEMU 的指针不能直接交给另一个进程解引用。如何让两个独立地址空间映射同一个 Guest RAM 对象？



## 二、memfd：共享语义不等于共享对象的身份

### 三种 mmap 的区别

| 映射方式 | Linux 底层机制 | 常规共享方式 |
|---|---|---|
| `MAP_PRIVATE` + `MAP_ANONYMOUS` | 匿名内存，无 backing file | fork 后写时复制，不能共享后续写入 |
| `MAP_SHARED` + `MAP_ANONYMOUS` | 内核创建的 shmem 文件对象 | 通过 fork 等方式继承已有映射 |
| `MAP_SHARED` + 普通 memfd | shmem 文件对象 | 通过 fd 将对象交给独立进程 |

两个完全独立的进程分别调用 `mmap(..., MAP_SHARED | MAP_ANONYMOUS, -1, 0)`，得到的是两个不同的内存对象；参数相同也没有用。这里的「匿名」是用户态视角，指没有提供 backing file，并不排除内核内部创建 shmem 文件。

Linux 的 `shmem_zero_setup()` 就体现了这一点。共享匿名映射通常通过 fork 继承；特权 procfs 等特殊机制不属于这里讨论的常规共享接口。

`MAP_SHARED` 规定的是同一个对象的映射如何共享修改，而不是让所有同参数的映射自动指向同一个对象。

**MAP_SHARED 解决的是怎么共享，fd 解决的是共享谁。**



### 将内存暴露为 fd

```c
fd = memfd_create("guest-ram", MFD_CLOEXEC | MFD_ALLOW_SEALING);
ftruncate(fd, ram_size);
p = mmap(NULL, ram_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
```

这里的代码只展示机制，真实实现需要逐步检查错误并回滚。`memfd_create()` 创建对象并返回 fd，`ftruncate()` 设置逻辑长度，`mmap()` 建立映射。后端通过 `SCM_RIGHTS` 收到 fd 后，再用自己的虚拟地址映射同一文件范围；两边不必使用相同的虚拟地址，也不会因为 fd 传递而复制整块 RAM。

![不同进程的 fd 与 VMA 引用同一个 shmem 对象](./assets/images/memfd-sharing.svg)

fd 数字只在本进程的 fd table 中有意义。`SCM_RIGHTS` 传递的是内核文件对象的引用，而不是简单地把数字发给另一个进程。内存内容双向可见，但并不自动解决同步和内存屏障问题。

这与 dma-buf 的跨进程共享非常相似。eventfd、KVM VM fd 也复用了相同的句柄基础设施。

Linux 的 fd 是一种标准化的内核资源句柄：可以通过 `SCM_RIGHTS` 传递，通过 `dup()` 增加引用，通过 `close()` 释放引用，并按对象类型提供 `mmap()`、`ioctl()`、`poll()` 等接口。



### memfd 与 /dev/shm 有什么区别？

直接创建 `/dev/shm/guest-ram` 再 `mmap()` 也可以共享（通常 `/dev/shm` 挂载为 tmpfs）。

普通 memfd 在内核中使用 `shmem_file_setup()`，与 tmpfs 共享底层实现；它不是简单地在 `/dev/shm` 目录中创建了一个文件，而是创建没有普通目录路径、可以独立传递的文件对象。

| | `/dev/shm` 中的命名文件 | 普通 memfd |
|---|---|---|
| 底层机制 | shmem/tmpfs | shmem |
| 普通目录路径 | 有 | 无 |
| 可传递 fd | 是 | 是 |
| 对象清理 | 通常需要 unlink，最后引用释放后销毁 | 无需 unlink，最后引用释放后销毁 |
| File Sealing | 普通 tmpfs 文件通常不支持新增 seal | 可在创建时启用 |

memfd 的名称是调试标签，而不是查找对象的唯一名称。它也不是不可换出的物理内存，普通 shmem 仍然可以使用 swap。

可以从 procfs 观察这个对象：

```sh
ls -l /proc/$VMM_PID/fd | grep memfd
grep memfd /proc/$VMM_PID/maps
```

典型输出（地址和 inode 编号仅为示意）：

```text
5 -> /memfd:guest-ram (deleted)
7f2000000000-7f2040000000 rw-s 00000000 00:01 12345 /memfd:guest-ram (deleted)
```

`(deleted)` 不表示对象已经销毁，只表示没有普通文件系统目录链接。在权限允许时也可以通过 `/proc/PID/fd/N` 打开该对象。`MFD_CLOEXEC` 防止该 fd 在成功 exec 后被无意继承，但不禁止 fork 继承，也不阻止显式传递 fd。



### close(fd) 不等于释放底层内存

```c
p = mmap(NULL, ram_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
close(fd);
/* p remains valid until unmapped. */
```

VMA 的 `vm_file` 持有独立的文件引用。`close(fd)` 后，映射仍然有效；`munmap()` 或进程退出才会释放对应 VMA 的引用。如果后端也持有映射，QEMU 退出并不自动销毁共享 RAM 对象。

还可能存在 socket 中尚未接收的 `SCM_RIGHTS` 消息、其他打开的文件对象、GUP/DMA 页面引用等。`struct file`、inode 和物理页各有生命周期，不能将它们的引用计数等同起来。文件对象释放后，某些仍被 pin 的物理页也可能继续存在。反之，即使文件仍然存在，普通 shmem 页也可能被换出。



## 三、File Sealing：内容可以变化，但结构必须稳定

我们把可读写的 memfd 交给后端，原意只是让它访问 Guest RAM。但 fd 还允许对文件执行其他操作。例如后端误将 4 GiB 文件缩短到 2 GiB：

```c
ftruncate(fd, 2UL << 30);
```

![文件截断与原有 VMA、KVM memslot 的范围不一致](./assets/images/file-sealing.svg)

原有 VMA 与 memslot 不会自动缩短，截断区域的旧映射会被撤销。用户态直接访问超出 EOF 的整页会触发 `SIGBUS`；Guest 经 KVM 访问该区域时会遭遇底层页获取失败，具体如何上报取决于 KVM 的缺页路径，不能简单断言一定向 VMM 发送 SIGBUS。

File Sealing 允许限制共享对象的操作集合。mini-vmm 在创建 memfd 时启用 `MFD_ALLOW_SEALING`，完成 `ftruncate()` 后增加三个 seal：

```c
fcntl(fd, F_ADD_SEALS,
      F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
```

| Seal | 约束 | 动机 |
|---|---|---|
| `F_SEAL_SHRINK` | 禁止缩短文件 | 保持已有 RAM 范围有效 |
| `F_SEAL_GROW` | 禁止扩大文件 | 保持文件长度与配置一致 |
| `F_SEAL_SEAL` | 禁止增加新的 seal | 冻结约束，避免后端再修改规则 |

为什么需要最后一项？如果后端能够添加 `F_SEAL_FUTURE_WRITE`，已有可写共享映射仍可写，但新的可写共享映射及 `write()` 等写操作会受限；后端重启后重新映射可能失败。`F_SEAL_WRITE` 则限制文件内容修改，且不能在仍存在可写共享映射等条件下直接设置成功。这两项都不是普通 Guest RAM 所需的约束。

seal 是 inode 的属性，不是某个 fd 的属性；所有持有者都受约束，seal 只能增加不能撤销。不指定 `MFD_ALLOW_SEALING` 时，通常初始就有 `F_SEAL_SEAL`，因而无法追加 seal（这里讨论本章使用的创建 flags）。

**内容可变，容量不可变，规则不可变。** 注意这不是完整的安全隔离：后端仍能修改 RAM 内容，某些不改变文件长度的操作（例如打洞）并不被这三个 seal 全面禁止。



## 四、THP：为什么换了 memfd 可能影响性能？

大页完全可以跨进程共享。两个进程的页表可以映射到同一个 2 MiB 物理大页；满足内核条件时，还可以使用不同的页表映射粒度。物理页的分配粒度、页表的映射粒度、内存是否共享，是不同的概念。

真正变化的是 mini-vmm 从 `MAP_PRIVATE | MAP_ANONYMOUS` 切换到了 shmem。Linux 为两类内存提供不同的 THP 策略：

```sh
cat /sys/kernel/mm/transparent_hugepage/enabled
cat /sys/kernel/mm/transparent_hugepage/shmem_enabled
```

常见配置下，匿名内存可以通过 `MADV_HUGEPAGE` 获得 THP，而 shmem 的默认策略可能是 `never`。若原来使用的是 `MAP_SHARED | MAP_ANONYMOUS`，切换到普通 memfd 本身并不会改变其所属的 shmem 策略。较新的内核还有按大页大小设置的策略，具体要看当前系统，而不能断言 memfd 永远只能使用 4 KiB 页。

在允许的内核和系统配置下，可以开启 shmem 的 THP，再给 memfd 映射设置 `MADV_HUGEPAGE`。但这仍然是尽力而为，不是大页分配保证。



### 虚拟化为什么特别在意大页？

Guest 访问内存有两层翻译：GVA 到 GPA，再由 EPT/NPT 将 GPA 翻译成 HPA。关键在于 Guest 页表本身也存放在 Guest RAM 中，读取 Guest 的每一级页表项同样需要二级地址翻译。

![Guest 页表与二级页表遍历的嵌套关系](./assets/images/nested-page-tables.svg)

假设 x86 的 Guest 页表和 EPT/NPT 都是四级，均使用 4 KiB 页，并且相关翻译缓存都未命中：每读一个 Guest 页表项，需要 4 次二级页表访问和 1 次 Guest 页表项读取。最后还需翻译数据所在的 GPA。因此，仅地址翻译的理论最坏访问次数是：

```text
4 × (4 + 1) + 4 = 24
```

如果这些 GPA 都能使用 2 MiB 二级大页映射，二级遍历少走一级：

```text
4 × (3 + 1) + 3 = 19
```

两者均不包含最后一次数据读取。实际 CPU 有 TLB 和页表遍历缓存，不能将 24 到 19 直接换算为应用性能提升比例。大页还会减少二级页表的空间开销，扩大二级翻译缓存的覆盖范围；最终组合 TLB 的有效映射粒度仍受 Guest 自身页表等条件约束。Host 获得 THP 也不等于 KVM 必然建立大页映射，地址对齐、脏页跟踪等条件都可能影响二级映射。

因此，丢失 THP 一般不会改变 Guest 的功能，但可能影响大型工作集、随机访存等负载的性能。究竟下降多少需要 benchmark。



## 五、hugetlb：从尽力优化到资源契约

THP 要分配 2 MiB 物理大页时，需要满足连续与对齐条件。Host 内存碎片化后，虽然空闲内存总量足够，仍可能无法得到大页。Linux 可以尝试内存规整，但不能保证成功。

hugetlb 的思路是提前建立专用大页池。池中的页不供普通内存分配使用，也不会被 swap 换出。

```sh
sudo sysctl vm.nr_hugepages=200
grep -E 'HugePages_|Hugepagesize' /proc/meminfo
```

若默认大页为 2 MiB，这表示尝试建立 400 MiB 的持久大页池。运行中调整池大小不一定完全成功，应该检查实际计数；还可以在 Host 启动时预先配置。Linux 也支持其他尺寸以及受策略限制的 surplus huge pages，本章以固定大小、无额外 surplus 的池为例。

使用 hugetlb 版 memfd，只需改变创建 flags：

```c
fd = memfd_create("guest-ram", MFD_CLOEXEC | MFD_ALLOW_SEALING |
                  MFD_HUGETLB);
```

后续仍然使用 `ftruncate()` 与 `mmap(MAP_SHARED)`，底层却从 shmem 变成了 hugetlbfs。mini-vmm 使用系统默认的大页大小，并检查 RAM 长度是否为文件 `st_blksize`（此后端的大页大小）的整数倍，避免将含糊的 `EINVAL` 留给使用者。



### Reservation：现在承诺，未来兑现

假设一个 256 MiB Guest 需要 128 个 2 MiB 大页，但 Host 大页池只有 100 个可用页。我们希望在启动时拒绝这个 Guest，而不是等业务已经运行才暴露资源不足。

对新建 hugetlb 共享文件映射，省略 `MAP_NORESERVE` 时，内核通常会在 `mmap()` 阶段预留所需的大页数量。容量不足时可以立即报错。但这并不要求现在就将每个物理大页分配给文件；真正触及页面时再兑现预留。

![大页池中的未承诺、预留和已分配状态](./assets/images/hugetlb-reservation.svg)

`/proc/meminfo` 中的三个计数为：

- `HugePages_Total`：大页池的总页数。
- `HugePages_Free`：尚未实际分配的页，包含已经预留的页。
- `HugePages_Rsvd`：已承诺、尚未实际分配的页。

所以在固定池的简化模型下：

```text
未承诺的空闲页 = Free - Rsvd
已分配或已承诺的页 = Total - Free + Rsvd
```

原始实验记录中，一台有 293 个大页的 Host 启动 256 MiB Guest：

| 状态 | Total | Free | Rsvd | 已分配或承诺 |
|---|---:|---:|---:|---:|
| 启动前 | 293 | 293 | 0 | 0 |
| Guest 到 shell | 293 | 257 | 92 | 128 |
| 同上，开启 prealloc | 293 | 165 | 0 | 128 |

第二行表明实际分配了 36 页，其余 92 页尚未兑现。随着 Guest 使用更多内存，Free 与 Rsvd 同步下降，可供其他虚拟机使用的未承诺容量保持不变。

如果沿用 `MAP_NORESERVE`，映射可能在池容量不足时仍然成功；等到 Guest 访问无法分配的大页时，才出现缺页失败。mini-vmm 因此不对 hugetlb 映射使用 `MAP_NORESERVE`。匿名内存的这个 flag 主要涉及 overcommit/提交额度，并不是预留物理页；严格 overcommit 模式还可能忽略它。

Reservation 保证的是特定条件下的大页容量，不是所有情况下缺页都绝对成功。NUMA 策略、cpuset、cgroup 等仍可能限制实际分配。



## 六、prealloc：将首次分配的成本移到启动阶段

`prealloc` 是 mini-vmm 的预分配选项，而不是一个新的内存后端。默认 `mmap()` 并不立刻分配所有底层页。Guest 配置了 32 GiB RAM，却可能只触及其中一小部分，按需分配能节省初始物理内存占用和启动时间。

开启 `prealloc=on` 时，VMM 主动填充可写映射：

```c
madvise(p, size, MADV_POPULATE_WRITE);
```

不支持它的旧内核返回 `EINVAL`。它比手写循环逐页写入更适合报告部分错误，例如 `ENOMEM`、`EFAULT`，但不消除 OOM killer 风险，也不能保证错误返回前完全没有分配发生。

![Lazy allocation 与 preallocation 的驻留状态对比](./assets/images/preallocation.svg)

对于 hugetlb，reservation 已经完成容量承诺，prealloc 只是将其提前兑现；对于 anon/shmem，prealloc 还会让许多潜在分配错误更早暴露。代价是启动时间、初始内存占用，以及内存超售的灵活性。

这里容易混淆的是：预填充的是 Host backing pages 和用户态页表映射，不保证 KVM 的 EPT/NPT 已全部建立。Guest 初次访问 GPA 时仍可能发生二级缺页，但通常不再需要为该页进行首次 backing page 分配。

**Reservation 是将来有没有，prealloc 是现在分不分。**



## 七、mlock：提前分配不等于永久驻留

普通匿名内存和普通 memfd 即使完成 prealloc，之后仍可能在内存压力下被换出。`mlock()` 解决的是驻留问题：

```c
mlock(p, size);
```

它作用于虚拟地址范围，与是否有 memfd 无关。普通 `malloc()` 返回的内存也能锁页。成功锁定后，覆盖的页面不会被换出；普通 `mlock()` 还会将未驻留页填充进来，因此 mini-vmm 的 `lock=on` 对普通后端实际上隐含预分配。

这可以避免 Host swap-in 造成的长尾延迟，也能减少敏感数据经 swap 落盘的风险（并非防止所有形式的落盘，例如 hibernation、core dump）。

锁页受 `RLIMIT_MEMLOCK` 限制。mini-vmm 在失败时除了打印 errno，还报告当前软限制，帮助区分额度问题与其他错误：

```text
[ERR ] mlock guest RAM (32 MiB): Cannot allocate memory
[ERR ] RLIMIT_MEMLOCK soft limit: 32764 KiB (raise it with ulimit -l, or run with CAP_IPC_LOCK)
```

hugetlb 页天生不可 swap，因此不需要 `mlock()`。本章实现拒绝 `hugetlb=on,lock=on`：在相关内核路径中，hugetlb VMA 不参与普通 mlock 锁页标记，但仍可能先受到 memlock 额度检查，额外操作既无防换出收益，又可能造成启动失败。

此外，mlock 不是 DMA page pinning。**驻留不代表物理地址固定。** 普通 mlocked 页面仍可能迁移；DMA 所需的页生命周期及地址稳定性由 pinning 和 DMA 映射等机制处理，不能用 mlock 替代。

| 机制 | 回答的问题 |
|---|---|
| Reservation | 将来有没有资源？ |
| Prealloc | 现在是否实际分配？ |
| Lock | 已分配的页能否被换出？ |



## 八、MMIO hole：共享一个对象，不代表使用同一套地址

最后回到 vhost-user 的内存表。mini-vmm 为 Guest RAM 创建一次连续的 `mmap()`，但 Guest 物理地址中间存在 MMIO hole。以 5 GiB RAM 为例，低段 `[0, 3 GiB)`、高段 `[4 GiB, 6 GiB)` 分别对应两个 memslot，3–4 GiB 用于 MMIO，并不需要在 memfd 文件中为这个 hole 留出 RAM。

![Guest GPA、VMM HVA、memfd 文件偏移和后端映射](./assets/images/memfd-layout.svg)

| | Low RAM | High RAM |
|---|---:|---:|
| Guest 起始 GPA | 0 | 4 GiB |
| 区域长度 | 3 GiB | 2 GiB |
| VMM HVA | base | base + 3 GiB |
| memfd 文件偏移 | 0 | 3 GiB |

如果 descriptor 指向 GPA 4 GiB，后端直接以 GPA 作为文件偏移，就会访问错误位置。对 mini-vmm 的单文件连续映射，文件偏移等于 HVA 相对映射起点的偏移，不等于 GPA。

vhost-user 的 `VHOST_USER_SET_MEM_TABLE` 因此为每个内存区域传递 `guest_phys_addr`、`memory_size`、`userspace_addr` 和 `mmap_offset`，并提供对应的 fd。后端可独立建立映射，维护 GPA 与本地地址的转换。

在普通无 IOMMU 的 GPA 场景，先验证访问范围落在 region 内，再计算：

```c
offset = region->mmap_offset + (gpa - region->guest_phys_addr);
```

后端若按 region 映射，则本地指针为其本地 region 起始地址加相同的区域内偏移。协商 IOMMU 等功能时还可能涉及 IOVA/IOTLB，不应把所有 descriptor 地址无条件解释为 GPA。

**fd 解决共享哪个内存对象，memory table 解决如何解释这个对象。** 后端不需要知道为什么 Guest 的 GPA 中存在 MMIO hole，只需要遵守内存表描述的映射关系。



## 九、mini-vmm 的实现与实验

### 后端与属性组合

```sh
--mem-backend anon
--mem-backend memfd
--mem-backend memfd,hugetlb=on
--mem-backend memfd,prealloc=on
--mem-backend anon,lock=on
```

| | 私有匿名内存 | 普通 memfd | hugetlb memfd |
|---|---|---|---|
| 底层机制 | anonymous | shmem | hugetlbfs |
| 通过 fd 共享 | 否 | 是 | 是 |
| 大页 | THP，尽力而为 | THP，取决于 shmem 策略 | 指定尺寸的显式大页 |
| hugetlb 专用容量预留 | 无 | 无 | 支持 |
| prealloc | 支持 | 支持 | 支持 |
| Swap | 可以 | 可以 | 不可以 |
| mlock | 有意义 | 有意义 | mini-vmm 拒绝组合 |



### 从被测代码之外取证

原始章节记录了以下测试，判据来自内核状态或独立观察，而不是相信 VMM 自己的日志：

- `mem_backend_test`：参数组合、第二个共享 mmap 双向可见；`F_GET_SEALS` 与预期一致，缩短和扩张失败；`mincore` 验证 prealloc 前后的驻留；hugetlb 容量不足时检查 fd/maps 条目回到调用前，并核对未触及映射的 `HugePages_Rsvd` 增量。
- `mem_test`：6 GiB Guest 在 GPA 4 GiB 写入，经 `pread()` 从文件偏移 3 GiB 读回；销毁后检查 fd 关闭。
- e2e `mem-backend`：Guest 在 tmpfs 写入页标记，独立 Host 进程 `tests/mem_peer.py` 通过 memfd 共享映射修改该页，再由 Guest 读回；hugetlb 版本额外核对已分配或承诺的页数增加 128；通过 `prlimit` 检查锁页额度边界。
- `tests/mutate.py mem-backend`：分别改成 `MAP_PRIVATE`、删除 seal、添加 `MAP_NORESERVE`、去掉 prealloc 或 mlock，验证测试能够捕捉回归。

一个有价值的测试教训：原始记录中 ASan 的 `mlock` interceptor 直接返回成功，导致单元测试里的 `VmLck` 不变化、超限也不失败。因此真正的锁页语义应在非 ASan 的 VMM 上通过 e2e 验证。



### 自己动手

以下命令是交互终端实验，不是独立脚本。应在专用测试 Host 上操作大页池，避免影响其他虚拟机，并记录实验前的池大小供恢复。

```sh
sudo sysctl vm.nr_hugepages=200
grep -E 'HugePages_(Total|Free|Rsvd)' /proc/meminfo

build/vmm --mode linux --mem 256M --mem-backend memfd,hugetlb=on \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

另一个 Host 终端：

```sh
VMM_PID=$(pgrep -n vmm)
grep -E 'HugePages_(Total|Free|Rsvd)' /proc/meminfo
ls -l /proc/$VMM_PID/fd | grep memfd
```

在 Guest 与 Host 分别执行（`/tmp` 需要是 Guest 中适合该测试的 tmpfs）：

```sh
# Guest
printf "MB%dZ" $((6*7*1000003)) > /tmp/mark
# Host
python3 tests/mem_peer.py "$VMM_PID" MB42000126Z PEER
# Guest
cat /tmp/mark
# Expected: PEER000126Z
```

对照实验：

1. 停止前一个 Guest，并将测试 Host 的可用大页容量控制为不足 128 页，再启动，观察 `mmap` 的资源不足错误。注意实际池计数与其他用户的 reservation。
2. 分别使用 `memfd` 和 `memfd,prealloc=on` 启动，对比同一阶段的 `grep RssShmem /proc/$VMM_PID/status`。
3. 使用默认 anon 后端，验证 `mem_peer.py` 找不到 `/memfd:guest-ram`。
4. 比较以下两条锁页额度边界测试（普通非特权用户，且硬限制允许调整）：

```sh
prlimit --memlock=33554432: -- build/vmm --mode long64 --mem 32M \
    --mem-backend anon,lock=on build/serial64.bin
prlimit --memlock=33550336: -- build/vmm --mode long64 --mem 32M \
    --mem-backend anon,lock=on build/serial64.bin
```



## 十、从这一章带走什么？

Guest 内存后端只是切入点。更值得保留的是一套可以用于其他子系统的 Review 思维：

| 元问题 | 评审关注点 |
|---|---|
| 消除拷贝是否延长原始 buffer 的占用时间？ | 周转率、反压、异步完成、reset/teardown |
| 数据面是否存在不必要的执行域穿越？ | 调度、系统调用、真正的消费者位置 |
| 释放句柄后，还有谁持有资源引用？ | fd、VMA、对象、底层页的独立生命周期 |
| 共享资源使用者是否能改变不该改变的属性？ | 不变性、权限、初始化后的操作契约 |
| 能否延迟分配而不延迟失败？ | Reservation、初始化失败与运行时失败的代价 |

不要把减少拷贝、延迟分配、内核下沉、共享资源这些手段本身当成目标。每一种优化都需要回到原始问题，审查它是否改善了整个系统的行为，而不只是局部代码的成本。



## 参考资料与源码导航

- Linux man-pages：[`memfd_create(2)`](https://man7.org/linux/man-pages/man2/memfd_create.2.html)、[`F_ADD_SEALS(2const)`](https://man7.org/linux/man-pages/man2/F_ADD_SEALS.2const.html)、[`mmap(2)`](https://man7.org/linux/man-pages/man2/mmap.2.html)、[`madvise(2)`](https://man7.org/linux/man-pages/man2/madvise.2.html)、[`mlock(2)`](https://man7.org/linux/man-pages/man2/mlock.2.html)、[`unix(7)`](https://man7.org/linux/man-pages/man7/unix.7.html)。
- Linux 文档：[HugeTLB Pages](https://docs.kernel.org/admin-guide/mm/hugetlbpage.html)、[Transparent Hugepage Support](https://docs.kernel.org/admin-guide/mm/transhuge.html)、[DMA-BUF](https://docs.kernel.org/driver-api/dma-buf.html)。
- QEMU：[Vhost-user Protocol](https://www.qemu.org/docs/master/interop/vhost-user.html)。

| mini-vmm 路径 | 重点 |
|---|---|
| `include/mem_backend.h`、`src/mem_backend.c` | 属性解析、`open_memfd`、`map_ram`、`populate`、错误回滚 |
| `include/memory.h`、`src/mem.c` | `ram_fd`、memfd 文件偏移、`mem_init` 的一次分配两段注册 |
| `tests/unit/mem_backend_test.c`、`tests/e2e/mem-backend.py`、`tests/mem_peer.py` | 测试判据与外部观察 |

| Linux 路径（函数名可能随版本变化） | 重点 |
|---|---|
| `drivers/vhost/vhost.c`、`drivers/vhost/net.c`、`kernel/vhost_task.c` | worker、uaccess、virtqueue、数据面 |
| `drivers/net/tun.c` | TAP、skb copy/zero-copy 路径 |
| `mm/memfd.c`、`mm/shmem.c` | memfd、seal、共享匿名映射 |
| `fs/hugetlbfs/inode.c`、`mm/hugetlb.c` | 大页 reservation 及兑现 |
| `mm/madvise.c` | `MADV_POPULATE_WRITE` |
| `mm/mlock.c`、`mm/internal.h` | memlock 限制、VMA 锁页条件 |
