# AGENTS.md — mini-vmm 工作契约

<!-- AGENTS.md -->

mini-vmm 是一个用 C 写在 Linux/KVM 上的学习型 VMM，目标是亲手把现代虚拟机涉及的机制完整走一遍：CPU、内存、中断、PCI、全模拟设备、VirtIO、vhost、VFIO、SR-IOV、热插拔、迁移、固件。它不是生产级 VMM，优先级依次是：正确性、可观测性、模块小而易懂、学习价值。功能数量和 benchmark 数字排在这些之后。

接手时按这个顺序读：

1. `MILESTONES.md`：完整路线图和每个里程碑的验收标准，勾选状态就是当前进度。
2. `HANDOFF.md`：开发环境，以及挂不到某一处代码上的坑。
3. `tests/README.md` 和 `tests/TEST_DESIGN.md`：测试怎么跑、判据从哪来。
4. 要改的子系统对应的 `blog/mini-vmm/` 章节（见 `HANDOFF.md` 的索引）。

## 权威资料

协议常量、结构体布局、寄存器定义、boot entry 约定、ioctl 用法，只能从权威资料推导，不能凭记忆填写。每个里程碑的 `参考` 字段列出了它用到的资料，通用的几类是：

- Linux x86 启动：`Documentation/arch/x86/boot.rst`、`arch/x86/include/uapi/asm/bootparam.h`
- KVM / VFIO / vhost：`linux/kvm.h`、`linux/vfio.h`、`linux/iommufd.h`、`linux/vhost.h`，以及 host 内核里对应的实现源码
- VirtIO：OASIS VirtIO Specification，以及 Linux 的 `virtio_*` UAPI 头文件
- 硬件设备：对应芯片的 datasheet 或行业规范（PCI/PCIe、AHCI、NVMe、xHCI、ACPI 等）

QEMU、kvmtool、SeaBIOS、Linux samples 只能作为实现参考，它们的做法不等于规范。理由：参考实现常常为兼容历史 guest 或自身架构做了取舍，照抄会把这些取舍当成协议带进来。

当前里程碑需要的规范或头文件拿不到时，停下这一部分，说清缺的是哪一个定义，不要猜一个值继续写。猜出来的常量在 guest 侧往往表现为“偶尔失败”，排查成本远高于停下来补资料。

## 推进里程碑的方式

**一次只推进一个里程碑。** 先读它依赖的稳定代码和参考资料，明确最小的可观察目标，只实现达到这个目标所需的代码，验证通过后写笔记，然后停下。不顺手做下一个，也不重构和它无关的稳定模块。理由：一次只引入一个新机制，出问题时才能确定是哪个机制坏了，笔记也才能讲清楚这个机制本身。

**新的大型子系统先定接口。** 先确定数据结构、所有权和生命周期规则、对外函数签名、状态机状态、必须始终成立的 invariant，再写 `.c`。只有出现至少两个真实调用方时才做泛化，不提前设计庞大的通用抽象。

**调试由证据驱动。** crash、hang、启动失败、中断丢失、virtqueue 损坏这类问题，依据的必须是真实现场：`KVM_EXIT_*` 信息、返回值、`errno`、guest dmesg、host 日志、寄存器状态、queue index、descriptor 内容、中断计数。证据不够就加诊断输出（精确的 GPA/HVA、queue index、descriptor flags/len、状态迁移、ioctl 返回值、vector/GSI、相关寄存器），不根据代码位置相邻去猜。修改代码之前尽量保留并解释失败现场。说不清具体失败机理的 patch 不算修好。

## 长期 invariant

### guest 内存

- 始终维护显式的 guest 内存区域模型，不把 GPA 直接当 host 指针用。
- guest 提供的任何地址范围都经过统一的、带长度检查的 GPA → HVA 接口，检查整数溢出、是否完整落在合法区域内、长度是否有效，需要时检查读写方向。
- descriptor chain、PRDT、scatter-gather list 里的每一个分段都单独检查。

guest 完全控制这些地址和长度，漏检一处就是 host 进程的任意读写。

### 设备分层

- **transport / 总线**（PCI、VirtIO-PCI、VirtIO-MMIO）、**队列机制**（split / packed virtqueue、描述符环）、**设备语义**（blk、net、vsock、SCSI 等）、**后端**（TAP、磁盘文件、vhost、vhost-user）四层分开。
- 同一种设备语义在协议允许的范围内能被多种 transport 复用；同一个后端能被全模拟设备和半虚拟化设备共用（例如 e1000 和 virtio-net 共用 TAP 后端）。
- descriptor walking 逻辑只有一份，不在各个 transport 里各写一遍。
- guest 和 host 共享的 ring index 附近的内存序要重点审查。barrier 由 VirtIO spec 和目标架构的内存模型推导，不无理由地到处加。

### 先慢路径，后快路径

先走 `KVM_EXIT_MMIO` 和显式中断注入，再上 ioeventfd / irqfd；先做用户态后端，再做 vhost；先做同步块 I/O，再做 io_uring。理由：这个项目的学习价值之一，就是能对照观察加速前后到底变了什么，跳过慢路径就没有了对照组。

### 范围之外

- seccomp、jailer、cgroup 沙箱，HTTP/REST/JSON 管理 API，rate limiting，生产级 metrics：这些是生产化需要的，不涉及新的虚拟化机制。运行时控制用 monitor 里程碑的文本协议就够了。
- VirtIO legacy（0.95）transport：现代 Linux guest 都支持 modern 接口，legacy 只多出一套兼容分支，没有新的机制可学。
- Windows guest 及其专用机制（如 Hyper-V enlightenment）：项目只面向 Linux guest，guest 侧内核模块、验收手段和对内核源码的追踪都建立在 Linux 上，同一类机制在 Linux guest 上已经有 kvmclock、PV 特性这些对应物。
- 路线图以外的通用硬件模拟：每个设备都是为了演示某个机制而选的，见 `MILESTONES.md` 里各设备的选型理由。

## 完成标准

一个里程碑除了它自己的勾选项，还要同时满足下面四条。

**代码**
- 修改范围只覆盖当前里程碑。
- 不引入新的编译警告。
- `open`、`mmap`、`ioctl`、`pread/pwrite`、`read/write` 等可预期失败的调用都检查返回值。
- 所有 guest 控制的地址和长度在解引用之前完成检查。
- 函数一般不超过 100 行。超过往往说明一个函数里混了几层抽象，读者得同时记住流程和每一步的细节；拆成有名字的步骤，让函数本身读起来就是流程。确实没法拆时，在函数旁写明理由。

**可复现验证**
- 自动化验收进 `make test`，e2e suite 以里程碑 ID 命名。
- 写清 build 命令、run 命令、需要的 host 准备、精确的预期输出和客观的通过判据。“在我机器上能跑”不算判据。
- 验收测试先在修复前或功能缺失时看到它失败，证明它真的能挡住回归。

**失败可观测**

失败路径要暴露足够的状态，让后续调试不靠猜。例如：KVM exit reason 和 payload；启动失败时的寄存器状态；virtqueue 失败时的 desc index、flags、len、GPA；transport 失败时的 MMIO/PCI offset 和访问宽度；中断失败时的 GSI、vector、eventfd、中断计数；直通失败时的 VFIO region/IRQ 元数据和 ioctl `errno`。

**笔记**

`blog/` 是面向读者的笔记，每个项目一个目录：`blog/mini-vmm/` 讲 VMM，`workloads/` 里的项目各用自己的名字（例如 `blog/net-basics/`），有第一篇文章时才建。每个目录各自从 01 编号，按编号顺序阅读。目录名已经说明属于哪个项目，所以章节目录只写“编号.主题”。

需要大量第三方知识的主题（例如 ACPI、中断控制器这类要先讲清规范的内容）拆成原理篇和实现篇，否则只写一章，原理和实现放在一起，因为原理部分撑不起单独一篇，拆开只会让读者在两篇之间来回跳。设备模拟这类原理和代码一一对应、篇幅又长的主题（例如 e1000）分成多 P，每 P 讲一块机制，先原理后代码，读者读完一块的原理马上能对上它的实现，篇幅靠分 P 控制。需要追到 guest 内核、KVM 实现或硬件规范深处的内容也写在对应章节里就地讲清。

写作时机按内容分：原理篇可以在实现之前写，它只讲规范和在现成实现（QEMU 的设备、Linux 的驱动等）上观察到的现象，不讲本项目的设计，所以不会因为实现调整而作废，也让读者和实现者先有共同的概念基础；数据来源要写明是哪个现成实现。实现篇和讲本项目代码的章节在验证通过之后写，只描述真正验证通过的行为，不写最初计划中的设计。

文章的目的是让读者建立心智模型，不是介绍代码。判断标准是：读者忘掉函数名和编号之后，仍能重新推出这个架构。代码细节随时可以查，也会随实现变化，留在读者脑中的模型才长期有用。

- 从需求推出设计：先让读者看到没有这个机制时缺什么，再让每个设计各自回答一个问题。
- 每节先给一个具体场面，再提出读者此刻会卡住的问题，然后才给答案。术语先解释再使用。
- 分清哪些复杂来自问题本身，哪些来自历史，并讨论今天重新设计会怎样选。理由要在规范、代码或提交历史里查得到。
- 主要靠图表达：结构、关系、消息往来和先后次序用 SVG 或单文件 HTML 画出来，文字负责提出问题和说明因果。一张静态图能说清的用 SVG；读者必须自己改变次序或参数才能明白的用 HTML，并且只留一种操作，因为控件和状态一多，读者要先学会用这个页面，就顾不上机制本身了。
- 正文最后单独一节“动手实践”，确实没有办法动手的主题才省略：读者自己敲命令、改配置、看效果，最好用这个机制做出一件日常用得上的小东西。目标是让读者直观地知道它有什么用，否则学了一堆抽象机理却不知道拿来做什么；所以不在这里展开理论，也不专门去撞极少见的竞态，那是测试的事。实验要用脚本时只写直达主题的那几行，不处理罕见错误，因为脚本一长，读者就看不出哪一行在用这个机制。
- 编号、feature bit、结构体布局、对应的源码、引用过的规范和头文件放进附录，放在正文里会打断推导。

写进仓库的所有文字（blog、README、设计文档、代码注释）都要满足两条：拿到任何一台机器、任何一个内核版本上读都成立；每篇自己讲全，不依赖别的文档。具体是：

- 源码引用写文件和符号（函数、结构体、宏），不写行号。行号每个版本都会变，读者用符号名自己就能搜到，行号只会让文档跟着每次内核升级过时。
- 不把某台机器、某个版本的情况当事实写，例如 host 的 CPU 型号、内核版本。行为确实随 CPU 特性、内核版本或配置变化时，写清条件，以及读者怎么判断自己的机器满足哪一种。
- 测出来的绝对数字（耗时、exit 次数、频率）不当结论写。结论写成由机制推出、在任何机器上都成立的关系，需要数字时给出读者自己测量的命令。
- 不写交叉引用，包括其他篇、其他卷、其他小节，以及“前面讲过”“后面会讲”。读者需要的前置知识在本篇讲清，宁可和别的文档重复。理由：文件系统不记录文档之间的引用关系，被引用的一篇改了，引用它的地方不会报错，只会悄悄变成错的。外部规范和文献可以引用。

## 代码结构

```text
src/
  main.c                进程入口：按阶段装配、运行、报告、释放
  config.c  opts.c      命令行解析成 struct vmm_config；opts.c 解析 key=value 列表
  machine.c             板级装配：裸机或 PC 平台挂哪些设备、用哪个装载器
  vm.c  vcpu.c  smp.c   VM 创建与销毁；vCPU 运行循环与 exit 分发；vCPU 线程、停机协调、工作队列
  reset.c  power.c      整机复位与上电状态；ACPI 关机与复位请求
  mem.c  mem_backend.c  guest 内存区域与 GPA → HVA；承载 guest RAM 的 host 内存（--mem-backend）
  mem_plug.c            运行中按块插拔的内存，通知持有 guest 内存映射的后端
  io_bus.c  lock.c      PIO/MMIO 地址表与分发；带层级检查和让出的锁
  kvm_wrappers.c        KVM ioctl 封装
  unix_listen.c         在一个路径上监听 unix socket
  log.c                 日志
  monitor*.c            运行时控制接口的协议与命令
  exit_stats.c  kvm_stats.c   exit 统计与 KVM 二进制统计
  arch/                 vendor 相关（amd/ 同时服务 AMD 和海光）
  boot/                 payload 与 Linux 装载器、boot_params/E820、MP table、ACPI 表、页表
  devices/              设备：platform/ 是主板上的（中断控制器、定时器、串口、ACPI 电源），pci/ 是全模拟的 PCI 设备；device.c 从 --device 找到设备类型，hotplug.c 在运行中增删
  pci/                  PCI 总线、配置空间、BAR、MSI/MSI-X
  virtio/               virtqueue（split、packed）、transport、设备语义
  vhost/                把 virtqueue 交给进程外的处理方：内核（vhost ioctl，vhost-vdpa、vhost-net、vhost-vsock）或另一个进程（vhost-user 协议的两端，以及独立的磁盘后端程序 build/vhost-user-blk）
  vduse/                反过来，由进程向内核提供 virtio 设备：VDUSE 的消息、队列和内存，以及磁盘服务程序 build/vduse-blk
  block/  net/          磁盘与网络后端
  usernet/              用户态网络协议栈：guest 网线另一端的虚拟网关，纯计算，不碰 fd 也不看时钟
  fs/                   代替 guest 访问一个 host 目录（不离开这个目录），以及其上的文件共享协议服务端
  scsi/                 SCSI 磁盘和 target：解释 CDB、给出 sense，不认识命令是怎样送来的
  vsock/                guest 与 host 之间的 socket：连接、流控和关闭，以及 host 一侧的 unix socket 后端
  chardev/              字符后端（终端、unix socket）：按 id 引用，前端是串口或 virtio console 端口
  io/                   事件循环，用户创建的 I/O 线程（--iothread）
  gdb/                  gdb 远程协议与 guest 调试
include/                与 src/ 同构的头文件
tests/                  见 tests/README.md
tools/                  guest 内核、initramfs、rootfs 构建脚本，在 host 内核里运行的 eBPF 程序（bpf/），trace 解码，在指定内核上跑测试的运行器（guest_run/），用难伺候的设备查 virtio 驱动（virtio_fault/）
workloads/              在 guest 里运行的项目，VMM 不依赖它们，见 workloads/README.md
ref/                    入库的硬件手册，来源和校验和见 ref/README.md
```

加一个 PCI 设备从 `tools/new_device.sh NAME` 开始，它生成寄存器头文件、设备和单元测试各一个文件，能编译、能在 guest 里枚举到。设备类型用 `VMM_DEVICE_TYPE` 在自己的文件里登记，源文件和测试由 Makefile 自动收集，所以不需要改任何已有的文件；一个设备如果非改公共代码不可，说明那一层缺了通用的能力，把能力加在那一层，不要让它认识这个设备。

新子系统可以新建目录，但上面的分层边界不要打乱：总线和 transport 不认识具体设备语义，设备语义不直接操作后端 fd。

## 重点审查区域

下面这些地方出错时症状离原因很远。改动它们时，要求一个小而准的测试加对应的 spec 引用，不接受“看起来应该对”的大 patch：

- KVM 特殊寄存器和段的设置；boot parameter 偏移与内核入口假设；E820 与 guest 物理内存布局
- PCI 配置空间访问宽度、对齐、BAR mask、capability 链；MSI / MSI-X / INTx 接线
- VirtIO feature 协商与设备状态迁移；descriptor chain 的终止条件和环检测；avail/used index 回绕；共享 ring 的内存序
- guest 提供的 GPA + 长度的算术
- 中断的确认与撤销；eventfd 的所有权与生命周期
- VFIO DMA map/unmap 的生命周期；BAR mmap 与 region capability
- vCPU 线程停止和暂停的竞态；snapshot 的静止点

## 开始一个里程碑时

动手前先给出：

1. 当前里程碑的 ID 和它要证明的那一项可观察行为；
2. 它依赖的、已经验证通过的模块；
3. 要用到的规范章节和头文件；
4. 最小实现方案。

宣布完成时给出：

1. 改了哪些文件、为什么；
2. build 命令和精确的 run/test 命令；
3. 预期的验证证据和实际跑出的证据；
4. 这个里程碑仍然存在的限制；
5. `MILESTONES.md` 里勾上的项。

勾选和改写 `MILESTONES.md` 要放在最后一次 `make test` 之前：`milestones` suite 以这份文件为输入，勾选会改变层级表（完成的里程碑带 ✓），先跑测试再勾选，提交的就是没验证过的状态。

任何时候都应该能回答这五个问题：上一个里程碑新增了什么机制；哪一个具体观察结果证明它真的工作；哪一份规范定义了这个行为；当前状态属于哪个子系统；从干净的 checkout 开始怎样完整复现。答不上来，说明里程碑切得太大，或者验证还不充分。

## dojo/

`dojo/` 是用户的调试训练档案：Claude 出题植入 bug，用户调试并写实验报告，Claude 评审。这个目录不受上面对仓库文字的要求约束，因为实验报告记录的正是推理过程和中间的错误假设。`report.md` 只由用户撰写，agent 只读不改，理由是报告的价值在于检验用户自己的理解。`challenge.md` 不能透露根因、改动位置或涉及的机制。`dojo/NNN` 分支是植入了 bug 的快照，不合入 master。
