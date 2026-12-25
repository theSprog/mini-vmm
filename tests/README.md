# tests/ — 验收与回归

<!-- tests/README.md -->

```
make test                 默认集合：除 fuzz 外的全部
make test linux-boot      只跑一个 suite
make test unit fuzz       跑多个
make test all             默认集合 + fuzz；offline、e2e 各是其中一半
make test-list            列出所有 suite 和各自检查什么
./tests/run.py --manual linux-boot    只看人工验收指引
./tests/run.py -j 1 --hang-after 900  并行数、多久没有输出算卡死，其余见 --help
IRQCHIP=split make test linux-boot    所有 Linux 模式的启动改用 --kernel-irqchip split
```

退出码：`0` 全过，`1` 有 suite 失败或卡死，`2` 用法错。

- **并行**：几个 suite 同时跑，每个结束时打一行结果，完整输出在 `build/test-logs/<suite>.log`。会占满所有 CPU 的和按时间判定的 suite 放在最后逐个单独跑，它们在 `run.py` 的表里标着 `alone`：新写的用例如果判据里有时间，就给它的 suite 也标上。
- **卡死报警**：一个 suite 一直没有输出时，每两分钟提示一次；到了 `--hang-after` 就判为 `HUNG`，先把它所有进程的现场写进 `build/test-logs/<suite>.hang`（每个线程是在空转还是在等、等在内核的哪个函数，装了 gdb 时还有 C 程序的用户态栈），再停掉它们，接着跑别的 suite。判据是没有输出而不是总时长，因为总时长随机器和负载变。
- **机器锁**：同一台机器上几个 worktree 的测试共用一把锁，跑一个 suite 时共享，跑多个或含单独跑的 suite 时独占，`mutate.py` 也用它。别的会占用很多 CPU 的命令（编译内核、性能对比）用 `tests/machine_lock.py shared|exclusive 命令...` 包起来，就不会让正在跑的 guest 超时。
- **加一个 suite**：脚本放进 `e2e/` 或 `offline/`，在 `run.py` 的 `SUITES` 里加一行。

验证设计（要确认什么、为什么、判据、预算、未决问题、剩余风险）在
[`TEST_DESIGN.md`](TEST_DESIGN.md)。改测试之前先看那份，尤其是 O1 和 O2 两个未决问题。

## 目录结构

```
tests/
├── run.py          总入口，被 make test 调用；SUITES 表、并行、汇总
├── watch.py        运行一条命令并看住它：多久没有输出算卡死，留下现场，停掉它的所有进程
├── machine_lock.py 整台机器一把的测试锁，也可以在命令行上包住别的命令
├── runner_test.py  上面三个的单元测试
├── lib.sh          各 suite 共用：启动 guest、断言、入口 suite_main，被 source，不直接执行
├── guest_shell.py  启动 VMM，等 guest shell 提示符逐条送命令（e2e 用）；--pty 时 VMM 跑在它控制的伪终端上，host 命令可以改终端大小
├── net_peer.py     host 侧 TCP 对端：HTTP 提供随机数据、接收一次上传并算哈希，listen 好之后才报 ready
├── mutate.py       源码层 mutant 的运行器：在源码副本里替换一段文字，重新构建单元测试，看它红没红
├── mutants/        源码层 mutant 清单，一个里程碑一个文件，文件名就是里程碑 ID
├── gdb_session.py  gdbstub e2e 的协调者：起 VMM 和 gdb，从 host 侧探测 vCPU 线程停在哪，gdb 退出后经串口关机
├── gdb_checks.py   gdbstub e2e 里由 gdb -x 执行的检查脚本，每项打一行 GDBCHECK ok/FAIL
├── fs_share.sh     共享目录的 suite 共用：建目录、在 guest 和 host 两侧各改一轮并逐行比较、mmap、重启后重新挂载
├── edu_guest.sh    edu-dev 和 pci-msix 共用：把 edu 驱动源码写进 Arch 镜像副本、带 --device edu 启动，缺镜像、linux-headers 或 debugfs 时 SKIP
├── vmm_irqchip.sh  IRQCHIP=on|split 时代替 build/vmm 被调用：给 --mode linux 的启动补上 --kernel-irqchip，命令行里已经写了就不动
├── monitor_client.py  monitor e2e 的客户端：连 socket 发命令、按协议切出回复，@ 开头的步骤做核对（线程号对 /proc、rip 在内核代码段、exit 计数增长、连接数上限），打 CHECK ok/FAIL
├── blk_fio.py      磁盘控制器的 fio 对比（手动运行，不是测试）：同一数据盘、同一 fio 负载，前后各取一次 monitor 的 exit 统计和各线程的 CPU 时间，打印每次 I/O 的 exit、中断，以及吞吐和 host CPU 占用，用法见 --help；--dev-props 给被测设备加属性，重复几次就在一次运行里对比几组
├── vport_peer.py   virtio 串口的 host 侧对端：连上 unix socket chardev，同时发一个文件、收满指定字节数，打印结果后断开
├── vsock_peer.py   vsock 设备的 host 侧对端，走 VMM 的 unix socket 或 AF_VSOCK：发起或接受连接并双向传文件，回显核对几百个连接，让一个连接停住再看别的能不能用，占住连接等对方关闭
├── mem_peer.py     mem-backend e2e 的 host 侧共享者：经 /proc/PID/fd 映射运行中 VMM 的 guest RAM memfd，找到 guest 写的标记页并改写它
├── net_iperf.py    网卡的 iperf3 对比（手动运行，不是测试）：在 unshare -rn 里建 TAP 和 iperf3 服务端，每个负载前后各取一次 exit 统计和各线程的 CPU 时间，打印每 MiB 或每个报文的 exit、中断，以及吞吐和 host CPU 占用，--dev-props 的用法同 blk_fio.py
├── vmm_counters.py 上面两个对比脚本共用：从 monitor 和 /proc 取一次快照，算两次快照之间的差
├── guest_fs_bench.sh  文件共享设备的对比（手动运行，不是测试）：复制进共享目录、在 guest 里执行，打印每种文件操作的请求数和时间
├── TEST_DESIGN.md  验证设计与批准记录
├── offline/        不需要 /dev/kvm，可以在任何 Linux 上跑
│   ├── unit.sh         跑 Makefile 的 UNIT_BINS 列出的单元测试（make print-unit-bins），外加回归输入重放
│   ├── negctl.sh       negative control：每个 mutant 都必须让测试变红
│   ├── boot_tables.sh  把 ACPI 表交给 iasl 反汇编，DSDT 再编译回 AML 逐字节比对
│   ├── guest_shell.sh  guest_shell.py 的自测
│   ├── fake_guest.py   冒充 VMM+guest：启动期间丢弃输入，给上面那条用
│   ├── runner.sh       跑 runner_test.py
│   ├── milestones.sh   MILESTONES.md 依赖与层级表检查（含 workloads 各项目的清单），外加注入错误的对照
│   ├── kernel_bump.sh  tools/kernel_bump.py 的自测：现场造两棵小内核树，逐项核对每种输出
│   └── fuzz.sh         跑 build/fuzz/*，按墙钟时间计费
├── e2e/            需要 /dev/kvm，多数还需要 guest 内核；一个里程碑一个 suite，以里程碑 ID 命名
│   ├── kvm-basics.sh  linux-boot.sh  smp.sh  legacy-devices.sh  guest-memory.sh  event-loop.sh  exit-stats.sh  pci-bus.sh  emu-net.sh  emu-blk.sh  pci-msi.sh  gdbstub.sh  system-reset.sh  monitor.sh  split-irqchip.sh  acpi-events.sh  pvpanic.sh  edu-dev.sh  pci-msix.sh  virtio-pci.sh  virtio-blk.sh  virtio-net.sh  virtio-net-mq.sh  ioeventfd-irqfd.sh  mem-backend.sh  vhost-vdpa.sh  vhost-net.sh  vhost-vsock.sh  vhost-user-blk.sh  virtio-fs.sh  virtio-fs-server.sh  virtio-9p.sh  virtio-scsi.sh  virtio-pmem.sh  virtio-balloon.sh  virtio-mem.sh  virtio-vsock.sh  virtio-mmio.sh  virtqueue-packed.sh  virtio-console.sh  iothread-mq.sh  arch-distro.sh
├── unit/           C 单元测试源码
│   ├── harness.h           最小断言框架
│   ├── fake_mem.h          后端测试用的 guest 内存替身：用例直接给出有哪些 slot、哪些段可以访问，并扮演插拔时的通知
│   ├── mutants.h           negative control 的接口定义
│   ├── mem_test.c          内存 slot 与 GPA→HVA 边界契约、memfd 后端的文件偏移与关闭、把页还给 host（页真的没有了，部分覆盖的页和设备内存不动，和钉住内存的设备互斥）
│   ├── mem_plug_test.c     按块插拔的内存（真的 mmap 和 memfd）：没插上的块不能访问，遍历只给出插上的部分，监听者收到通知时页还在不在，有监听者拒绝时全部退回，拔出后页真的没有了
│   ├── mem_mutants.c       故意写错的 gpa_to_hva，共 9 份
│   ├── mem_backend_test.c  --mem-backend 的属性与组合、memfd 与另一个映射双向可见且长度封死、hugetlb 的大小对齐和映射时预留、池不够时分配失败且不留残余、prealloc 后全部驻留
│   ├── lock_test.c         锁的层级检查（违反时 abort）与让出
│   ├── iothread_test.c     --iothread 与 iothreads= 的解析和引用（重复、不存在、共用、没有人用），每个对象是一个自己的线程、名字取自 id，启停的次序
│   ├── virtio_threads_test.c   virtqueue 分到几个 I/O 线程上处理（ThreadSanitizer 构建，真实的事件循环、PCI 总线、transport 和 virtio 核心，设备是测试自己的）：组之间互不等待，复位、禁用、收回 DMA、NEEDS_RESET 返回时没有线程还在用 guest 内存，数据面报错和中断向量的并发读写
│   ├── io_bus_test.c       PIO/MMIO 注册、查找、分发
│   ├── io_bus_mutants.c    故意写错的 dispatch，共 8 份
│   ├── boot_tables_test.c  MP/ACPI/boot_params 字段检查，MP table 与 _PRT 的 PCI 中断路由一致，virtio-mmio 设备只在按 ACPI 发现时出现在 DSDT 里且窗口与中断描述正确
│   ├── aml_test.c          AML 编码：PkgLength 各长度的切换点、整数前缀、EisaId
│   ├── pci_bus_test.c      配置空间 conf1 访问、BAR 探测与路由、COMMAND decode、INTx 线电平、Bus Master 与 DMA、MSI capability 与 INTx 互斥、非法 MSI 的诊断；MSI-X capability 与 table/PBA 的读写属性和访问宽度、单项屏蔽与 Function Mask 下的 pending 与补发、补发用最新表项、8 字节写先低后高、MSI-X 打开后 INTx 不拉、复位；irqfd 在解除屏蔽时设路由再挂上、屏蔽和关 Enable 时摘下、改地址数据时路由跟着改、挂不上时退回 KVM_SIGNAL_MSI
│   ├── smp_test.c          vCPU 线程的停机（运行循环是桩）：停机时踢醒其余线程，不给已经被 join 的线程发信号
│   ├── gsi_route_test.c    KVM GSI 路由表（ioctl 是桩）：每次提交都带上基础段和 MSI 段的整张表、消息没变不提交、提交失败时表退回 KVM 手上的那张、MSI 段的分配与上限、KVM_IRQFD 的挂摘
│   ├── vdpa_test.c         vhost-vdpa 后端（ioctl 是桩、IOTLB 消息经管道收）：打开时的拒绝条件、IOTLB 里 iova 是 GPA、插拔内存时逐块映射和解除、提供给 guest 的 feature、队列在 DRIVER_OK 之前交给设备、call eventfd 跟着 MSI-X 屏蔽和向量在 irqfd 与中转之间切换、复位转给设备并读掉 irqfd 里的旧计数、配置空间按设备长度截断、复位后重新协商
│   ├── vhost_net_test.c    vhost-net 后端（vhost ioctl 和 TAP 是桩，动作记进同一份日志，次序就是判据）：内存表与环地址、插拔内存时换内存表和项数超过上限时的合并、没协商 MQ 时控制队列留在本进程、复位先停 vhost、减少队列对数先停接收再摘 TAP、关 offload 时排空、过滤转成 TAP 过滤器、VRING_ERR 使设备要求复位；最后一组用真的 `/dev/vhost-net` 和 net namespace 里的 TAP 收发，不可用时打印 SKIP
│   ├── vhost_vsock_test.c  vhost-vsock 后端（open、close、vhost ioctl 是桩，次序就是判据）：CID 冲突、只转给 guest 该看到的 feature、事件队列留在本进程、复位时先停再换实例、CID 被抢走之后每次复位再试、每个 ioctl 失败都使设备要求复位；最后一组用真的 `/dev/vhost-vsock` 和 AF_VSOCK socket，用例扮演驱动，不可用时打印 SKIP
│   ├── hostdir_test.c   代替 guest 访问一个 host 目录（真实的临时目录，用普通系统调用核对）：带 `/`、`..`、符号链接的名字，别的挂载点，设备节点和 FIFO，属主映射，umask 不影响权限也不波及别的线程，改名和删除后节点仍指向原来的文件，fd 用到上限时报错
│   ├── fuse_server_test.c   FUSE 服务端（用例扮演 guest 内核的客户端，操作码和结构体长度另写一份）：会话、引用计数、畸形请求、文件语义、读目录，以及随机请求碰不到目录外的哨兵、不留下 fd
│   ├── virtio_fs_test.c   内置 virtio-fs 设备：配置空间和队列数、请求的任意切分、FORGET 不写回复、放不下回复的 chain、分批、复位
│   ├── p9_server_test.c   9P2000.L 服务端（用例扮演 guest 内核的客户端，消息编号和长度另写一份）：会话、fid 的规则、走不完的 Twalk、畸形消息、文件语义、qid.version 跟着内容变、写缓存下的追加，以及随机请求碰不到目录外的哨兵
│   ├── virtio_9p_test.c   virtio 9P 设备：配置空间里的 tag、请求的任意切分、放不下回复的 chain、复位
│   ├── scsi_test.c      SCSI 磁盘和 target：每条命令的参数数据与 sense 逐字节核对，越界、只读、截短的 CDB、后端出错，落盘与读写的先后，unit attention
│   ├── virtio_scsi_test.c   virtio SCSI 控制器：chain 的任意切分、地址的几种写法、residual 与 overrun、改过的 cdb_size 和 sense_size、task management 完成前先完成在它之前的命令、复位
│   ├── virtio_pmem_test.c   virtio 持久内存：配置空间，flush 完成的先后、失败和未知的请求、chain 的切分与截短，挂载时对大小和只读的检查
│   ├── virtio_balloon_test.c  virtio 内存气球：页号的合并、不是 RAM 的页号、畸形的请求，上报和 poison_val，统计 buffer 的往返，monitor 命令在等统计时遇到超时、复位和停机
│   ├── virtio_mem_test.c   virtio 内存设备：四种请求对每一种合法和非法范围的应答，超过目标、host 内存不够、后端收不下，chain 的切分与截短，设备复位与整机复位的区别，命令行和 monitor 命令
│   ├── virtio_vsock_test.c   virtio vsock 设备（host 后端是替身，要读的内容、还能写多少、报什么错都由用例指定）：包头逐字段核对，额度用完、缩小、超出和回绕，两个方向各自关闭的次序，超时，不该来的包，没有接收 buffer 时发送队列照常前进，连接轮流发送，复位
│   ├── vsock_uds_test.c   vsock 的 unix socket 后端（真的 socket 和 epoll，手动驱动）：CONNECT 的切分与错误，后面紧跟的数据，没有人监听，写满与恢复，对端半关闭、关闭、丢下没读的数据，从别的线程关闭，不留下 fd
│   ├── vhost_user_test.c   vhost-user 的 front end（后端是 socketpair 另一头的线程，按 `vhost_user_wire.h` 里独立写下的编号和布局收发，收到的消息依次记成日志，次序就是判据）：打开时的协商与拒绝条件、内存表、环的启动次序、call eventfd 跟着中断路由切换、停环之前先等在途请求、后端断开与报错、错误和零碎的回复；virtio-fs 走同一份协议实现，核对专用队列的计数、tag 和自带的配置空间
│   ├── vhost_user_backend_test.c  vhost-user 的 back end 带一块 virtio 磁盘（用例扮演 VMM，自己往共享内存摆环）：GPA、front end 地址、文件偏移三套地址的换算与越界、启动与启用两个独立的状态、停环时报告的下标、运行中换内存表、设备出错时每个环都报错、REPLY_ACK 协商前后的回复、畸形消息
│   ├── cpuid_test.c        交给 guest 的 CPUID（KVM 封装是桩）：拓扑改写和 hypervisor 位，取不到或设不进 CPUID 时 vCPU 创建失败
│   ├── opts_test.c         --device/--netdev/--drive 参数值的 QEMU 风格解析与报错、布尔值、字节数和 id 规则
│   ├── netdev_test.c       --netdev 解析与引用规则；在自建的 user + net namespace 里经真实 TAP 收发帧、RX 流控
│   ├── ahci_test.c         AHCI 控制器：HBA/端口复位、COMRESET 与签名、PxIS 到 IS 再到 INTx 的三级中断、MSI 模式下何时发消息、命令出错停端口与恢复、寄存器位与访问宽度；IDENTIFY 数据、DMA 读写与 PRDT 的逐段检查、FLUSH 与写缓存、SET FEATURES；NCQ 的接收与 SDB 完成、出错后经日志 10h 恢复，READ/WRITE LOG EXT
│   ├── blockdev_test.c     --drive 解析与引用规则；镜像加锁、多段读写、越界与溢出、只读盘、部分传输与 EINTR
│   ├── edu_test.c          edu 教学设备模型：寄存器与访问宽度、缓冲区的任意宽度访问、INT_RAISE/INT_ACK 与 INTx 电平、MSI 只在原因位由 0 变 1 时发、DMA 异步完成与参数快照、BAD_RANGE/BUS_ERROR、64 位地址、复位丢弃执行中的命令；MSI-X 下 INT_STATUS 按字节分给 4 项、字节被确认成 0 时清 pending
│   ├── e1000_test.c        e1000 设备模型：EEPROM 位操作、PHY、中断原因、TX 校验和与 TSO、RX 过滤与描述符环
│   ├── serial8250_test.c   按 Linux 8250 探测序列回放，判定 16550A
│   ├── gdb_test.c          gdb 远程协议：组包与转义、ack 与重发、g/p/P 的寄存器布局、m/M、Z/z 与 int3 隐藏、vCont 与停止应答、target.xml；x86 断点表、DR7、KVM_SET_GUEST_DEBUG 控制字、KVM_EXIT_DEBUG 归类、寄存器换算
│   ├── event_loop_test.c   I/O 线程的派发、同批删除、停机契约
│   ├── ioapic_test.c       82093AA IOAPIC：间接寄存器窗口、RTE 读写与只读位、边沿与电平投递、remote IRR 只由 EOI 清、EOI 时仍有效就重投、屏蔽期间电平保持、RTE 改成边沿清 remote IRR、RTE 到 MSI 的换算
│   ├── pic_test.c          8259A 主从对：ICW 初始化序列、IRR/ISR/IMR、优先级与特殊屏蔽、级联、AEOI、轮转、OCW3 读 IRR/ISR 与 poll、伪中断、ELCR 让一条线变成电平触发
│   ├── pit_test.c          82C54 计数器（注入假时钟）：六种模式的 OUT 波形与边沿计数、写入后下一拍才装载、GATE、计数锁存与 read-back、BCD、模式 2/3 运行中改写在周期末生效；PIIX4 端口 0x61 的 GATE2、OUT2、刷新位翻转
│   ├── monitor_test.c      monitor 协议：回复的缩进与结束标记、拆包与 CRLF、空行、各类错误、超长行的边界与只回一次 ERR、help/info 由注册表生成、异步命令期间后续请求等待、连接断开后的孤儿请求、每连接的当前 CPU、回复积压上限
│   ├── acpi_pm_test.c      ACPI PM1 寄存器（ACPI 6.5 4.8.3）：上电值、PWRBTN_STS 只由硬件置位且写 1 清、SCI = STS & EN 只在电平变化时通知、先按后使能也拉起 SCI、未实现位读 0、GBL_EN 能写进去且不发 SCI、高低字节单独访问、PM1_CNT 的 SCI_EN 恒 1 和只写位、三种写法的 S5 请求、复位落下 SCI
│   ├── kvm_stats_test.c    KVM_GET_STATS_FD 文件解析：乱序布局、不对齐、损坏文件
│   ├── virtqueue_test.c    split virtqueue 设备侧（合成的 guest 内存扮演驱动）：chain 展开成先读后写的段、indirect table、used 条目与发布时机、idx 越过 65535 回绕、EVENT_IDX 与 flags 两套通知抑制、关通知期间到达的 buffer 由复查拿到；每类违规让队列 broken、只留一条带 queue/desc/flags/len/GPA 的诊断
│   ├── virtqueue_packed_test.c  packed virtqueue 设备侧（合成的 guest 内存扮演驱动）：AVAIL/USED 与双方 wrap counter 判断可用和已用、非 2 的幂的环上跨环尾的 chain 和多圈、buffer ID 取自 chain 最后一项、乱序完成按完成顺序写 used 并按 buffer 占的项数前进、一批里第一个最后发布、跨圈回退、indirect 表项只认 WRITE、driver event suppression 的 ENABLE/DISABLE/DESC 与 off_wrap 的圈、device event suppression 与复查；每类畸形环让队列 broken；同一批请求经 split 和 packed 交给设备的段完全相同
│   ├── virtio_mmio_test.c  virtio MMIO transport（真实的 io_bus.c 和设备层，中断线与 KVM_IOEVENTFD 是记录）：窗口与中断线按挂载顺序和发现方式分配、设备个数上限、QueueNotify 按队列号 datamatch、只接受对齐的 32 位控制寄存器访问、feature 选择字、QueueReady 写 0 在空闲队列上不算错、环地址高低半、InterruptACK 只清写入的位且留下的位重新给出边沿、配置窗口越界、共享内存区读回全 1、复位、真实熵设备
│   ├── virtio_pci_test.c   virtio 设备层、PCI transport 和熵设备（真实的 pci.c 与 io_bus.c，事件循环由用例手动驱动）：五个 capability 的布局、每队列的 MSI-X 向量与 NO_VECTOR、ISR 与 INTx 电平、通知抑制、复位撤销中断和 pending、kick 与复位的确定次序、配置访问窗口没有目标时无副作用、一批处理不完时自己续上、io_lock 的让出、ioeventfd 每队列一个 2 字节注册并跟着 BAR0 的 decode 和基址走、`packed=on` 才提供 VIRTIO_F_RING_PACKED 且协商后 Queue Size 可以不是 2 的幂、队列按 packed 布局读写
│   ├── virtio_serial_test.c  virtio console 设备（真实的 virtio.c、virtqueue.c，transport 和 chardev 是桩）：队列编号与配置空间、DEVICE_READY 到 PORT_OPEN 的握手、控制消息排队合并与端口撤掉时清除、控制 buffer 不够长时退回、guest 侧没打开时不送数据、chardev 写一半时 chain 留在环里续写、两种传终端大小的路径、复位后重新通告、热插拔
│   ├── chardev_test.c      chardev 层（真实的 unix socket，事件循环由用例 poll 驱动）：前端少收即暂停读、恢复后按序续交、对端断开在暂存交完之后才报 CLOSED 并重新 listen、写不下时等可写、遗留 socket 文件替换而普通文件拒绝；stdio 的 Ctrl-A x 在前端不收时也生效
│   └── virtio_blk_test.c   virtio 磁盘（真实的 virtio.c、virtqueue.c、blockdev.c，transport 是桩，fdatasync 和 fallocate 是替身）：feature 与配置空间布局，请求头、数据、状态字节的任意切分，非法请求的状态字节和数据清零，FLUSH 协商与否的落盘时机，只读盘，discard 和 write zeroes 的检查与执行，分批与通知，多队列
└── fuzz/           libFuzzer target
    ├── fuzz_common.h   两个加载器 target 的公共桩：guest RAM、memfd 输入
    ├── elf_loader_fuzz.c
    ├── bzimage_fuzz.c
    ├── virtqueue_fuzz.c 输入是 guest 内存镜像加驱动的改写序列，跑标准处理循环，split 和 packed 由输入头选
    ├── mkseeds.py      生成种子语料
    └── regress/        曾经崩过的输入，修好后留下来当回归
```

## suite 一览

| suite | 需要 `/dev/kvm` | 需要 guest 内核 | 判据来自哪里 |
|---|---|---|---|
| `unit` | 否 | 否 | 头文件里写明的契约 + 一份独立写出的模型 + ASan/UBSan |
| `negctl` | 否 | 否 | 反过来判：mutant 没让测试变红就是 FAIL |
| `tables` | 否 | 否 | iasl（ACPICA）反汇编，外部 oracle |
| `gshell` | 否 | 否 | 假 guest 复现“启动期间输入丢失”，先证明固定延迟会丢，再要求 `guest_shell.py` 不丢；内核日志打断一行标记时 `expect_line` 仍能认出它 |
| `milestones` | 否 | 否 | `tools/check_milestones.py` 按依赖重算的层级表；对照用例注入错误后必须变红 |
| `kbump` | 否 | 否 | 手工构造的新旧两棵小内核树，行号偏移、原文改动、函数挪文件各有一处，期望输出由构造直接推出 |
| `runner` | 否 | 否 | 故意卡死的小程序：现场里要有空转的函数名，之后不剩任何进程；慢但有输出的不算卡死 |
| `fuzz` | 否 | 否（有则用作种子） | ASan/UBSan + “必须有限时间内返回” |
| `kvm-basics` | 是 | 否 | VMM 日志 + payload 自检码 |
| `linux-boot` | 是 | 是 | guest Linux 的启动日志 |
| `smp` | 是 | 是 | guest 的 `/proc/cpuinfo`、`/sys` 拓扑；`cpuidprobe` 在每个 vCPU 上读出的原始 CPUID 拓扑叶，期望值按 SDM/APM 的字段定义从 vCPU 数算出 |
| `legacy-devices` | 是 | 是 | guest 驱动探测结论 + PIO trace 结构 + 长命令经串口的完整回显 |
| `guest-memory` | 是 | 布局用例否，guest 用例是 | VMM 的 memslot/E820 日志 + guest 的 dmesg、`/proc/zoneinfo` |
| `event-loop` | 是 | 是 | host 的 `/proc/<pid>/task/*/{comm,wchan}` + guest shell 回显 + VMM 日志 |
| `exit-stats` | 是 | payload 用例否，Linux 用例是 | 从 payload 源码逐条数出的 exit 次数 + KVM 的 `io_exits`/`exits` + 开关统计时 stdout 逐字节相同 |
| `pci-bus` | 是 | 是 | guest 的 PCI 枚举日志和 `lspci` + 经 `devmem`、sysfs 读写 BAR 的回读值 + ACPI 与 `acpi=off` 两次启动分到的 IRQ |
| `emu-net` | 是 | 是 | `--netdev` 参数和引用关系的报错早于创建 VM；在 `unshare -rn` 建的 namespace 里经 TAP 跑 Linux e1000 驱动：探测与链路、双向 ping、双向 TCP 哈希一致、两端 TCP 校验和错误为 0、20 万个 UDP 包的洪泛除 host 内核在 TAP 上丢的之外一个不少、且后端因环满暂停过（guest 用 48 项的接收环）、INTx 计数与 ICR 读次数和包数对得上、`--trace-mmio` 记录 |
| `emu-blk` | 是 | 是 | `--drive` 参数和引用关系的报错早于创建 VM；Linux ahci 驱动绑定 AHCI 控制器，端口 0 链路建立、其余 5 个端口报告无设备，中断经 INTx 送达；IDENTIFY 出的型号和容量；guest 读 host 用 `mke2fs -d` 做的镜像、整盘和文件的 sha256 与 host 一致；guest mkfs 后写的文件由 host 用 `debugfs` 取出核对、`e2fsck` 无错；卸载时 flush 到达后端；NCQ 深度 32、文件系统读写经 PxSACT 发出，`libata.force=noncq` 时走 READ/WRITE DMA；host 截短镜像造出读错误，Linux 经日志 10h 定位出错的 tag 并恢复；`root=/dev/sda` 从盘启动 |
| `pci-msi` | 是 | 是 | Linux ahci 驱动打开 MSI，`/proc/interrupts` 上走 PCI-MSI、每次完成都送达；运行中经 `msi_bus` 和重新绑定驱动回到 INTx（IO-APIC 17）再切回 MSI，读盘内容都与镜像一致；guest 把 MSI 的向量、地址、目标 ID 写坏时 VMM 报出 BDF、地址、数据和原因 |
| `gdbstub` | 是 | 是 | 没改过的 gdb 按 vmlinux 符号在 `start_kernel`、`kernel_init` 停下，单步前进一条指令的长度，读写寄存器和内核虚拟地址的内存再还原，每个 vCPU 一个线程；Ctrl-C 时 host 的 `/proc/<pid>/task/*/syscall` 显示两个 vCPU 线程都从 `ioctl` 变成停在 `futex` 上；guest 启动时自己的 int3 被交还（VMM 报交还次数不为 0、没有 kernel BUG）；detach 后 guest 跑到关机，`--no-reboot` 下 guest 自己重启时 gdb 收到退出报告；不带 `--no-reboot` 时 guest panic 重启，连接不断，软件断点在新装载的内核里命中 |
| `monitor` | 是 | 是（路径用例不需要） | `info cpus` 的线程号在 `/proc/<pid>/task/<tid>/comm` 里是对应的 `vcpuN`，空闲 vCPU 的 host 状态是 S、guest 里绑核空转时是 R；`info registers -a` 的 rip 落在 vmlinux 的 `_stext.._etext` 里且 CR0.PG、EFER.LMA 置位，反复读 300 次全部 OK；guest 打印一行前后 `info exit-stats` 的总数增长；各类错误输入、半行断开、第 5 个连接被拒之后 guest 照常回显；`quit` 退出码 0、socket 文件删除 |
| `system-reset` | 是 | 是 | guest 每次启动打印的 CPU 列表、PCI 设备、磁盘探测汇成的哈希在多次 `reboot -f` 之间相同，复位前写进盘的内容读得回来；4 个 vCPU 都在忙时 sysrq-b，新内核所有 CPU 上线；guest 改过的设备寄存器和配置空间复位后回到上电值；`--no-reboot` 下重启和 panic 都只退出一次 |
| `split-irqchip` | 是 | 是 | `--kernel-irqchip` 各种取值的报错；两种模式各启动一次：`pci=nomsi` 下 AHCI 的 INTx 走 IO-APIC 17-fasteoi、读盘不超时，split 下 `info irqchip` 的 EOI exit 数和 pin 17 投递数不少于 AHCI 中断数、exit 统计里有 IOAPIC_EOI 和用户态 PIT/PIC/IOAPIC 的访问，内核模式里一项都没有；guest 里重放 Linux 的 PIT 校准（`pitprobe`），测出的 TSC 频率与 kvmclock 报告的相差不到 1%；`noapic` 下时钟和串口走 XT-PIC，split 下经 `KVM_INTERRUPT` 注入过 ExtINT；`no-kvmclock` 下 TSC 校准走 PIT 的三种合法结局之一；`noapictimer` 把 tick 钉在 PIT 上，VMM 被 SIGSTOP 一秒后，补发开时 jiffies 与 CLOCK_MONOTONIC 相差不超过 50 ms、关时落后至少 500 ms，两种模式下 IRQ0 计数与 jiffies 一致 |
| `acpi-events` | 是 | 是（Arch 用例用 `tools/build_arch_image.sh` 的镜像，没有时 SKIP） | 两种 irqchip 下各一次：FADT 声明的固定电源按钮只有一个 `LNXPWRBN`，IRQ 9 在 guest 里是 `9-fasteoi acpi`，没有全局锁不存在的报错；monitor `system_powerdown` 两次，guest 里 `evkey` 每次收到 `KEY_POWER` 按下和松开，SCI 中断计数和 `ff_pwr_btn` 每次正好加 1，monitor 报 `presses since reset: 2, SCI raised 2 times`；`poweroff -f` 经 PM1_CNT 写 S5；`acpi=off` 时回复说明 `PWRBTN_EN is clear`、SCI 不拉起；Arch 的 systemd-logind 在监听 Power Button，按下后正常关机、`reboot: Power down`、VMM 以 S5 退出码 0 结束 |
| `pvpanic` | 是 | 是（Arch 用例用 `tools/build_arch_image.sh` 的镜像，没有时 SKIP；guest 内核不带 `CONFIG_PVPANIC_MMIO=y` 时 BusyBox 用例 SKIP 并提示重新构建） | `--device pvpanic` 时 guest 的 `pvpanic-mmio` 绑定 `QEMU0001:00`，capability 为 7；`/dev/port` 读 0x505 得 0x07，写 0xF8 被忽略，写 0xFA 只记 `CRASH_LOADED`、guest 继续；sysrq-c 后 VMM 打印 `pvpanic: guest panicked (events 0x01: PANICKED)`、退出码 3；对照组（不挂设备、guest 把 `events` 清零）同一个 panic 走复位，`--no-reboot` 下退出码 0；写 `SHUTDOWN` 退出码 0，`PANICKED|SHUTDOWN` 退出码 3；两个 pvpanic 启动前报错；Arch 的驱动模块自动加载、capability 7，`systemctl poweroff` 经 S5 退出且没有 SHUTDOWN 事件，sysrq-c 退出码 3 |
| `edu-dev` | 是 | 否（用 `tools/build_arch_image.sh` 的镜像，没有镜像或镜像里没有 `linux-headers` 时 SKIP；host 要有 `debugfs`） | guest 里用 `linux-headers` 编出 `tools/guest/edu` 的驱动和 `eductl`，vermagic 与 `uname -r` 一致；驱动映射 BAR0、申请 MSI、注册 `/dev/edu0`；MSI 和 INTx 下 `eductl selftest 20` 都打印 `rounds ok`，中断数和 DMA 完成数各等于轮数的 4 倍和 3 倍；卸载后模块、字符设备、中断、`/proc/iomem` 占用、Bus Master、MSI Enable 全部归还；加载卸载 100 次（MSI/INTx 交替）探测各 50 次、`dma:dma_alloc`/`dma:dma_free` 次数相等、dmesg 没有警告；对照组：remove 漏掉 `dma_free_coherent` 的驱动副本 10 次分配 0 次释放 |
| `pci-msix` | 是 | 否（和 `edu-dev` 一样用 `tools/build_arch_image.sh` 的镜像，缺镜像、`linux-headers` 或 `debugfs` 时 SKIP） | 驱动以 `irq_mode=msix` 加载：`/proc/interrupts` 里 4 行 PCI-MSIX，配置空间 0x50 是 MSI-X capability 且 Enable 为 1；`eductl selftest 20` 打印 `rounds ok (MSI-X)`，每个向量认领次数等于按轮数算出的值（DMA 完成在向量 0，软件中断按字节落在向量 1-3）；`eductl masktest` 的单项屏蔽、Function Mask、屏蔽期间确认三种情形，PBA 值和各向量的次数逐字匹配；换成 INTx 加载时 VMM 日志出现 `MSI-X disabled, interrupts go to INTA`；卸载后 MSI-X Enable 和 Function Mask 为 0；加载卸载 20 次每次都拿到 4 个向量、dmesg 无告警；VMM 日志里没有发不出去的消息和非法的 table 访问 |
| `virtio-pci` | 是 | 部分（Linux 用例用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；裸 payload 用例不需要） | `/dev/hwrng` 由 `virtio_rng.0` 提供，读 64 KiB 出现全部 256 种字节值，中断在涨；`/proc/interrupts` 有 config 和 input 两行 PCI-MSIX，`pci=nomsi` 时是 IO-APIC；解绑后 status 复位，重新绑定照常；`bad_driver` 的每个用例打印 ok，诊断逐条核对 queue、desc、flags、len、GPA；guest 侧 fuzz 在 ASan/UBSan 构建的 VMM（`build/vmm-asan`，由 suite 自己构建）上跑 `VIRTIO_FUZZ_TIME` 秒（默认 30）没有报告，`VIRTIO_FUZZ_SEED` 指定种子 |
| `virtio-blk` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；host 要有 `mke2fs`、`debugfs`、`e2fsck`） | `--smp 4` 有 4 个硬件队列，各有自己的 PCI-MSIX 向量，在某个 CPU 上直读时它的队列向量涨够次数；只读盘整盘直读与 host 镜像一致，guest mkfs 写入的文件由 host `debugfs` 取出核对、`e2fsck -fn` 无错；`fstrim` 之后镜像在 host 上的占用变小且没有丢掉在用的数据；`blkzero`（`tools/guest/`）清零的两段读出全 0，zero 保留分配、punch 释放；host 截短镜像后读返回 I/O error、设备继续可用；`root=/dev/vda` 启动；`reboot -f` 后重新探测、读回写过的数据；`pci=nomsi` 时走 INTx |
| `virtio-net` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；需要非特权 user namespace，host 要有 `ip`、`tc`） | 每次启动都在 `unshare -rn` 里建 TAP 和对端 `tests/net_peer.py`。驱动协商到设备提供的全部 feature，MAC 来自 `mac=`；双向 ping；TCP 两个方向哈希一致，netdev 的 rx、tx GSO 帧数都大于 0，两端 TCP 校验和错误为 0；发往别人 MAC 的帧被设备丢掉、`promisc on` 之后全部收到；运行中改 MAC 后按新 MAC 的 ping 有应答；guest 网卡 down 时洪泛让后端因环满暂停，up 之后除 host 内核丢的包外一个不少；`ethfeat`（`tools/guest/`）关掉 rx-gro-hw 后整次启动 rx GSO 帧数为 0；`--kernel-irqchip split` 下 `reboot -f` 之后 MAC 恢复、收发照常 |
| `virtio-net-mq` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；需要非特权 user namespace，host 要有 `ip`） | 每次启动都在 `unshare -rn` 里建多队列 TAP 和对端 `tests/net_peer.py`。`queues=` 越界和 e1000 挂多队列 netdev 启动前报错；`queues=1` 时驱动协商到的 feature 和单队列网卡相同、`ethchan`（`tools/guest/`）看到一个通道；`queues=4 --smp 4` 时协商到 MQ、用满 4 对、4 个接收队列各有 MSI-X 向量，`ip -d link` 看到 TAP 挂着 4 个队列；`taskset` 绑在 CPU k 的下载哈希一致、接收队列 k 的中断增量超过其余队列之和；host 从 64 个源端口发来的包让每个接收队列都有中断；`ethchan eth0 1` 后 TAP 只挂一个队列、下载期间其余接收队列中断增量为 0，改回 4 后 TAP 重新挂满；从 virtio-pci 解绑后 TAP 只挂一个队列，重新绑定后回到 4 个；关闭时每个 TAP 队列都有收发 |
| `ioeventfd-irqfd` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP） | `ioeventfd=`、`irqfd=` 只认 on 和 off。两种 irqchip 模式下各启动两次，一次两条快路都开、一次都关，guest 都是 `--smp 2`、一块 virtio-blk 加一个 virtio-rng：virtio-blk 写 1 MiB 再直读回来内容一致，再直读 500 次；virtio-rng 的 input 向量改到 CPU1 后读 200 次。快路打开时 VMM 报两个设备的通知走 ioeventfd、MSI-X 走 irqfd，exit-stats 里 virtio-blk 的 bar0 写 exit 少于 guest 数到的完成中断的十分之一，`info pci` 里每个设备发出的消息全部经 irqfd，`info irqchip` 有 4 条 MSI 路由，改目标 CPU 后路由表多提交了至少一次，rng 中断几乎全部落在 CPU1；快路关掉时 bar0 写 exit 不少于完成中断，消息全部走 KVM_SIGNAL_MSI，没有 MSI 路由，改目标 CPU 不提交路由表，中断照样落到 CPU1 |
| `mem-backend` | 是 | 部分（裸 payload 用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；hugetlb 的 Linux 用例要求大页池有足够空闲页，不够时 SKIP 并给出 `sysctl vm.nr_hugepages` 的值） | lock：`prlimit` 把 RLIMIT_MEMLOCK 软限制设成正好等于 RAM 时 anon 和 memfd 都能启动，少一页时启动失败并报出限制值；hugetlb：`--mem` 不是大页整数倍、要的大页比池里可用的多一页时启动报错；memfd：guest 往 tmpfs 写一页标记，`tests/mem_peer.py` 经 `/proc/PID/fd` 映射 guest RAM 找到唯一一页并改写，guest 读回改写后的内容，不预分配时 VMM 的 RssShmem 小于 guest RAM，`prealloc=on` 时不小于；hugetlb memfd：`Total - Free + Rsvd` 的增量正好是 guest RAM 的大页数，共享同样成立 |
| `vhost-vdpa` | 是 | 部分（命令行用例不需要 guest 内核和 vDPA 设备；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；vDPA 模拟设备不在或当前用户打不开时 SKIP 并给出 `sudo tools/setup_vdpa.sh`，host 内核要有 `CONFIG_VHOST_VDPA`、`CONFIG_VDPA_SIM_NET`、`CONFIG_VDPA_SIM_BLOCK`） | `vdpa=` 和本地后端属性互斥，guest RAM 不是 memfd、设备节点打不开、设备类型和前端不符时启动报错；vdpa_sim 磁盘：容量与 `vdpa dev config show` 一致，写随机数据后 direct I/O 读回一致，`reboot -f` 之后重新协商、读回同一份数据；`irqfd=on` 时 VMM 自己发的 MSI-X 消息为 0、bar0 写 exit 远少于完成中断，`irqfd=off` 时消息数等于两次启动的完成中断之和；vdpa_sim 网卡：MAC 来自设备，`ethloop`（`tools/guest/`）发出的帧全部原样收回，重启后再来一遍，VMM 自己发的 MSI-X 消息为 0 |
| `vhost-net` | 是 | 部分（用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；需要非特权 user namespace 和当前用户能读写的 `/dev/vhost-net`（host 内核 `CONFIG_VHOST_NET`），host 要有 `ip`） | `packed=on` 或 e1000 配 `vhost=on` 的 netdev 启动时报错；同一组步骤分别用 `vhost=off` 和 `vhost=on` 跑：guest 协商到的 feature 相同、上传下载的哈希一致，`vhost=on` 时 vhost 线程数等于队列对数、下载期间 I/O 线程醒来的次数不到 `vhost=off` 的十分之一、VMM 自己发出的 MSI-X 消息是 0；`ethtool -L` 减到一对之后多条流只进接收队列 0，发往别人 MAC 的帧到不了 guest、promisc 和改 MAC 生效，关掉 rx-gro-hw 后数据完整；解绑重绑、host 不停发包时 `reboot -f` 之后照常收发；`irqfd=off,ioeventfd=off` 和 `virtio-net-mmio` 各跑一遍 |
| `vhost-vsock` | 是 | 部分（用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；除命令行用例外需要当前用户能读写的 `/dev/vhost-vsock`（host 内核 `CONFIG_VHOST_VSOCK`）） | `vhost=on` 配 `uds-path=` 或 `packed=on` 启动时报错；同一组步骤分别用 `vhost=off` 和 `vhost=on` 跑：guest 的命令相同，双向各传 4 MiB 哈希一致，协商到的 feature 只差 SEQPACKET 一位，传大文件期间 I/O 线程醒来的次数不到 `vhost=off` 的十分之一、VMM 自己发出的 MSI-X 消息是 0；一个连接停住时别的照样能用，300 条 SOCK_SEQPACKET 记录的边界不变，同一个 CID 的第二台 guest 报错，500 个连接，两边各 50 个连接时杀掉 guest 的进程、各 20 个时 `reboot -f`，host 的程序都看到关闭，VMM 的 fd 数不变，之后的连接正常；`virtio-vsock-mmio` 和 `irqfd=off,ioeventfd=off` 各跑一遍传输 |
| `vhost-user-blk` | 是 | 部分（用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；host 没有 `qemu-storage-daemon`、`qemu-system-x86_64` 时对应的对照用例 SKIP） | 没有 memfd、没有后端、队列数超过后端、`drive=` 或 `packed=on` 同时给出时启动报错；`build/vhost-user-blk` 和 `qemu-storage-daemon` 作后端，各在 PCI 和 MMIO 上：guest 写的随机数据与 host 上的镜像、guest 重启前后读回的一致，VMM 自己发出的 MSI-X 消息是 0（`irqfd=off` 时等于完成数）、bar0 写 exit 远少于完成数；限速的后端上带着在途请求 `reboot -f`，VMM 等它们做完，重启后数据正确；QEMU 的 `vhost-user-blk-pci` 用 `build/vhost-user-blk` 作后端，同样的读写和重启；`--read-only` 时 guest 写不进镜像；后端被 `kill -9` 时 VMM 报出 socket 和 pid，另一块盘照常读写，重启后这块盘不出现 |
| `virtio-fs` | 是 | 部分（用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；没有 `virtiofsd`（`VIRTIOFSD=` 可指定）或 `busybox` 时 SKIP；chown 用例要 `newuidmap` 和当前用户在 `/etc/subuid`、`/etc/subgid` 里的一段，没有时 SKIP） | 缺 `tag=` 或后端、tag 超过 36 字节、`packed=on`、没有后端时启动报错；PCI 和 MMIO 上各一遍：同一条命令在 guest 的挂载点和 host 的目录里列出的类型、权限、大小、硬链接数、链接目标和内容摘要逐行相同，guest 改动之后、host 改动之后、带着在途的写 `reboot -f` 重新挂载之后都比较；出错的操作报出 host 文件系统的错误，非 root 用户读不了 0600 的文件；两个方向经 mmap 都看到对方写的内容；hiprio 队列有中断，VMM 自己发出的 MSI-X 消息是 0；chown 和别的用户新建的文件在 host 上是映射后的属主；virtiofsd 被 `kill -9` 时 VMM 报出 socket 和 pid，磁盘照常读写，重启后这个文件系统不出现 |
| `virtio-fs-server` | 是 | 部分（用 `tools/build_guest_kernel.sh` 的内核，缺内核、initramfs 或 `busybox` 时 SKIP；边界用例以 root 运行时 SKIP） | 同时给出两种后端、共享的不是目录时启动报错；与 `virtio-fs` 相同的一组文件操作在 PCI 和 MMIO 上各一遍，不经 virtiofsd 也两侧一致；hiprio 和每个 vCPU 的请求队列都有中断；4 个进程同时写、改名、读回，校验和全对；挂载前、卸载后、开着文件 `reboot -f` 之后，VMM 打开的 fd 数相同；第二个共享目录是 host 的 `/etc`：属主显示为 65534，读不了 0600 的文件、不能新建；指向目录外的符号链接在 guest 里找不到目标，chown 和非 root 用户新建文件报 EPERM，不能建设备节点，共享目录里的 FIFO 在 guest 内可用；`owner=1000` 时 guest 的 1000 号用户能新建、改写、改名，uid 7 不能，root 新建的文件也属于 1000 |
| `virtio-9p` | 是 | 部分（与 `virtio-fs-server` 相同） | 缺 tag、tag 超过 255 字节、共享的不是目录时启动报错；与 `virtio-fs` 相同的一组文件操作在 PCI（`cache=mmap`）和 MMIO（`cache=none`，tag 占满 255 字节）上各一遍，两侧一致，`cache=mmap` 时 guest 通过共享映射写的内容 host 能看到；sysfs 的 `mount_tag` 是给出的名字；两个设备各自导出一个目录，卸载其中一个不影响另一个；并发、资源和边界用例与 `virtio-fs-server` 共用一份，`owner=` 也是 |
| `virtio-scsi` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP） | 属性越界、没有或不明确的控制器、LUN 重复、镜像不满一块时启动报错；一个控制器带四块盘，guest 扫描出的地址与命令行一致，每个地址上的内容、只读属性、序列号都对应各自的镜像，写入只落到它的镜像；PCI 与 MMIO 各一个控制器，文件由 host 取出核对，日志提交用 FUA 写；后端读出错时 guest 看到 Medium Error 并继续可用；LOGICAL UNIT RESET 到达设备，下一条命令得到 unit attention；从 `/dev/sda` 启动并整机复位 |
| `virtio-pmem` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；推迟和弄坏 fdatasync 的用例要 strace） | 只读盘、大小不对、排在 vhost-user 设备后面时启动报错；`-o dax` 挂载 host 建的 ext4，文件内容一致、不占 guest 页缓存，对映射的一次 store 之后 host 的镜像里已经是新内容，host 改镜像 guest 的映射立刻看到，同一个镜像接 virtio-blk 时要 fsync 才出现；host 的 `fdatasync` 推迟 0.5 秒时 guest 的 fsync 至少慢 0.5 秒，失败时 fsync 报错；磁盘以 O_DIRECT 读进和写出 DAX 映射，本进程和 vhost-user 后端各一次；从 `/dev/pmem0` 启动，没有 fsync 过的 store 经过 `reboot -f` 还在；第二个设备在 MMIO 上 |
| `virtio-balloon` | 是 | 部分（第二个气球和拼错的属性以外需要 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP） | 512 MiB 的 guest 写满过 300 MiB 之后，`balloon 128` 使 guest 的 MemTotal 恰好少 384 MiB、VMM 进程的 RSS 降到目标附近（memfd 时文件占用的块也减少），`balloon 512` 之后 guest 能再写满 300 MiB，一直留着的文件哈希不变；一边读磁盘一边反复充气放气，读到的内容一直正确；整机复位后新的驱动重新充气；`info balloon` 的数字和 guest 的 `/proc/meminfo` 一致并随 guest 的分配变化，没有驱动时立刻回答；空闲页上报打开时 guest 删文件后 RSS 自己下降，关着时不变；guest 内存耗尽时，默认杀进程，`deflate-on-oom=on` 时进程活下来；`virtio-balloon-pci` 用匿名内存，`-mmio` 用 memfd |
| `virtio-mem` | 是 | 部分（命令行约束以外需要 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；vDPA 用例需要 `tools/setup_vdpa.sh` 建的磁盘，vhost 用例需要能读写 `/dev/vhost-vsock`，没有时各自 SKIP） | 256 MiB 的 guest，目标 128 → 512 MiB 时 MemTotal 恰好多 384 MiB 并且写得满，→ 0 时恰好少 512 MiB、VMM 进程的 RSS 下降（memfd 时那段内存的文件一块不剩），一直留着的文件被迁走后哈希不变，→ 256 再插回来，整机复位后新的驱动重新插上；guest 用着的内存放不进启动时的 256 MiB 时只拔出一部分，没有进程被杀，删掉文件再要求一次就全部拔出；VMM 自己处理的磁盘、vhost-user 磁盘、vDPA 磁盘、vhost-vsock 在插上、拔出、再插上之后各传一遍新的随机数据，内容都完整；`virtio-mem-pci` 用匿名内存，`-mmio` 用 memfd 并带第二个设备 |
| `virtio-vsock` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP） | CID 是保留的、缺属性、路径太长、路径是普通文件时启动报错；guest 和 host 各发起一次连接，双向同时传 4 MiB，哈希一致；没有人监听的端口和别的 CID 连接被拒绝；一个连接只发不收直到停住，别的连接照样能用，停住的数据最后完整；开关 500 个连接、两边各 50 个连接时杀掉 guest 的进程、开到 256 个的上限、连着时重启，每次之后 `info vsock` 的连接数为 0、VMM 的 fd 数和开始时相同；VMM 退出后 socket 文件不在；MMIO 加 `packed=on` 再跑一遍传输和流控 |
| `virtio-mmio` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；vDPA 用例在 vDPA 模拟设备不在或当前用户打不开时 SKIP 并给出 `sudo tools/setup_vdpa.sh`） | `discovery=` 只认 acpi 和 cmdline，`irqfd=` 不属于 MMIO 设备，第 5 个 virtio-mmio 设备启动前报错；两种 irqchip 模式下 ACPI 和命令行发现的 virtio-blk-mmio、virtio-rng-mmio 与 virtio-blk-pci 并存，guest 在 `/proc/interrupts` 里看到 ACPI 设备是 GSI 20 起的电平中断、命令行设备是 ISA IRQ 上的边沿中断，磁盘按各自的总线路径（ACPI 设备、`virtio-mmio.N` 平台设备、PCI）出现，三块盘写随机数据后 direct I/O 读回一致，熵设备出数；`ioeventfd=on` 时 MMIO 写 exit 扣掉中断里的 ACK 之后远少于完成中断，`off` 时不少于；`reboot -f` 之后两种发现方式都重新探测、读回复位前写的数据；virtio-net-mmio 两种发现方式各自与 TAP 互相 ping 通、两个方向传随机数据一致；`vdpa=` 的磁盘挂在 MMIO 上读写一致 |
| `virtqueue-packed` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；网卡用例需要非特权 user namespace） | `packed=` 是布尔属性，`vdpa=` 的设备带 `packed=on` 在打开 vDPA 设备之前报错；两种 irqchip 模式下 PCI 与 MMIO 上 `packed=on` 的磁盘和熵设备协商到 VIRTIO_F_RING_PACKED、`packed=off` 的盘没有，三块盘写随机数据后 direct I/O 读回一致、host 上的镜像与 guest 写的相同，几千个单页请求让环绕过很多圈，`reboot -f` 之后重新协商、读回复位前写的数据；PCI 与 MMIO 上 `packed=on` 的网卡与 TAP 互相 ping 通、两个方向传随机数据一致 |
| `virtio-console` | 是 | 部分（命令行用例不需要 guest 内核；其余用 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；Arch 用例用 `tools/build_arch_image.sh` 的镜像，没有时 SKIP） | 命令行：socket chardev 必须显式 `server=on,wait=off`，stdio 只有一个，端口 0 留给 virtconsole，`max_ports` 不超过 15，`multiport=off` 只有端口 0，端口名唯一且不含 `/`，一个 chardev 只接一个前端，设备 id 唯一。guest：`console=hvc0` 时 `/proc/consoles` 只有 hvc0，shell 在上面交互；`guest_shell.py --pty` 改终端尺寸后 guest `stty size` 变成新值，`multiport=on` 和 `off` 都是；PCI 和 MMIO 上命名端口经 unix socket 两个方向各传 4 MiB 随机数据哈希一致，host 断开后 guest 的 `cat` 读到 EOF，重连后再收到数据；monitor 加的端口在 guest 出现、名字正确、能收数据，`reboot -f` 后仍在，`device_del` 后消失、端口号可复用，热插拔不支持的类型、端口号冲突、占用中的 chardev、解析失败的 chardev-add 都回 ERR 带原因；Arch：getty 在 hvc0 上登录，udev 建 `/dev/virtio-ports/<名字>`，热插拔时链接出现和消失 |
| `iothread-mq` | 是 | 部分（命令行约束以外需要 `tools/build_guest_kernel.sh` 的内核，缺内核或 initramfs 时 SKIP；网卡用例需要非特权 user namespace） | 4 个队列、两个线程的 virtio-blk，从用队列 N 的 CPU 写 4 MiB，`/proc/PID/task/*/io` 里只有第 N 个对应的线程写了 4 MiB，主循环一个字节没写；4 个 CPU 同时写两块盘，读回和 host 上的镜像都与 guest 的摘要一致；写盘时 `reboot -f`、插拔内存之后照常读写；共享目录、SCSI 各在自己的线程上写，持久内存的 flush 由自己的线程处理，四个都忙时复位两次；绑在 CPU k 的下载由第 k 对队列的线程从 TAP 读出，下载不断时改 32 次队列对数，内容都正确；不存在、重复的线程名和不能分线程的设备在启动时报错 |
| `arch-distro` | 是 | 否，用 `tools/build_arch_image.sh` 生成的 Arch 镜像 | 官方 linux 包的内核和 initramfs 直启，systemd 自己报告 `running`、`systemctl --failed` 为空，dmesg 没有超时、err/warn 只有已查明与 VMM 无关的几条；e1000 经 DHCP 上网，pacman 从本地仓库装包并校验签名；`systemctl reboot` 后 boot_id 变了、再次 `running`、systemd-fsck 报 clean；`systemctl poweroff` 经 ACPI S5 退出，host 上 `e2fsck -fn` 无错；两次关机各在 30 秒内完成 |

`linux-boot` / `smp` / `legacy-devices` / `guest-memory` / `event-loop` / `exit-stats` / `pci-bus` / `emu-net` / `emu-blk` / `pci-msi` / `gdbstub` / `system-reset` / `monitor` / `split-irqchip` / `acpi-events` / `pvpanic` 需要 guest 内核。没设 `VMLINUX=`、`BZIMAGE=` 时用 `tools/build_guest_kernel.sh` 构建在 `guest-kernel/` 里的 vmlinux 和 bzImage，那里也没有时相关用例 SKIP。Linux 模式必须带 `--initrd`，各 suite 经 `lib.sh` 的 `initrd_ready` 使用 `build/initramfs.cpio.gz`：它不存在，或者比 `tools/build_initramfs.sh`、`tools/guest/*.c` 里任何一个旧时，先调 `tools/build_initramfs.sh` 重新生成；打包失败（例如没有静态 busybox）时相关用例 SKIP。

`arch-distro` 不用 `guest-kernel/` 的内核，而是 `tools/build_arch_image.sh` 生成在 `arch-image/` 里的整套发行版（要联网、几分钟、不需要 root，`ARCH_IMAGE=` 可指向别处），没有时 SKIP；它还需要非特权 user namespace 和 dnsmasq。网络在 `unshare -rn` 里离线完成，结果不随外网和上游版本变化。设 `ARCH_DISTRO_BASELINE=1` 时额外跑 fio 和 iperf3 的固定负载基线（需要 host 装 iperf3），打印每次 I/O、每帧的 exit 数；没设时不跑也不计 SKIP，因为它多三次启动，而且给出的是供对照的数字，不是通过与否的判据。设 `ARCH_DISTRO_ONLINE=1` 时再跑真实外网的 `pacman -Syu`（需要 host 装 passt 包里的 pasta）：脚本在 pasta 建的 namespace 里把 pasta 的 tap 接口 `pst0` 和 VMM 的 `tap0` 挂进同一个 bridge，guest 的 DHCP 由 pasta 应答，拿到和 host 相同的地址，pacman 用镜像自带的 mirrorlist；结果取决于外网和软件源，所以不进默认用例，没设时不跑也不计 SKIP。

`IRQCHIP=on|split` 让所有 suite 的 Linux 模式启动都带上对应的 `--kernel-irqchip`，用来确认两种中断控制器模式下现有设备的中断都对（split-irqchip 里程碑的第一条验收）；不设时 VMM 用默认的内核态 irqchip，取其他值时每个 suite 在 source `lib.sh` 时以退出码 2 退出。`split-irqchip` suite 自己显式指定模式，不受它影响。`tools/guest/` 下的程序（例如 `devmem`、`pitprobe`、`evkey`、`cpuidprobe`）编进 initramfs，改了之后下一个 suite 会按 mtime 发现 initramfs 过期并重新打包。

`gdbstub` 还要求 PATH 里有 gdb，没有时 gdb 用例 SKIP。检查只用到 vmlinux 的符号表，不需要 DWARF。读 vCPU 线程的 `/proc/<pid>/task/*/syscall` 由 `gdb_session.py` 做而不是放进 gdb 脚本：Yama `ptrace_scope=1` 时只有 VMM 的祖先进程能读它，gdb 是 VMM 的兄弟进程。

要在 guest shell 里执行命令的用例都通过 `tests/guest_shell.py`：每条命令等提示符出现后才发送，结束命令发出后等 VMM 自己退出。不能按固定延迟发送，因为 guest 串口驱动打开 tty 时会清空 RX 缓冲区，shell 起来之前送进去的字节全部丢失，而启动耗时随内核配置、vCPU 数和 host 负载变化。提示符格式和单条命令长度的约束见脚本头注释。需要在 guest 跑起来时观察 VMM 进程本身（线程、fd）的用例用 `--host`，它在提示符处于 host 上执行一条命令，`VMM_PID` 是 VMM 的 pid；由 host 让 VMM 退出的用例（monitor 的 `quit`）用 `--stop-host` 代替 `--stop`。结束按键必须落在没有提示符的时刻时（例如 guest 复位过程中按 Ctrl-A x），`--stop-after TEXT` 让 `--stop` 等输出里出现 TEXT 就发出，复位期间没有 shell，等提示符就错过了这个窗口。 完整发行版的串口上是 getty 而不是 shell：`--login USER` 在每次出现 `login:` 时以 USER 登录，再把提示符换成脚本认得的格式、关掉 systemd 给交互 shell 加的 OSC 3008 转义；`--reboot CMD` 用于会让 guest 重启的命令，之后的命令等下一次登录后的提示符再发，因为 `systemctl reboot` 发出后马上回到提示符，下一条命令会送进正在关闭的 shell 里丢掉。

`fuzz` 不在默认集合里：它按墙钟时间计费（默认每 target 300 秒），而 `make test`
应该是随手就能跑的。要跑就显式写出来。可用 `FUZZ_TIME=` 调整预算。

## 为什么构建在 Makefile、判定在 tests/

`make` 负责“把源码变成产物”，验收负责“判断产物对不对”。所以 Makefile 里只有
测试二进制的构建规则和一次 `./tests/run.py` 的转发，一行断言都没有。理由和当初
把验收挪出 Makefile 时一样：

- 断言需要比对输出、区分 PASS/FAIL/SKIP，写成 make recipe 会变成一堆
  `@if ... grep -q ... || exit 1`，出错时看不到实际输出是什么；
- 有些验收需要人眼判断（串口日志），这类东西不该出现在构建系统里；
- 后续 Step 的验收会越来越重，跟编译解耦之后才好单独重跑某一项。

## shell 断言框架

```sh
run_case "用例名" 命令 参数...   # 执行，stdout+stderr 合并进 $CUR_OUT
boot 步骤... -- "$VMM" ...       # 启动一次 guest，步骤是 guest_shell.py 的参数
check_case "用例名"              # 对上一次 boot 的输出做一个用例，可以有好几个
boot_case "用例名" 步骤...       # 一次启动只供一个用例时，上面两步合一
guest_ready || return 0          # 没有 guest 内核或 initramfs 时记 SKIP
expect_rc 0                      # 退出码
expect_has "子串"                # 必须出现（固定字符串匹配，非正则）
expect_line "整行"               # 必须有一行正好是它。用例自己 echo 的标记用它，expect_has 会匹配到命令回显
expect_not "子串"                # 必须不出现
expect_any "候选 1" "候选 2"     # 出现任意一个即可
check "说明" 命令...             # 命令成功；expect_test "说明" 是 test 的参数版本
end_case                         # 判定；失败时自动打印完整实际输出
```

失败用例的完整输出还会原样（保留 `\r` 和终端转义序列）写到 `build/test-failures/<suite>/NN.txt`，开头是用例名和退出码，失败信息里打印路径。终端输出常被调用方过滤或截断，偶发失败重跑不一定复现，这份文件就是留下来的现场。每个 suite 只保留最近一次运行：本次第一个失败时清空，整个 suite 通过时删除，所以目录里有文件就说明最近一次运行有失败。

`expect_not` 同样重要：`kvm-basics.sh` 里 `expect_not "SHUTDOWN"` 才能区分
“跑对了”和“跑飞了但恰好也打印了那行日志”。

`expect_not` 的子串要能唯一指认那条不该出现的日志，用日志前缀（如 `pvpanic:`）或整句，不用裸的设备名、文件名这类短词。`$CUR_OUT` 里有 VMM 打印的完整路径（例如 `loaded .../initramfs.cpio.gz`），`tests/mutate.py` 的副本目录又以 mutant 名命名，裸词会撞上路径，用例在 mutant 运行里被误判失败，掩盖它真正挡住的是哪条用例。

判不了就老实写进 `manual_guide`，不要为了凑自动化去断言一个其实证明不了什么的字符串。

## C 单元测试框架

`unit/harness.h`，只有计数和打印：

```c
T_CASE("用例名");
CHECK(cond, "说明 %d", x);
CHECK_U64(got, want, "说明");     // 失败时同时打十进制和十六进制
CHECK_PTR(got, want, "说明");
return T_SUMMARY();               // 打印 "N checks in C cases, M failed"
```

被测代码会等一件事（回复、完成、退出）时，`main` 开头再写 `T_HANG_GUARD(秒数)`：它写错了就可能永远等下去，到时间后测试在当前用例上记失败并退出。不要直接用 `alarm()`，它只会让信号杀掉进程，看不出停在哪，变异测试也不认这种没有 `FAIL` 行的失败。

单元测试用 ASan + UBSan 编译（Makefile 的 `unit_test`），而且带 `-fno-sanitize-recover=all`。最后这个开关是关键：默认 UBSan 只打一行警告然后继续跑，退出码仍是 0，等于没测。考察几个线程同时访问同一份状态的测试改用 ThreadSanitizer（Makefile 的 `thread_test`），它和 ASan 不能用在同一个程序里；发现竞争时测试打印一行 `FAIL`，和断言失败一样判定。

`unit.sh` 的判据是「退出码为 0」且「摘要里是 `0 failed`」且「输出里没有
`AddressSanitizer` / `runtime error:`」——三条缺一不可，因为断言全过但
sanitizer 报错是完全可能的（本仓库现在就有这么一例，见 TEST_DESIGN.md 的 E6）。

## negative control

`make test negctl`。一套断言全绿，只说明它在当前实现上没报警，不说明它**有能力**报警。这个 suite 把被测代码换成故意写错的版本，跑同一套用例，要求每一个 mutant 都因为断言失败而让测试非零退出——**退出码为 0 才是 FAIL**。

mutant 有两类，优先用第一类：

- **接口层**：`unit/*_mutants.c` 里每个 mutant 是一份故意写错的完整对外函数，测试用 `--mutant N` 换上它。它只依赖函数签名，`src/` 内部怎么重构都不影响。
- **源码层**：`mutants/<里程碑>.py` 里每个 mutant 是一段源码文字的替换，`mutate.py` 把构建要用的文件复制到临时目录、打上替换、用 Makefile 的规则重新构建列出的单元测试再跑。错误点在 static 函数或一条条件表达式里（例如 AHCI 什么时候发 MSI），换不掉整个对外函数时只能这样做。替换按文字定位而不按行号；源码改动让那段文字不再恰好出现一次时报 `STALE`，suite 失败，这时照新源码改写那一项，而不是删掉它。重构或改写被 mutant 引用的源码之后先跑 `tests/mutate.py --stale`：它只比对文字、不构建，不到一秒就列出所有过期的条目，不必等整个 negctl 跑完才发现。
- **源码层的 e2e mutant**：条目写 `suite=` 而不是 `tests=`，`mutate.py` 在副本里构建 `build/vmm` 再跑那个 e2e suite，出现第一个 FAIL 用例就停下并判为被抓住。用于只有让 guest 真跑起来才看得到的错误（例如整机复位漏恢复 AP 的状态）。每个最多要跑一整个 suite，negctl 里只检查它们的文字有没有过期，要跑时点名：`tests/mutate.py system-reset`。e2e suite 一次只跑一个：几个 `--smp 4` 的 guest 抢 CPU 时，用例的超时会被当成 FAIL，mutant 看起来被抓住了，结论却不可信。基线要求 suite 全部 PASS 且没有 SKIP，否则被 SKIP 的用例根本没跑，mutant 逃掉也看不出来。

```sh
build/tests/mem_test --list-mutants      # 接口层：列出 mutant 及它违反的契约
build/tests/mem_test --mutant 3          # 单独跑一个，看它红在哪条用例
tests/mutate.py --list                   # 源码层：列出 mutant、要跑的测试、违反的契约
tests/mutate.py --stale                  # 只查哪些 mutant 的文字已和源码对不上，不构建
tests/mutate.py pci-msi/ahci-no-msi-cap  # 单独跑一个；--keep 留下临时目录看补丁
tests/mutate.py system-reset             # 点名的 set 连 e2e mutant 一起跑，需要 /dev/kvm 和 guest 内核
tests/mutate.py monitor                  # 同上，monitor 的协议 mutant 和 vCPU 工作队列 mutant
tests/mutate.py split-irqchip            # 同上，三个芯片模型的 mutant 和主板接线、补发策略的 e2e mutant
```

`mutate.py` 先在没打补丁的副本上跑一遍同一批测试，这个基线不绿时它直接报错，因为那时每个 mutant 都会“被抓住”，结论没有意义。每个 mutant 用基线副本的硬链接副本，只重编依赖被改文件的对象文件，所以源码改得越靠近公共头文件，重编的越多。

**加新契约时配一个对应的 mutant**，这份清单才一直有意义。这套东西是有回报的：`mem_test` 最初漏掉了 `len-truncated-32` 这个 mutant——长度表里没有“低 32 位小、高 32 位非零”的值，任何把 `len` 截成 32 位的实现都能溜过去。是 negctl 逼出来的，不是想出来的。

它证明什么、不证明什么，见 `unit/mutants.h` 开头。

## 写新测试时的几条约定

- **oracle 不能是被测实现自己。** 期望值要来自头文件里的契约注释、spec、
  Linux 驱动源码或一份独立写出的模型。不要用当前输出生成 golden file。
- **判不了就标出来。** 语义尚未定下来的行为写成 `[CHARACTERIZATION]` 用例，
  只记录当前行为，并在 TEST_DESIGN.md 里登记成未决问题。
- **断言用的标记必须由 guest 计算生成**（`echo MARK-$((6*7))` 而不是直接断言
  命令输出），否则会被 shell 的命令回显误匹配。
- **`timeout` 直接包 VMM 会因为进程组和 SIGTTOU 卡死**，人工跑要用
  `timeout --foreground`；`run_case` 已经把 stdin 接到 `/dev/null` 规避了这一点。
