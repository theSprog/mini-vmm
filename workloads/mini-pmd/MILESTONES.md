# mini-pmd 里程碑

不经过内核驱动，由一个普通进程直接操作设备。DPDK 用这种办法做网络，SPDK 用它做存储，两者的底子相同：用 VFIO 把设备从内核手里拿过来，把队列和缓冲放在设备能访问的大页里，不用中断而是一直轮询，一个核只管自己的队列，核与核之间不加锁。这里从零写出这层底子，再在上面各做一个网络和一个存储的例子。

设备端在 mini-vmm 里已经写过，这里写的是它的另一边：同一块 virtio-net 或 NVMe，一边规定设备怎样读环，一边规定驱动怎样填环，两边对照着才看得出规范里每一条规则在防什么。

贯穿全部里程碑的保证：设备只能访问程序交给它的内存；每一块缓冲在任何时刻只属于一方；程序不管怎样退出，设备都停止 DMA，并能重新交还给内核驱动。

## 底子

### pmd-vfio — 把设备拿到用户态

依赖: 无 · 参考: Linux `Documentation/driver-api/vfio.rst`、`linux/vfio.h`、`linux/iommufd.h`、`Documentation/admin-guide/mm/hugetlbpage.rst`

前提: mini-vmm 的 viommu，guest 里的 IOMMU 能翻译这块设备的 DMA

- [ ] 把一块 PCI 设备绑定到 `vfio-pci`，读写它的配置空间和 BAR，能复位，退出后交还给原来的驱动
- [ ] 大页内存映射给设备，记下每一块的 IOVA；设备访问没有映射的地址时被 IOMMU 挡住，程序能看到这次错误
- [ ] 固定大小的缓冲池，每个核有自己的一份缓存，核之间成批地借还；断言检查重复归还和泄漏
- [ ] 核与核之间传消息的无锁环，单生产者和多生产者两种，在 ThreadSanitizer 下和随机调度下都正确

## 网络

### pmd-virtio-net — 轮询的 virtio-net 驱动

依赖: pmd-vfio · 参考: OASIS VirtIO Spec（PCI transport、Split Virtqueues、Network Device）；实现参考 DPDK `drivers/net/virtio/`

- [ ] 完成设备初始化和 feature 协商，关掉中断，收发两个方向都成批轮询，能和网线另一端互相 ping
- [ ] 内存序由规范推导：每个 barrier 旁边写明它隔开的是哪两次访问，去掉任何一个，测试或模型检查能发现
- [ ] 多队列各归一个核，同一条流留在同一个核上；mergeable buffer、校验和与分段的 offload 正确
- [ ] 与内核驱动、AF_XDP 在同一负载下对比每个包的 CPU 时间、系统调用和 VM exit 次数；说明空闲时轮询的代价，以及怎样在轮询和中断之间切换

### pmd-forward — 用它转发

依赖: pmd-virtio-net

前提: mini-switch 的 switch-userspace

- [ ] mini-switch 的端口可以是这个驱动，转发逻辑不用改，通过同一套测试
- [ ] 与 AF_PACKET、tc、XDP、AF_XDP 几种做法放在一起比较，差别能用各自经过的路径解释

## 存储

### pmd-nvme — 轮询的 NVMe 驱动

依赖: pmd-vfio · 参考: NVM Express Base Specification；实现参考 SPDK `lib/nvme/`

前提: mini-vmm 的 nvme

- [ ] admin 队列完成控制器初始化和 Identify，每个核建立自己的一对提交与完成队列，读、写、flush 正确
- [ ] 完成项靠 phase tag 判断，不用中断；PRP 列表覆盖跨页、不对齐和最大传输长度的请求
- [ ] 命令超时、控制器报告致命错误时能复位控制器，未完成的请求都得到明确的结果
- [ ] 与内核驱动加 io_uring、io_uring 的 polled 模式对比每次 I/O 的时延、CPU 时间和 exit 次数

### pmd-reactor — 每核一个线程的块设备服务

依赖: pmd-nvme · 参考: SPDK 文档（Event Framework、Block Device）；QEMU `docs/interop/vhost-user.rst`

- [ ] 每个核一个轮询循环，任务固定在一个核上，跨核只发消息；没有任何一把锁，用断言检查每个对象只被自己的核访问
- [ ] 一层块设备接口，下面可以是 NVMe、内存或普通文件，上面可以叠加分区和延迟注入
- [ ] 作为 vhost-user 的后端把盘交给虚拟机，mini-vmm 和 QEMU 都能用；它退出再启动后 guest 的 I/O 继续
- [ ] 与 mini-vmm 里靠事件循环的 `build/vhost-user-blk` 对比不同队列深度下的吞吐、时延和 CPU 时间，说明轮询在什么负载下才合算
