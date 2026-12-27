# workloads — 在 guest 里运行的项目

这里放在 guest 里运行、用来从用户态折腾 guest 内核的系统软件，每个项目一个子目录，各自有自己的 `MILESTONES.md`、构建方式和测试。VMM 不依赖它们：VMM 从下面改变硬件环境（设备、内存、中断、故障），这些项目从上面使用内核接口，两者只在一次实验里相遇。

整个目录共享给 guest，在 host 上编辑，在 guest 里编译和运行，两边看到的是同一份文件：

```sh
./build/vmm ... --device virtio-9p-pci,shared-dir=workloads,tag=workloads,owner=1000
mount -t 9p -o trans=virtio,version=9p2000.L,cache=mmap workloads /workloads    # guest
```

`owner=1000` 让 guest 里 uid 为 1000 的普通用户拥有这些文件。

约定：

- **里程碑写在项目自己的 `MILESTONES.md` 里，不进 mini-vmm 的路线图。** 格式和根目录那份相同；`依赖` 只写同一份清单里的 ID，对别的项目或 VMM 的要求写在 `前提` 一行。用 `python3 tools/check_milestones.py --deps-only workloads/<项目>/MILESTONES.md` 检查。
- **一个项目对应一章笔记，一个里程碑对应其中一节**，这样读者从头到尾读到的是一个完整的东西怎样长出来。
- **被测试的数据不放在这里。** 共享目录的语义和本地文件系统不同（没有 xattr，不能建设备节点，只有一个属主），overlayfs 的各层、要检查点的进程打开的文件、数据库文件都放在 guest 自己的 ext4、xfs 或 tmpfs 上，否则测到的是共享目录的行为。
- **测试要能自己判断对错。** 只等内核崩溃会漏掉大部分错误。每个项目写清它保证什么（例如容器退出后没有留下 mount、cgroup 和网卡），测试检查的就是这些保证。
- **测试以退出码报告结果**，不需要人看输出，这样才能换内核、换配置反复跑。

## 主线：mini-cloud，一个小型云平台

多台 guest 组成集群，上面跑自己写的容器平台。选它做主线是因为它广：一个平台要管进程、网络、存储、资源和迁移，几乎每个内核子系统都会用到，并且各部分会同时运行，互相影响。它由几个能独立使用的项目组成，做到哪一步都有完整的成果：

| 阶段 | 目录 | 做什么 | 主要用到的内核部分 |
|---|---|---|---|
| 1 | `mini-docker` | 单机容器运行时，自带 PID 1 | 进程和信号、namespace、cgroup v2、overlayfs、seccomp 与能力 |
| 2 | `mini-switch` | 容器和虚拟机的网络：用 netlink 建网桥和 veth，用户态交换机和路由器，再把转发搬进 tc 和 XDP，跨机走 VXLAN | netlink、网桥、netfilter、tc、XDP、AF_XDP、GRO/GSO |
| 3 | `mini-fuse` | 用户态文件系统，用来按需加载容器镜像：容器先启动，读到哪个文件再取哪个 | VFS、FUSE、页缓存与回写、passthrough |
| 4 | `mini-storage` | 容器的卷：用户态块设备，快照，多副本 | ublk、io_uring、块层、文件系统、回写 |
| 5 | `mini-cloud` | 把容器安排到各台机器上，限额、超卖、内存不足时的处置 | 内存回收、PSI、调度器、sched_ext |
| 6 | `mini-criu` | 保存和恢复正在运行的进程，用来把容器搬到另一台机器 | 地址空间、文件描述符、socket、定时器、userfaultfd |
| 7 | `mini-trace` | 每个容器的延迟和用量 | tracepoint、eBPF、perf |

平台之外还有一个独立的项目 `mini-pmd`：在用户态直接驱动网卡和 NVMe 盘，也就是 DPDK 和 SPDK 的做法。它排在 `mini-switch` 用上 AF_XDP 之后，因为 AF_XDP 是内核给的旁路，这里是完全绕开内核，前后对照才看得清各自省掉了什么；它的存储部分还要等 VMM 有 NVMe 控制器。

另一个独立的项目是 `mini-rdma`：应用程序直接读写另一台机器的内存，不经过对方的 CPU。它用内核自带的软件 RoCE，不需要特殊的网卡，两台 guest 之间就能做。它和虚拟化的机制没有关系，单独列出是因为这是数据中心网络里自成一套的部分。

`mini-fuse` 不必从零开始：FUSE 协议的服务端已经在 `src/fs/fuse_server.c`，它不知道请求从哪里来，现在由 virtio-fs 设备送进去。这里要做的是另一个来源，即打开 `/dev/fuse`、挂载、收发请求。

平台自己就给出了判据：容器搬走之后连接不断，副本之间内容一致，断电之后 `fsync` 过的数据还在，删掉全部容器之后 mount、cgroup、网卡、内存都回到开始时的样子。

它碰不到驱动、中断、PCI、电源管理和内存热插拔，这些由 VMM 从下面覆盖。两边配合时能构造出别处很少出现的组合，例如容器正在创建时拔掉内存，或者副本正在同步时磁盘出错。
