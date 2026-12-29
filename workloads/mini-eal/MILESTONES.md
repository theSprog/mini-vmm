# mini-eal 里程碑

用户态驱动的环境层（Environment Abstraction Layer）。用一块能搬运数据的教学设备把 PCI、DMA 和中断分开实验。再让多个核共享有限的缓冲，观察一块内存从分配到归还经历的每一次所有权转移。设备的描述符格式、怎样处理一次完成、什么时候睡眠由驱动或应用决定。

贯穿全部里程碑的保证：只接管明确指定的实验设备。CPU 用虚拟地址，设备用 IOVA，映射的粒度是页，借还的粒度是对象。IOMMU 能挡住越过映射的 DMA，挡不住同一页内写错对象，后者要靠所有权检查和数据校验发现。

## 从寄存器到异步完成

### eal-vfio — 把一块 PCI 设备交给进程

依赖: 无 · 参考: Linux `Documentation/driver-api/vfio.rst`、`Documentation/userspace-api/iommufd.rst`、`linux/vfio.h`、`linux/iommufd.h`、`linux/pci_regs.h`、`include/devices/pci/edu_regs.h`

前提: mini-vmm 的 edu-dev 和 viommu，guest 内有 vfio-pci 和可用的隔离组，实验设备与系统盘、管理网卡分组隔离。

- [ ] 按 PCI 地址找到设备，记录原驱动和同组成员。组里有未获准接管的设备时拒绝操作，原绑定不变
- [ ] 经 VFIO 读配置空间、查询 region，读出 edu 的 ID，向 SCRATCH 写入不同的值再读回。区分 BAR 内偏移、设备 fd 偏移和进程地址，越界或不对齐的请求在访问前失败
- [ ] 在每一步初始化后分别注入失败，监督进程收回资源并恢复原绑定，原驱动可再次使用。按 VFIO 报告的能力验证设备复位，区分不支持、执行失败和复位成功

### eal-dma — 同一块内存的两种地址

依赖: eal-vfio · 参考: `linux/vfio.h`、`include/devices/pci/edu_regs.h`、OASIS VirtIO Specification（IOMMU Device）

- [ ] 给普通页分配与进程地址不同的 IOVA。让 edu 经 DMA 读、CPU 经 BAR 读回，再反向搬运；随机起点、跨页长度和两侧保护字节都与软件副本一致
- [ ] 对同一个有效范围分别做允许访问、撤销映射、重新映射到另一页的实验。中间一次报告总线错误且数据不变，最后一次只访问新页；单独限制读写方向，核对 guest 的 IOMMU fault 地址、端点和方向
- [ ] 在 DMA 在途时请求释放，直到完成或设备已被可靠隔离才能复用内存。分别正常退出和强制结束工作进程，检查旧映射失效、原驱动能重新完成搬运；无法确认停机时拒绝交还设备并报告原因

### eal-irq — 用轮询和中断等同一条命令

依赖: eal-dma · 参考: `linux/vfio.h`、`eventfd(2)`、`include/devices/pci/edu_regs.h`

- [ ] 同一组 DMA 命令分别轮询状态和用 VFIO 的 eventfd 等 MSI-X，凭设备结果和完成计数确认进度，两种方式的结果逐条相同
- [ ] 将完成安排在开启通知之前、开启与复查之间、进入等待之后，覆盖向量屏蔽和解除屏蔽；每条命令只回收一次，最后一条也不用等下一条来唤醒
- [ ] 分开统计空转、MMIO 读、通知、唤醒和完成次数，用空闲、稀疏和连续提交解释为什么一次通知不等于一次完成

## 内存与核

### eal-memory — 页、映射和对象不是同一个单位

依赖: eal-dma · 参考: Linux `Documentation/admin-guide/mm/hugetlbpage.rst`、`linux/vfio.h`、`getrlimit(2)`；实现参考 DPDK Programmer’s Guide（Environment Abstraction Layer）

前提: guest 能为实验预留 HugeTLB 页。

- [ ] 普通页与大页承载同一批缓冲，任意有效子范围都能按实际映射拆出 IOVA 段。构造虚拟地址连续而 IOVA 中间有洞的布局，逐段 DMA 的结果与连续布局相同
- [ ] 重叠、地址加长度回绕、跨出末页的请求被拒绝；大页耗尽或锁页额度不足时已成功的部分全部回滚，原有映射仍可用
- [ ] 固定总字节数，分别记录页数、映射调用数、可用于 DMA 的连续段数和内部浪费，验证改变其中一个量是否必然改变另外几个

### eal-core — 工作线程归哪个核管

依赖: 无 · 参考: `sched_getaffinity(2)`、`pthread_setaffinity_np(3)`、Linux `Documentation/admin-guide/cputopology.rst`

- [ ] 在不连续的允许 CPU 集合上启动工作线程，逐个核对实际亲和性和执行 CPU。启动部分失败时没有线程越过就绪点，已启动线程都能退出
- [ ] 同一组独立计数器分别紧挨着和按缓存行隔开，固定工作量比较单核与多核结果。用计数总数判正确，能采集缓存争用事件时再用它解释耗时差异

### eal-ring — 预留了位置不等于已经发布

依赖: eal-core · 参考: ISO C（原子操作与内存序）；实现参考 DPDK Programmer’s Guide（Ring Library）

- [ ] 单生产者单消费者环支持批量入队和出队。用很小的环与普通 FIFO 逐步对照，覆盖空、满、部分成功、跨环尾和计数器回绕
- [ ] 用原子操作而非互斥锁扩展到多生产者、多消费者。让一个生产者在预留后停住，验证消费者读不到半成品；记录其他线程中谁还能前进，区分没有用锁和算法保证整体持续前进
- [ ] 用唯一序号核对无重复、无遗漏和每个生产者的顺序；随机让出与 ThreadSanitizer 都通过。用小规模内存模型检查验证发布与获取的配对，削弱必要的内存序时能得到反例

### eal-pool — 缓冲明明空着，为什么还借不到

依赖: eal-memory, eal-ring · 参考: DPDK Programmer’s Guide（Mempool Library）

- [ ] 从固定大小的 DMA 对象池成批借还，每核有本地缓存。跟踪对象编号、代次和持有者，重复归还、过期引用、在途归还和退出时泄漏都能定位到具体对象
- [ ] 一个核分配、另一个核归还，故意让空闲对象滞留在别核缓存里。区分全池耗尽和本核暂时借不到，回收缓存后所有对象再次可借
- [ ] 固定对象总数，改变批量大小和缓存容量，比较每个对象访问共享环的次数与各核空闲库存。停机清空缓存后，逐个核对对象集合与初始集合相同
