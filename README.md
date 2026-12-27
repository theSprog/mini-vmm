# mini-vmm

<!-- README.md -->

一个用 C 写在 Linux/KVM 上的学习型 VMM。目标是亲手实现现代虚拟机涉及的各类机制，从 KVM 执行、Linux 直启、传统设备，到 PCI、全模拟设备、VirtIO、vhost、VFIO、SR-IOV、热插拔、迁移和固件，最终得到一个覆盖方方面面的完整 VMM。路线图和进度见 [`MILESTONES.md`](MILESTONES.md)。

## 当前能力

- 实模式和 64 位长模式的裸 payload 执行
- Linux 以 vmlinux（ELF）或 bzImage 直启，经 initramfs 进入 BusyBox shell
- 中断驱动的 16550A 串口控制台，CMOS RTC、i8042、ACPI PM，驱动探测零超时
- `--smp N` 多核（上限 32），CPUID 拓扑按 vCPU 改写
- 后端 fd 由一个 epoll I/O 线程负责，vCPU 线程只跑 `KVM_RUN`；串口输入经它进入 guest
- `--exit-stats FILE` 在 VM 停下后按 exit 类型、按设备报告 exit 次数，并列出 KVM 自己的计数器
- 整机复位：guest 重启（`reboot`、sysrq-b、panic 后按 `panic=-1` 重启，都经 i8042 reset 到达 VMM）时，VMM 在原进程里把 vCPU、irqchip 和设备恢复到上电状态并重新装载内核，磁盘镜像和 TAP 保持打开，gdb 连接也保留；`--no-reboot` 把重启改成退出，测试里靠重启结束 guest 的用例都带着它
- 退出方式：`poweroff -f`（ACPI S5）、`Ctrl-A x`、`--no-reboot` 下的重启
- guest RAM 可以超过 3 GiB：低段 `[0, 3 GiB)` 加 4 GiB 以上的高段，中间 1 GiB 留给 MMIO
- `--mem-backend` 选 guest RAM 的承载内存：默认 `anon`（私有匿名内存，按需分配）；`memfd` 的 fd 可以经 `/proc/PID/fd` 交给别的进程映射同一份 guest RAM，文件长度封死；`memfd,hugetlb=on` 用系统默认大小的大页，启动时就从大页池预留全部页，不够时报错；`prealloc=on` 启动时分配全部 RAM，`lock=on` 用 mlock 锁住它（受 RLIMIT_MEMLOCK 限制）
- PCI 总线：0xCF8/0xCFC 配置访问、host bridge、BAR 预分配与按 COMMAND/BAR 改写实时路由，DSDT 里的 PCI0 给出地址窗口和 `_PRT`，MP table 带同样的 INTx 路由；`--device pci-test` 挂一个演示用的测试设备
- 全模拟网卡 e1000（82540EM）：`--netdev tap,id=n0,ifname=tap0 --device e1000,netdev=n0`，Linux 自带的 e1000 驱动直接可用，支持校验和 offload 与 TSO
- 用户态网络：`--netdev user,id=n0` 代替 TAP，网线的另一端是 VMM 进程里的一个网关，不需要 root，也不用在 host 上建网卡，e1000 和 virtio-net 都能接；virtio-net 上双方省去校验和与分段，快得多，`--netdev user` 的抓包里因此有超过 MTU 的帧和没算完的校验和。guest 用 DHCP 得到地址（从 `10.0.2.15` 起）、网关 `10.0.2.2` 和 DNS `10.0.2.3`，直接启动内核时加 `--append ip=dhcp` 就行。TCP、UDP、ping 和 traceroute 能到外面的主机，连不上时 guest 的程序得到和 host 上相同的原因；域名由 `10.0.2.3` 转给 host 当时用的 DNS 服务器，`10.0.2.2` 上的服务就是 host 自己 `127.0.0.1` 上的，host 的代理在 guest 里也用这个地址。ping 外面要求 host 上当前用户的组在 `sysctl net.ipv4.ping_group_range` 的范围里，不在时启动后第一次 ping 会有一条警告。IPv6 不用设置：guest 从路由通告得到地址和默认路由，网关 `fd6d:766d:6d00::2` 上的服务是 host 自己 `::1` 上的，DNS 是 `fd6d:766d:6d00::3`；host 没有 IPv6 时 guest 立刻得到“网络不可达”，程序退回 IPv4。端口转发只有 IPv4，因为 guest 的 IPv6 地址由它自己决定，启动时不知道。从外面连进 guest 用 `hostfwd=tcp:127.0.0.1:2222-:22`，可以写多个，`udp:` 也行；HOSTADDR 省略时只对 host 自己开放，因为 guest 常常没有像样的密码，要让别的机器也能连就写 `0.0.0.0`。guest 里没有人监听时，客户端是先连上再被断开。monitor 的 `hostfwd_add`、`hostfwd_remove` 在运行中增删，`info usernet` 列出转发、每条连接的状态和窗口、UDP 流和计数。许多服务监听 `127.0.0.1` 就是把“本机的人”当作认证，guest 不可信时用 `host-loopback=off`，使它碰不到这些服务。退出时按层列出丢了多少帧、因为什么
- 网卡的收发队列交给另一个进程：`--mem-backend memfd --netdev vhost-user,id=n0,path=SOCKET[,queues=N] --device virtio-net-pci,netdev=n0`（或 `virtio-net-mmio`），对方直接读写 guest 内存，VMM 只处理控制命令。对方监听 SOCKET，要先启动，可以是 passt（`passt -f --vhost-user -s SOCKET`，guest 加 `--append ip=dhcp`）、DPDK 的 `net_vhost` 等。它退出后 guest 看到网线断开，VM 继续运行，不自动重连
- 绕过 host 的协议栈：`--netdev af-xdp,id=n0,ifname=eth0[,ifqueue=N],fds=$XSK_FDS` 直接在一个网卡队列上收发，e1000 和 virtio-net 都能接，没有 offload，只有一对队列。VMM 不需要特权，挂 XDP 程序和建 socket 由 `build/xdp-load attach eth0 COMMAND` 代办，COMMAND 里的 VMM 从环境变量 `XSK_FDS` 得到打开的文件；接口要收得下发给 guest 的帧（混杂模式）并且只留一个队列，见 `build/xdp-load --help`。这个队列上的帧全部归 guest，host 自己收不到，所以不要用在 host 正在上网的接口上。没有别的网卡时用一对 veth。接口停用时丢帧，恢复后接着用；被删除时 VM 继续运行，没有网络
- 网线接到另一个进程：`--netdev stream,id=n0,addr.type=unix,addr.path=SOCK,reconnect-ms=100` 经一条字节流交换帧，写法和 QEMU 相同，对方可以是 passt（`passt -f -s SOCK`，guest 加 `--append ip=dhcp`，全程不需要特权）、QEMU 或者另一个本 VMM；`addr.type=inet,addr.host=ADDRESS,addr.port=PORT` 走 TCP，`server=on` 改为监听。对方没有启动、中途退出时 guest 照常运行，只是没有网络，`reconnect-ms=` 决定隔多久再连。`--netdev dgram,id=n0,local.type=…,remote.type=…` 用数据报做同样的事，对方收不下时会丢帧。两种都没有 offload，只有一对队列；e1000 接在字节流上发得太快时会丢帧，virtio-net 会等
- 坏网线：任何一种 `--netdev` 都可以加上 `loss=`、`duplicate=`、`corrupt=`、`reorder=`（百分比）、`delay=`（毫秒，单程）、`rate=`（Mbit/s）和 `queue=`（瓶颈前面排得下多少帧），两个方向各自按 `seed=` 决定每一帧的命运，同一个种子每次一样。用它看协议怎样从丢包里恢复；`user` 另有 `congestion=cubic|reno` 和 `tcp-trace=FILE`，后者记下拥塞窗口的变化，`tools/tcp_plot.py` 把它（或者 `ss -ti` 的采样）画成图。只支持一对队列，不能和 `vhost=on` 一起用
- 抓包：任何一种 `--netdev` 都可以加 `pcap=FILE`，把 guest 收发的帧存成 tcpdump、Wireshark 能打开的文件，运行中也能读。和 `vhost=on` 不能一起用，那时帧不经过 VMM，直接在 TAP 上抓
- 全模拟 AHCI 磁盘控制器：`--drive id=d0,file=disk.img --device ahci,drive=d0`，后端是 raw 镜像，Linux 自带的 ahci 驱动直接可用，支持 NCQ（深度 32），能读写、能 `root=/dev/sda` 从盘启动
- MSI：PCI 设备可以带单向量 MSI capability，AHCI 用上它，guest 关掉 MSI 时回到 INTx；guest 写进去的非法消息由 VMM 报出原因
- VirtIO 1.x 设备（modern virtio-pci）：`--device virtio-rng-pci` 提供 `/dev/hwrng`；`--drive id=d0,file=disk.img --device virtio-blk-pci,drive=d0[,num-queues=N]` 提供 `/dev/vda`，和 AHCI 共用磁盘后端，每个 vCPU 一个队列，支持 FLUSH、DISCARD、WRITE_ZEROES，能 `root=/dev/vda` 启动；`--netdev tap,id=n0,ifname=tap0 --device virtio-net-pci,netdev=n0[,mac=MAC]` 是 virtio 网卡，和 e1000 共用 TAP 后端，TAP 带 virtio 网络头，校验和与 TSO 两个方向都整帧穿过，guest 可以运行中改 MAC、设接收过滤（promisc、组播表）；`--netdev tap,...,queues=N` 以多队列模式打开 TAP（预先建的接口要 `ip tuntap add ... multi_queue`），virtio-net 提供 N 对收发队列，第 k 对和 TAP 队列 k 一一对应，同一条流的收发落在同号的一对上，guest 用 `ethtool -L` 改对数时 TAP 队列跟着挂上或摘下
- VirtIO MMIO transport：virtio-blk、virtio-net、virtio-rng 各有 `-mmio` 版本（`--device virtio-blk-mmio,drive=d0`），设备代码和 PCI 版共用；`discovery=acpi`（默认）经 DSDT 描述，`discovery=cmdline` 追加 `virtio_mmio.device=` 到内核命令行，供没有 ACPI 的 guest 使用；最多 4 个，队列通知默认经 ioeventfd（`ioeventfd=off` 关掉）
- Packed virtqueue：virtio-blk、virtio-net、virtio-rng 的 PCI 和 MMIO 版都可以加 `packed=on` 提供 VIRTIO_F_RING_PACKED，guest 驱动协商后队列按 packed ring 读写，设备代码不感知 ring 格式；默认关，现有的对照都建立在 split ring 上；`vdpa=` 的设备由 vDPA 设备决定 ring 格式，不接受这个属性
- VirtIO console：`--device virtio-serial-pci`（或 `-mmio`）上挂 `virtconsole` 和 `virtserialport` 端口，后端是 `--chardev stdio,id=..` 或 `--chardev socket,id=..,path=..,server=on,wait=off`（unix socket，一次一个客户端，断开后重新 listen），写法和 QEMU 相同；`console=hvc0` 时内核和 shell 跑在 virtconsole 上，host 终端改尺寸 guest 跟着变；命名端口在 guest 里是 `/dev/vport*` 和 udev 的 `/dev/virtio-ports/<名字>`；monitor 的 `chardev-add`、`device_add` 运行时加端口，`device_del`、`chardev-remove` 删掉；每个 virtio-serial 最多 15 个端口（`max_ports=`），因为 virtio PCI 最多 32 个队列、控制队列占两个；`multiport=off` 只有端口 0，终端大小经配置空间传
- 第二个串口：`--device isa-serial,chardev=ID`，guest 里是 `ttyS1`，接任何一种 `--chardev`。对端收得慢时 guest 自己等，不丢字节
- 通知和中断绕过用户态：virtio-*-pci 的队列通知默认经 KVM_IOEVENTFD 直接唤醒设备线程，MSI-X 默认经 GSI 路由加 irqfd 由 KVM 注入，guest 改向量的地址或屏蔽位时路由跟着更新；设备属性 `ioeventfd=on|off`、`irqfd=on|off` 分别关掉一条快路，用来对照，`info pci` 显示每个设备的消息有多少经 irqfd，`info irqchip` 显示 GSI 路由表
- vhost-vdpa 后端：`--device virtio-net-pci,vdpa=/dev/vhost-vdpa-N` 和 `--device virtio-blk-pci,vdpa=/dev/vhost-vdpa-N` 把数据路径交给 vDPA 设备，feature 和配置空间取自设备，kick 经 ioeventfd、中断经 irqfd 由内核接力，VMM 只转控制路径；要求 `--mem-backend memfd`，因为 vhost-vdpa 只能把共享的文件映射交给按进程虚拟地址访问的设备。内核的 vDPA 模拟设备由 `sudo tools/setup_vdpa.sh` 创建并交给 kvm 组，重启后要重新运行
- vhost-net 后端：`--netdev tap,...,vhost=on` 把 virtio-net 的收发队列交给内核的 vhost-net，每对队列一个内核线程，控制队列仍由 VMM 处理，guest 看到的设备和默认的 `vhost=off` 相同；需要能读写 `/dev/vhost-net`，不能和 `packed=on` 一起用，因为 vhost-net 只实现 split virtqueue
- 共享目录：`--device virtio-fs-pci,vhost-user=SOCKET,tag=NAME`（或 `virtio-fs-mmio`）把 `virtiofsd --socket-path=SOCKET --shared-dir=DIR` 导出的 host 目录交给 guest，guest 用 `mount -t virtiofs NAME /mnt` 挂载；要求 `--mem-backend memfd`，virtiofsd 不需要 root，要先启动，VMM 退出后它也退出。加 `--uid-map :0:$(id -u):1: --gid-map :0:$(id -g):1:` 时 guest 的 root 对应当前用户
- 内置的共享目录：`--device virtio-fs-pci,shared-dir=DIR,tag=NAME`（或 `virtio-fs-mmio`）由 VMM 自己执行 guest 的文件请求，不需要 virtiofsd，也不要求 `--mem-backend memfd`。运行 VMM 的用户在 guest 里就是 root，host 上其他用户的文件显示为 65534；guest 的非 root 用户不能新建文件，因为普通用户运行的 VMM 没有办法让文件属于别人。guest 里由普通用户干活时加 `owner=1000`（它的 uid），文件就属于它，root 也仍能新建。符号链接在 guest 里解析，共享目录里的其他挂载点不能进入
- 9P 共享目录：`--device virtio-9p-pci,shared-dir=DIR,tag=NAME`（或 `virtio-9p-mmio`），guest 用 `mount -t 9p -o trans=virtio,version=9p2000.L,cache=mmap NAME /mnt` 挂载。属主和边界的规则与内置的 virtio-fs 相同，给没有 virtio-fs 驱动的 guest 用；9P 没有让 guest 缓存作废的办法，guest 开着或映射着的文件看不到 host 之后的改动
- SCSI 磁盘：`--device virtio-scsi-pci,id=s0[,num-queues=N]`（或 `virtio-scsi-mmio`）是一个控制器，`--drive id=d0,file=disk.img --device scsi-hd,drive=d0[,bus=s0.0][,scsi-id=N][,lun=N]` 在它的某个 target 和 LUN 上放一块磁盘，写在控制器后面，几块盘只占一个 PCI function。guest 看到 `/dev/sdX`，能 `root=/dev/sda` 启动；支持 FUA 写，不支持 UNMAP，所以 guest 里 fstrim 不能收回镜像的空间，需要时用 virtio-blk
- 持久内存：`--drive id=p0,file=pmem.img --device virtio-pmem-pci,drive=p0`（或 `virtio-pmem-mmio`）把整个文件映射成 guest 的一段物理内存，guest 看到 `/dev/pmem0`，`mount -o dax` 之后对文件映射的读写直接落在 host 的文件上。文件大小是 2 MiB 的整数倍；和 vhost、vhost-user、vDPA 设备一起用时写在它们前面
- 内存气球：`--device virtio-balloon-pci`（或 `virtio-balloon-mmio`），monitor 的 `balloon 256` 要求 guest 只留 256 MiB、其余还给 host，`balloon` 后面写回原来的大小就恢复，`info balloon` 显示进度和 guest 的内存统计。加 `free-page-reporting=on` 时 guest 空闲的大块内存不等命令就还给 host，加 `deflate-on-oom=on` 时 guest 内存耗尽可以自己拿回去。不能和 `--mem-backend hugetlb=on`、vDPA 设备一起用
- 内存热插拔：`--device virtio-mem-pci,id=m,size=4G`（或 `virtio-mem-mmio`），guest 的内核参数加 `memhp_default_state=online_movable`，monitor 的 `virtio-mem m 2048` 使 guest 比启动时多 2048 MiB 内存，写回 0 收回，`info virtio-mem` 显示进度。`requested-size=` 是启动时就插上的大小，`block-size=` 是插拔的单位（默认 2M）。命令行里要排在 vhost、vhost-user、vDPA 设备前面
- 多个 I/O 线程：`--iothread id=io0` 多开一个线程，写几次开几个，设备加 `iothreads=io0:io1` 就把队列依次分给它们，不写时留在主线程上。virtio-blk 按队列分、virtio-net 按收发队列对分，不同线程上的队列同时处理；virtio-scsi、virtio-pmem、9P 和内置的 virtio-fs 的队列共用状态，只能写一个线程。几个设备可以共用一个线程。队列由内核或别的进程处理时（`vhost=on`、`vhost-user=`、`vdpa=`）不能写
- 不经过网络的 socket：`--device virtio-vsock-pci,guest-cid=3,uds-path=/tmp/v.sock`（或 `virtio-vsock-mmio`），guest 的程序用 `AF_VSOCK`。guest 连 CID 2 的端口 P 时，VMM 去连 host 上的 unix socket `/tmp/v.sock_P`；host 的程序连 `/tmp/v.sock`，先发一行 `CONNECT P`，收到 `OK <端口>` 之后就是数据。monitor 的 `info vsock` 列出连接。把 `uds-path=` 换成 `vhost=on` 时收发队列由 host 内核的 vhost-vsock 处理，host 的程序直接用 `AF_VSOCK` 连 (guest CID, 端口)，guest 一侧不变；需要能读写 `/dev/vhost-vsock`，CID 在整台 host 上不能重复，不能和 `packed=on` 一起用
- vhost-user：`--device virtio-blk-pci,vhost-user=SOCKET[,num-queues=N]`（或 `virtio-blk-mmio`）把磁盘交给另一个进程，它映射同一块 guest 内存并自己处理队列，要求 `--mem-backend memfd`，后端要先启动；`qemu-storage-daemon` 可以直接当后端，本仓库也带一个：`build/vhost-user-blk --socket-path=SOCKET --blk-file=disk.img [--num-queues=N] [--read-only]`，它同样能给 QEMU 的 `vhost-user-blk-pci` 用。后端崩溃时 VMM 报错、设备要求复位，VM 继续运行，不自动重连
- VDUSE：`build/vduse-blk --name=disk0 --blk-file=disk.img [--num-queues=N] [--read-only]` 是一个独立的进程，把镜像做成 host 内核 vDPA 总线上的 virtio 磁盘。`vdpa dev add name disk0 mgmtdev vduse` 之后，绑定 virtio-vdpa，host 自己多出一块 `/dev/vdX`；绑定 vhost-vdpa，出现 `/dev/vhost-vdpa-N`，交给 `--device virtio-blk-pci,vdpa=`。它可以随时重启：设备留在总线上，新进程用同一个 `--name` 接管，没做完的请求接着做。要求内核有 `CONFIG_VDPA_USER`；普通用户使用前运行一次 `sudo tools/setup_privileges.sh`，之后由 `sudo minivmm-vduse attach|detach` 接到总线上
- 自己定义的 virtio 设备 virtio-kv：`--device virtio-kv-pci,id=a`（或 `virtio-kv-mmio`）是一张 host 和 guest 共用的键值表，任何一方改动之后另一方立刻得知，规范是 `include/virtio/kv_abi.h`。host 用 monitor 的 `kv a list|get|set|del|capacity` 读写，`info kv` 显示用量；guest 要装 `tools/guest/kv/` 里的驱动，`tools/guest/kv/build.sh guest-kernel build/kv` 编译它和命令行工具 `kvctl`。`capacity=`、`max-value=` 改上限，`wait=off`、`cas=off` 去掉对应的 feature
- RSS：多队列的 virtio-net 加 `rss=on`，guest 就能用 `ethtool -X` 决定哪些流进哪个接收队列，规则由挂在 TAP 上的 eBPF 程序执行，所以 `vhost=on` 时同样有效；`hash=on` 把每一帧的哈希值放进网络头交给 guest，不能和 `vhost=on` 一起用。装载程序要 CAP_BPF，普通用户的 VMM 由 `build/rss-load` 代办：有这个权限的一方运行 `build/rss-load COMMAND`，COMMAND 里的 VMM 用 `--netdev tap,…,rss-fds=$RSS_FDS` 接过装好的程序（`build/rss-load --help`；`sudo tools/setup_privileges.sh` 装一个只给 CAP_BPF 的启动器，测试也用它）。改了 `tools/bpf/` 或 `include/net/rss_{classify,config,steer}.h` 之后运行 `tools/bpf/build.sh`，它需要 clang
- IOMMU：`--device virtio-iommu-pci` 让 guest 决定全模拟的 PCI 设备（e1000、AHCI、edu）能访问哪些内存，guest 从 ACPI 的 VIOT 表找到它，没有映射的 DMA 被拒绝并报告给 guest，`info iommu` 显示每个设备在哪个域、有多少映射。`bypass=off` 使驱动接管之前的 DMA 也被拒绝。virtio 设备不经过它，因为它们没有提供 VIRTIO_F_ACCESS_PLATFORM。guest 的内核参数 `iommu.passthrough=1` 去掉翻译，`iommu.strict=1` 让撤销的映射立即失效
- 教学 PCI 设备 edu：`--device edu`，寄存器规范在 `include/devices/pci/edu_regs.h`，带一个异步完成的 DMA 引擎和 INTx/MSI 中断；配套的 guest 驱动和测试工具在 `tools/guest/edu/`，在 guest 里对着发行版的 `linux-headers` 编译加载
- MSI-X：PCI 核心提供通用的 MSI-X capability，table 和 PBA 放在设备交出的一个 BAR 里，单项屏蔽、Function Mask、pending 和补发都由核心处理；edu 有 4 个向量，guest 驱动以 `irq_mode=msix` 加载
- `--gdb PORT`：用 gdb 调试 guest 内核，软件断点、硬件断点、单步、Ctrl-C，每个 vCPU 是 gdb 里的一个线程

限制：MSI 只有单向量，每次都由 VMM 经 `KVM_SIGNAL_MSI` 注入，没有 irqfd；MSI-X 最多 64 项且独占一个 BAR；e1000 只用 INTx；磁盘 I/O 在 vCPU 线程上同步执行，NCQ 命令在设备里实际一次只有一条；PCI 只有总线 0，没有 PCIe 扩展配置空间。

## 加一个自己的设备

```sh
tools/new_device.sh my-gpu "GPU with one command queue"   # 只新建文件，不改已有的
make && build/vmm --device help                           # 列表里已经有它
make build/tests/my_gpu_test && build/tests/my_gpu_test   # 它的单元测试
```

生成的是一个能工作的最小 PCI 设备：一个寄存器 BAR、一条中断、复位和单元测试，启动时加 `--device my-gpu` 就挂到总线上，guest 里 `lspci` 能看到。之后在它上面长出自己的功能，DMA、MSI、MSI-X、在 I/O 线程上异步工作都有现成的接口，生成的代码在挂载的地方写着怎么打开它们。

## 构建与运行

```sh
make                                   # 产物 build/vmm、build/vhost-user-blk、build/vduse-blk 和测试 payload
tools/build_initramfs.sh               # 生成 build/initramfs.cpio.gz，需要静态 busybox
# guest 内核：Linux 上游钉住的 commit（见脚本里的 KERNEL_COMMIT），产物在 guest-kernel/
git -C ~/linux worktree add --detach ~/linux-guest "$(sed -n 's/^readonly KERNEL_COMMIT="\(.*\)"/\1/p' tools/build_guest_kernel.sh)"
tools/build_guest_kernel.sh --src ~/linux-guest

./build/vmm --mode linux --mem 512M --smp 4 \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

guest 内核的配置是 `x86_64_defconfig` 加 `tools/guest-kernel.config`，片段里每一项的理由写在它的注释里。源码树需要检出在脚本里 `KERNEL_COMMIT` 钉住的上游 mainline commit 上，且不能有树内构建产物；钉住的理由和升级步骤写在脚本里那两行旁边。

默认内核命令行是 `console=ttyS0 earlyprintk=serial,ttyS0,115200 reboot=k panic=-1`，每一项的作用见 `src/config.c` 的 `DEFAULT_LINUX_CMDLINE`。完整选项见 `./build/vmm -h`。

用 `timeout` 包着运行时要加 `--foreground`，否则 VMM 处于后台进程组，guest 输入会被禁用。

## 在指定内核上跑一个测试

```sh
make
tools/guest_run/guest_run.py --programs tests/mine -- ./run.sh
```

它起一个干净的 guest，把程序目录只读、结果目录可写地共享进去，跑完以命令的退出码退出；guest 内核打出报告、崩溃、卡死各有自己的退出码。被测内核可以换成别的树、叠加调试选项，测试可以停在同步点上让 host 改 guest 的内存，再和不加事件的基线对比。用法和退出码见 `--help`。

## 查 virtio 驱动：设备合法但难伺候

```sh
tools/build_guest_kernel.sh --src ~/linux-guest --out guest-kernel-debug --fragment tools/debug-kernel.config
tools/virtio_fault/virtio_fault.py blk --kernel guest-kernel-debug
```

设备在 VirtIO 规范允许的范围内把完成推迟、打乱次序、攒成一批，多发或合并中断，随时变更配置；与此同时 guest 解绑、移除、休眠、恢复这个设备，或者让驱动的某一次内存分配失败。每一格的判据是内核没有报告、数据没有错、停止注入后设备还能用。哪些设备、有哪些操作和注入、怎样只重跑一格见 `--help`。同样的注入也可以在任何一次运行里从 monitor 打开：`virtio-fault ID delay=3000,reorder=on`，`info virtio-fault` 看做了什么。

## 测试

```sh
make test                              # 默认集合
make test linux-boot                   # 只跑一个 suite
make test-list                         # 列出所有 suite
```

e2e suite 以里程碑 ID 命名，需要 `/dev/kvm`；需要 guest 内核的用例读 `VMLINUX=`（bzImage 用例另读 `BZIMAGE=`），没设时取 `guest-kernel/` 里的产物，那里也没有时 SKIP。测试的组织方式和判据见 [`tests/README.md`](tests/README.md)。

## 调试：`--gdb`

```sh
./build/vmm --mode linux --mem 512M --smp 2 --gdb 1234 \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux

gdb -iex 'add-auto-load-safe-path guest-kernel' guest-kernel/vmlinux \
    -ex 'target remote :1234' -ex 'hbreak start_kernel' -ex 'continue'
```

VMM 只在 127.0.0.1 上监听，`--gdb 0` 由内核分配端口，实际端口打在日志里。guest 从第一条指令起就停着，等 gdb 连上并 continue。gdb 停下时所有 vCPU 一起停；detach（或 gdb 退出）后 guest 继续跑。

- 内核刚启动、还没切到自己的页表时，`break` 报 `Cannot insert breakpoint`：软件断点要把 int3 写进内存，得先把内核虚拟地址翻译成 GPA，这时翻译不了。用 `hbreak`，硬件断点比较的是线性地址，不需要翻译。
- `tools/build_guest_kernel.sh` 构建的内核带 DWARF 和 `vmlinux-gdb.py`，上面的 `add-auto-load-safe-path` 让 gdb 加载它，`lx-dmesg`、`lx-ps` 等命令可用。
- 没有硬件 watchpoint：VMM 对 Z2–Z4 回空包，gdb 手册说这时 `watch` 退回软件 watchpoint，单步执行、慢得多，而且只看当前线程的改动，换句话说多 vCPU 的内核里基本不可用。数据断点要另外编码 DR7 的 R/W、LEN 位并处理 DR6 的命中归属，这个里程碑的验收只要求指令断点。
- guest 重启时 gdb 连接不断，断点表和每个 vCPU 的放行状态都保留：gdb 已经 continue 的话，复位后 guest 直接接着跑，断点照样命中。软件断点在复位时先撤掉、内核重新装载后按新内容重新写 int3，所以对 vmlinux 有效；bzImage 的内核是 guest 里的解压器运行时写到内存的，会盖掉提前写好的 int3，断在解压后内核里的位置要用 `hbreak`。
- host 内核低于 5.16 时 KVM 没有 `KVM_GUESTDBG_BLOCKIRQ`，VMM 启动时会警告，开着中断单步可能走进中断处理函数。

## 观测：`--trace-pio` 与 `--trace-mmio`

guest 每一次落到用户态的 PIO、MMIO 都可以完整录下来，设备问题不需要靠猜：

```sh
./build/vmm --mode linux --mem 512M --trace-pio /tmp/pio.txt \
    --initrd build/initramfs.cpio.gz $VMLINUX

python3 tools/trace_decode.py /tmp/pio.txt --summary                  # 按端口/设备统计
python3 tools/trace_decode.py /tmp/pio.txt --console | less           # 还原控制台文本，每行带 trace 行号区间
python3 tools/trace_decode.py /tmp/pio.txt --from 25700 --to 25800    # 看某一段
python3 tools/trace_decode.py /tmp/pio.txt --dev unhandled --syms $VMLINUX   # 谁在访问没实现的端口
```

每行格式是 `<秒>.<微秒> <设备名> <端口> R|W<宽度> <值> [rip=...]`，RIP 只对没有设备的端口采集。

`--trace-mmio FILE` 记录 MMIO（PCI 设备的 BAR、没有设备的地址），格式相同，地址列是 GPA，设备名是 BAR 的名字。寄存器偏移等于 GPA 减去 BAR 基址，基址见启动日志里 `pci ... BAR0 [mem ...]` 那一行：

```sh
python3 tools/trace_decode.py /tmp/mmio.txt --dev e1000.bar0 --summary   # e1000 每个寄存器被访问了多少次
python3 tools/trace_decode.py /tmp/mmio.txt --addr c00000c0              # BAR0 在 0xc0000000 时的 ICR
```

## 文档

| 文档 | 内容 |
|---|---|
| [`MILESTONES.md`](MILESTONES.md) | 完整路线图、依赖关系、每个里程碑的验收标准 |
| [`AGENTS.md`](AGENTS.md) | 工作契约：权威资料、推进方式、长期 invariant、完成标准 |
| [`HANDOFF.md`](HANDOFF.md) | 开发环境、guest 内核配置兼容、测试环境的坑 |
| [`blog/`](blog/) | 《从零入门虚拟化》系列，原理篇加实现篇 |
| [`tests/README.md`](tests/README.md) | 测试怎么跑、各 suite 的判据 |
