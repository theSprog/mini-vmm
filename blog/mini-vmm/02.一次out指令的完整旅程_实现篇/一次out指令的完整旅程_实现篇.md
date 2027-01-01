这一篇对照 Linux 的真实源码，讲清楚一个最小 VMM 的每一步在内核里对应什么，以及一次 `out` 指令是如何完整穿透四个层次的。

本节的目标程序是一个约 200 行的 C 程序：它创建一台虚拟机，放进去一段 16 位实模式汇编，让这段汇编往串口端口写几个字符，然后停机。功能上等价于 `kvm-hello-world`，但我们要把每一行背后的机制讲透。

## 十一、最小 VMM 的骨架

### 11.1 打开设备与版本握手

```c
int kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
int version = ioctl(kvm_fd, KVM_GET_API_VERSION, 0);
if (version != 12)
    fatal("unexpected KVM API version");
```

`KVM_API_VERSION` 在 `include/uapi/linux/kvm.h` 里是 12，从 2007 年起就没变过，文档承诺以后也不变。KVM 的 ABI 演进方式不是升版本号，而是**通过 `KVM_CHECK_EXTENSION` 逐个特性查询**：

```c
if (ioctl(kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_USER_MEMORY) <= 0)
    fatal("required capability missing");
```

这个设计的好处是新老 VMM 和新老内核可以任意组合：老 VMM 在新内核上跑，只是用不到新特性；新 VMM 在老内核上跑，能力查询失败就降级。这是内核 ABI 兼容性的标准做法，值得在自己的项目里借鉴。

`O_CLOEXEC` 不是可选项。VMM 通常要 `fork`/`exec` 辅助进程（比如网络配置脚本），把 `/dev/kvm` 的 fd 泄漏给子进程是一个真实的安全问题。

### 11.2 创建虚拟机

```c
int vm_fd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
```

这一行在内核里做的事情不多，但值得知道它做了什么：分配一个 `struct kvm` 对象，初始化它的 memslot 数组（此时全空）、vCPU 数组（此时全空）、以及一把保护这些结构的锁；给它分配一个新的地址空间标识。

此刻这台虚拟机**没有内存、没有 CPU、没有任何设备**。它只是一个空壳。

### 11.3 申请 Guest 内存

```c
void *mem = mmap(NULL, MEM_SIZE,
                 PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                 -1, 0);
```

有几个决策点：

**为什么用 `mmap` 而不是 `malloc`？** 三个原因。一是需要页对齐——`KVM_SET_USER_MEMORY_REGION` 要求 `userspace_addr` 页对齐，`malloc` 不保证。二是需要控制标志位，比如后续要用大页时需要 `MADV_HUGEPAGE`，要支持内存气球时需要 `MADV_DONTNEED`。三是 `malloc` 对于几个 GB 的分配本来也就是转发给 `mmap` 的。

**`MAP_NORESERVE` 的意义。** 匿名映射是惰性的：`mmap` 只是在进程的地址空间里划出一段区间，并不真的分配物理页。物理页要等到**第一次访问触发缺页**时才分配。这意味着一台配置了 4 GB 内存、实际只用了 200 MB 的虚拟机，在 Host 上真的只占 200 MB。这是虚拟化超售（overcommit）的物理基础。

**这块内存在 Guest 眼里就是"物理内存条"。** Guest 内核启动时探测到的可用物理内存、它的 `page_alloc` 分配的每一个页帧、它的页表本身——全都落在这块 `mmap` 区域里。你在 VMM 里 `memcpy` 到 `mem + 0x1000`，Guest 就会在物理地址 `0x1000` 处看到这些字节。

### 11.4 注册内存槽

```c
struct kvm_userspace_memory_region region = {
    .slot            = 0,
    .flags           = 0,
    .guest_phys_addr = 0,              /* GPA 起点，必须页对齐 */
    .memory_size     = MEM_SIZE,       /* 必须是页的整数倍 */
    .userspace_addr  = (uint64_t)mem,  /* HVA 起点 */
};
ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &region);
```

结构体只有五个字段，但语义相当丰富：

- **`slot` 是槽位编号，不是地址。** 一台虚拟机可以注册多个槽，用来拼出带空洞的物理地址布局。真实的 x86 虚拟机通常至少有两个槽：低端 640 KB 以下一个，1 MB 以上一个，中间那段是历史遗留的 VGA/BIOS 空洞。
- **不同槽的 GPA 区间不能重叠**，否则 `ioctl` 返回 `EINVAL`。
- **把 `memory_size` 设成 0 表示删除这个槽。** 这是热插拔内存和 MMIO 区域动态重映射的机制。
- **`flags` 里的 `KVM_MEM_LOG_DIRTY_PAGES`** 会让 KVM 记录哪些 GPA 被写过。这是热迁移和快照的基础设施——迁移时先全量拷贝，然后反复拷贝脏页直到收敛。
- **注册不等于建立映射。** 这条 `ioctl` 只是往内核的 memslot 数组里插了一条记录，**不会**立刻建立 NPT 页表项。Guest 第一次访问某个 GPA 时硬件产生 `#NPF`，KVM 查 memslot 表，算出对应的 HVA，走一遍 Host 的缺页流程拿到物理页，才建立映射。**两层惰性分配就这样串起来了。**

### 11.5 创建 vCPU 与共享页

```c
int vcpu_fd = ioctl(vm_fd, KVM_CREATE_VCPU, 0);   /* 0 是 vCPU 索引 */

int mmap_size = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
struct kvm_run *run = mmap(NULL, mmap_size,
                           PROT_READ | PROT_WRITE, MAP_SHARED,
                           vcpu_fd, 0);
```

内核在 `KVM_CREATE_VCPU` 里分配了 `struct kvm_vcpu`，而对 AMD 平台来说，`svm_vcpu_create()` 会在这里做几件关键的事：分配那个 4 KB 的 VMCB 物理页、分配 8 KB 的 MSR 权限位图、把 VMCB 控制区按默认策略填好。

`init_vmcb()` 里那一长串拦截设置，就是决定哪些指令要陷出的位图。摘录实际代码：

```c
/* 摘自 arch/x86/kvm/svm/svm.c: init_vmcb() */
svm_set_intercept(svm, INTERCEPT_CPUID);
svm_set_intercept(svm, INTERCEPT_IOIO_PROT);     /* I/O 端口访问 */
svm_set_intercept(svm, INTERCEPT_MSR_PROT);      /* MSR 访问 */
svm_set_intercept(svm, INTERCEPT_VMRUN);         /* 嵌套虚拟化 */
svm_set_intercept(svm, INTERCEPT_SHUTDOWN);      /* triple fault */
...
if (!kvm_hlt_in_guest(vcpu->kvm))
    svm_set_intercept(svm, INTERCEPT_HLT);       /* hlt 指令 */

control->iopm_base_pa  = __sme_set(iopm_base);   /* 全 1 的 I/O 位图 */
control->msrpm_base_pa = __sme_set(__pa(svm->msrpm));
```

其中 `iopm_base` 指向的那块 12 KB 内存，在模块初始化时被填成了 `memset(iopm_va, 0xff, ...)`——**所有 65536 个端口全部拦截**。后面那条 `out` 指令因此一定会陷出。

### 11.6 设置初始寄存器：为什么必须改 CS

vCPU 被创建出来时，KVM 已经按照 x86 的**加电复位规范**初始化了它的状态。`kvm_vcpu_reset()` 里写得明明白白：

```c
kvm_rip_write(vcpu, 0xfff0);
/* 而 init_vmcb() 里：*/
save->cs.selector = 0xf000;
save->cs.base     = 0xffff0000;
```

实模式下取指的物理地址是 `CS.base + RIP`，所以复位后 vCPU 会从 **`0xFFFFFFF0`** 开始取指。这就是每一台真实 x86 机器加电后的第一条指令地址——那里应该是主板 BIOS ROM 的最后 16 个字节，通常放着一条跳转指令。

我们的虚拟机没有 BIOS，那个地址上什么都没有（也不在任何 memslot 里）。所以必须改：

```c
struct kvm_sregs sregs;
ioctl(vcpu_fd, KVM_GET_SREGS, &sregs);

sregs.cs.base     = 0;      /* 段基址清零 */
sregs.cs.selector = 0;
ioctl(vcpu_fd, KVM_SET_SREGS, &sregs);

struct kvm_regs regs = {
    .rip    = 0x1000,       /* 我们把代码拷到 GPA 0x1000 */
    .rflags = 0x2,          /* ← 注意这个值 */
};
ioctl(vcpu_fd, KVM_SET_REGS, &regs);
```

**`rflags = 0x2` 是一个必须记住的细节。** `RFLAGS` 的 bit 1 是保留位，x86 规定它**恒为 1**。

如果你把 `rflags` 初始化成 0，`VMRUN` 会在硬件的状态合法性检查阶段直接失败，你会看到 `KVM_RUN` 返回后 `exit_reason` 是 `KVM_EXIT_FAIL_ENTRY`，`hardware_entry_failure_reason` 是 `0xffffffffffffffff`（`SVM_EXIT_ERR`）。这个报错没有任何有用信息，是新手最容易卡住的地方之一。

另外注意 `KVM_GET_SREGS` / `KVM_SET_SREGS` 是"读-改-写"模式：先读出内核给的完整合法状态，只改需要改的字段，再写回去。绝不要自己从零构造一个 `struct kvm_sregs`——里面有大量段属性位、`CR0` 的保留位、`EFER` 的状态，构造错了同样是 `KVM_EXIT_FAIL_ENTRY`。

### 11.7 为什么可以直接跑 16 位实模式代码

这是一个容易被忽略但很有意思的点。

我们让 vCPU 从复位状态直接开跑，意味着它跑在 **16 位实模式**下——没有分页、没有保护模式、段寄存器还是"基址 = 选择子 × 16"的古老语义。

**在 AMD SVM 上，这是天然支持的。** SVM 的 Guest 模式对实模式没有任何特殊要求，VMCB 里存的就是完整的段基址/界限/属性，硬件直接按实模式语义执行。

**在早期 Intel VT-x 上则不行。** 最初的 VMX 规范要求 Guest 必须处于保护模式且开启分页，否则 `VMENTRY` 失败。为了跑实模式代码（每台虚拟机开机都要跑 BIOS，都是实模式），KVM 不得不用软件模拟 vm86 模式，还需要用户态提供一块专门的内存给假的 TSS 和恒等映射页表——这就是 `KVM_SET_TSS_ADDR` 和 `KVM_SET_IDENTITY_MAP_ADDR` 这两个 `ioctl` 存在的原因。它们**只在 Intel 平台上需要**，AMD 平台调用了也是空操作。后来 Intel 加入了 **unrestricted guest** 特性，硬件才原生支持实模式 Guest。

写跨平台 VMM 时，这是必须记住的少数几个真实差异之一。

### 11.8 载荷：一段 16 位汇编

```asm
    ; 这段代码被拷贝到 GPA 0x1000
    mov  al, 'H'
    out  0x3f8, al      ; 往 COM1 的数据端口写一个字节
    mov  al, 'i'
    out  0x3f8, al
    mov  al, 0x0a
    out  0x3f8, al
    hlt                 ; 停机
```

端口 `0x3f8` 是 x86 上 COM1 串口的基地址，其中偏移 0 是数据寄存器。真实硬件上，往这个端口写一个字节，16550 UART 芯片就会把它串行发送出去。我们的 VMM 会拦截这次写，然后把字节打到 Host 的标准输出上——**这就是"模拟一个设备"的最小形态**。

Guest 物理内存的布局是这样的：

```
   GPA
   0x000000  ┌────────────────────────────┐
             │   （未使用）                 │
   0x001000  ├────────────────────────────┤  ← RIP 从这里开始
             │   16 位机器码               │
             │   b0 48        mov al,0x48 │
             │   e6 f8        out 0xf8,al │
             │   b0 69        mov al,0x69 │
             │   e6 f8        out 0xf8,al │
             │   f4           hlt         │
   0x001010  ├────────────────────────────┤
             │                            │
             │   （未使用）                │
             │                            │
   0x200000  └────────────────────────────┘  ← memslot 边界，2 MB
                                              超过这里就没有映射了
```

补充一个编码细节：`out 0x3f8, al` 因为端口号超过 255，不能用 8 位立即数编码（`E6 imm8`），实际要写成 `mov dx, 0x3f8` + `out dx, al`（`EE`）。上图为了简洁用了 `0xf8` 端口示意。这类细节在手写机器码时必须查手册确认。

### 11.9 运行循环

```c
for (;;) {
    if (ioctl(vcpu_fd, KVM_RUN, 0) < 0)
        fatal("KVM_RUN failed: %s", strerror(errno));

    switch (run->exit_reason) {
    case KVM_EXIT_IO:
        if (run->io.direction == KVM_EXIT_IO_OUT &&
            run->io.port == 0x3f8) {
            /* 数据不在 run 结构体里，在 run + data_offset 处 */
            char *data = (char *)run + run->io.data_offset;
            fwrite(data, run->io.size, run->io.count, stdout);
        }
        break;

    case KVM_EXIT_HLT:
        printf("guest halted\n");
        return 0;

    case KVM_EXIT_SHUTDOWN:
        fatal("guest triple faulted");

    case KVM_EXIT_FAIL_ENTRY:
        fatal("VMRUN failed, reason 0x%llx",
              run->fail_entry.hardware_entry_failure_reason);

    default:
        fatal("unhandled exit reason %d", run->exit_reason);
    }
}
```

注意 `char *data = (char *)run + run->io.data_offset;` 这一行——指针基准是 `run`，也就是那块 mmap 区域的起点，`data_offset` 是相对它的偏移。它落在这块 mmap 区域的第 1 页（`kvm_run` 本身是第 0 页），KVM 把 PIO 的数据放在那里。

## 十二、一次 `out` 的完整穿透

Guest 执行 `out dx, al` 这一条单字节指令时，究竟发生了什么？完整链路如下：

```
┌─ Guest 模式 ─────────────────────────────────────────────────────────┐
│                                                                      │
│  RIP=0x1005:  out %al, (%dx)      ; DX=0x3f8, AL='H'                │
│                     │                                                │
└─────────────────────┼────────────────────────────────────────────────┘
                      │ (1) CPU 查 VMCB 的 IOPM 位图，
                      │     端口 0x3f8 对应的位 = 1 → 拦截
                      ▼
┌─ 硬件（AMD SVM）─────────────────────────────────────────────────────┐
│                                                                      │
│  · 指令不执行，Guest 状态回退到指令边界                                │
│  · Guest 的 CS/RIP/RSP/RFLAGS/RAX 等存回 VMCB.save                    │
│  · exit_code   = 0x07b  (SVM_EXIT_IOIO)                             │
│  · exit_info_1 = 端口/方向/宽度编码（见下）                            │
│  · exit_info_2 = 下一条指令的 RIP                                     │
│  · 恢复 Host 状态，切回 Host 模式                                      │
│  · 从 vmrun 的下一条指令继续执行                                       │
│                     │                                                │
└─────────────────────┼────────────────────────────────────────────────┘
                      │ (2)
                      ▼
┌─ Host 内核态（KVM）──────────────────────────────────────────────────┐
│                                                                      │
│  vmenter.S: 把 15 个 GPR 存回 vcpu->arch.regs，恢复 Host GPR，ret    │
│      │                                                               │
│  svm_vcpu_run()  → stgi()  重新打开全局中断                           │
│      │                                                               │
│  handle_exit()   → 读 vmcb->control.exit_code = 0x07b                │
│      │             → 查函数指针表 svm_exit_handlers[0x07b]            │
│      ▼                                                               │
│  io_interception()                                                   │
│      │  从 exit_info_1 解出：port=0x3f8, in=0, size=1, string=0      │
│      ▼                                                               │
│  kvm_fast_pio()  → kvm_fast_pio_out()                               │
│      │  ★ 数据直接从 vcpu 的 RAX 寄存器读出，无需解码指令              │
│      ▼                                                               │
│  emulator_pio_out() → kernel_pio()                                  │
│      │  先问：这个端口有没有内核内的模拟设备接管？                      │
│      │  （in-kernel PIT / PIC / 串口重定向等）                        │
│      │  本例中没有 → 必须交给用户态                                    │
│      ▼                                                               │
│  填 kvm_run：                                                        │
│      run->exit_reason    = KVM_EXIT_IO                              │
│      run->io.direction   = KVM_EXIT_IO_OUT                          │
│      run->io.size        = 1                                        │
│      run->io.port        = 0x3f8                                    │
│      run->io.count       = 1                                        │
│      run->io.data_offset = 4096      ← 数据放在第 1 页               │
│      *(char *)(pio_data) = 'H'                                      │
│      │                                                               │
│  kvm_skip_emulated_instruction()  ← ★ RIP 在返回用户态前就推进好了     │
│      │                                                               │
│  vcpu_enter_guest() 返回 0 → 跳出内层循环                             │
│      │                                                               │
└──────┼───────────────────────────────────────────────────────────────┘
       │ (3) ioctl(KVM_RUN) 返回 0
       ▼
┌─ Host 用户态（VMM 进程）──────────────────────────────────────────────┐
│                                                                      │
│  从 ioctl 返回，读 run->exit_reason == KVM_EXIT_IO                    │
│  读 run->io.port == 0x3f8   → 认出这是串口                            │
│  从 (char*)run + 4096 取出 'H'                                       │
│  fwrite 到 stdout           → 屏幕上出现 H                            │
│      │                                                               │
│  再次 ioctl(vcpu_fd, KVM_RUN, 0)                                    │
│      │                                                               │
└──────┼───────────────────────────────────────────────────────────────┘
       │ (4)
       ▼
   回到 KVM → vmrun → Guest 从 RIP+2 继续执行下一条指令
```

这条链路上有五个点值得展开。

### 12.1 `exit_info_1` 的编码

硬件通过一个 32 位字段把 I/O 访问的全部属性打包传出来：

```
   exit_info_1  位布局
   ┌───────────────────────────┬──┬───┬───┬─┬─┬─┐
   │  31            16         │15│9-7│6-4│3│2│0│
   ├───────────────────────────┼──┼───┼───┼─┼─┼─┤
   │      端口号 (16 位)        │  │ASZ│SZ │R│S│T│
   └───────────────────────────┴──┴───┴───┴─┴─┴─┘
     T   bit 0     = 1 表示 IN，= 0 表示 OUT
     S   bit 2     = 1 表示串操作（ins/outs）
     R   bit 3     = 1 表示带 REP 前缀
     SZ  bit 6-4   操作宽度：1/2/4 字节
     ASZ bit 9-7   地址宽度（串操作用）
```

对应的解码代码：

```c
/* 摘自 arch/x86/kvm/svm/svm.c: io_interception() */
u32 io_info = svm->vmcb->control.exit_info_1;

string = (io_info & SVM_IOIO_STR_MASK) != 0;
in     = (io_info & SVM_IOIO_TYPE_MASK) != 0;
port   = io_info >> 16;
size   = (io_info & SVM_IOIO_SIZE_MASK) >> SVM_IOIO_SIZE_SHIFT;

if (string)
    return kvm_emulate_instruction(vcpu, 0);   /* 串操作走完整模拟器 */

svm->next_rip = svm->vmcb->control.exit_info_2;
return kvm_fast_pio(vcpu, size, port, in);     /* 简单情况走快速路径 */
```

注意 `string` 那个分支：`outsb` 这类串操作要访问 Guest 内存、要递增 `RSI`、可能带 `REP` 循环几千次，硬件给的信息不够，必须调用 KVM 内部的完整 x86 指令模拟器。而普通的 `out` 走 `kvm_fast_pio` 这条几十行的快速路径。**这种"常见情况走快路，复杂情况回退到通用模拟器"的分层结构，在 KVM 里随处可见。**

### 12.2 为什么端口 I/O 不需要软件解码指令，而 MMIO 需要

这是理解 KVM 设备模拟的一个关键分水岭。

对于 `out` 指令，硬件在 `exit_info_1` 里给出了端口号和宽度，而**要写的数据永远在 `RAX` 里**（这是 `out` 指令的语义强制规定的）。所以 KVM 直接 `kvm_rax_read(vcpu)` 就拿到了数据，一次寄存器读取，成本几乎为零。

对于 MMIO（比如 `mov %eax, (%rdi)` 写一个设备寄存器），情况完全不同。硬件产生 `#NPF` 时只告诉 KVM"某个 GPA 发生了写违规"，**它不告诉你写的是什么值，也不告诉你数据来自哪个寄存器**——因为写操作的源可以是任意寄存器、任意立即数、任意寻址模式。KVM 别无选择，只能：

1. 根据 Guest 的 `RIP` 反向读取 Guest 内存里的指令字节；
2. 调用 `x86_emulate_instruction()` 完整解码这条 x86 指令；
3. 从解码结果里找出源操作数，再从 `vcpu->arch.regs[]` 里取出实际数值。

一个完整的 x86 指令解码器，是 KVM 里最复杂的组件之一（`arch/x86/kvm/emulate.c` 有五千多行）。所以从性能角度说，**端口 I/O 的陷出比 MMIO 的陷出便宜得多**。

这也解释了一个初看反直觉的现象：VirtIO 的 MMIO 传输层看起来比 PCI 端口 I/O 更"现代"，但单次访问的陷出成本反而更高。真正的性能解药不是换传输层，而是 `ioeventfd`——把特定 MMIO 地址的写操作在内核里直接转成一次 eventfd 通知，**根本不进指令模拟器，也不回用户态**。

### 12.3 RIP 由谁推进

这是一个必须明确的责任边界问题：陷出之后，Guest 的 `RIP` 还停在 `out` 这条指令上（硬件把状态回退到了指令边界）。如果没人推进它，恢复执行后会再次执行同一条 `out`，无限循环。

答案是：**内核负责，用户态不用管。** 看 `kvm_fast_pio` 的实现：

```c
int kvm_fast_pio(struct kvm_vcpu *vcpu, int size, unsigned short port, int in)
{
    int ret;
    if (in)
        ret = kvm_fast_pio_in(vcpu, size, port);
    else
        ret = kvm_fast_pio_out(vcpu, size, port);
    return ret && kvm_skip_emulated_instruction(vcpu);
}
```

`kvm_skip_emulated_instruction()` 把 `RIP` 推进到 `exit_info_2` 给出的下一条指令地址。这发生在**返回用户态之前**。所以用户态 VMM 只需要处理数据，不需要碰寄存器。

顺带一提，`kvm_fast_pio_out()` 里有一段有趣的注释：

```c
/*
 * Workaround userspace that relies on old KVM behavior of %rip being
 * incremented prior to exiting to userspace to handle "OUT 0x7e".
 */
if (port == 0x7e && kvm_check_has_quirk(vcpu->kvm, KVM_X86_QUIRK_OUT_7E_INC_RIP))
```

这是为了兼容某个依赖旧行为的用户态程序而保留的特殊逻辑。内核 ABI 一旦发布就不能破坏，哪怕只有一个用户——这条规则的代价就是这种针对单个端口号的兼容分支。

### 12.4 `KVM_EXIT_HLT` 为什么会出现

Guest 执行 `hlt` 时，我们的 VMM 收到 `KVM_EXIT_HLT`。但如果你用 QEMU 跑一台正常的 Linux 虚拟机，会发现几乎看不到这个退出——Guest 的 idle 循环里 `hlt` 每秒执行几千次，却不会陷到用户态。

原因在这段代码里：

```c
static int __kvm_vcpu_halt(struct kvm_vcpu *vcpu, int state, int reason)
{
    ++vcpu->stat.halt_exits;
    if (lapic_in_kernel(vcpu)) {
        vcpu->arch.mp_state = state;    /* 内核内部处理，不回用户态 */
        return 1;
    } else {
        vcpu->run->exit_reason = reason;  /* 回用户态 */
        return 0;
    }
}
```

分支的条件是 **`lapic_in_kernel(vcpu)`**：这台虚拟机有没有内核内的本地 APIC（中断控制器）。

- QEMU 会调用 `KVM_CREATE_IRQCHIP`，让 KVM 在内核里模拟 LAPIC/IOAPIC/PIC。此时 `hlt` 的语义是"停下来等中断"，而中断也在内核里，KVM 完全有能力自己处理：把 vCPU 置为 HALTED 状态，在内核里睡眠，等中断来了再唤醒。**用户态全程不知情**，省掉一次往返。
- 我们的最小 VMM 没有创建 irqchip，KVM 里没有中断控制器，它无法判断什么时候该唤醒这个 vCPU，只能把决定权交给用户态。

所以 `KVM_EXIT_HLT` 更像是一个"简化配置下的产物"。理解这一点，也就理解了为什么后面实现中断时，`KVM_CREATE_IRQCHIP` 是一个性能上的必选项——它把整个中断处理路径都留在了内核里。

### 12.5 责任边界总结

把这一节的内容压缩成一张表：

| 职责 | 硬件 | KVM（内核） | VMM（用户态） |
|---|---|---|---|
| 判断是否需要陷出 | ✔ 查拦截位图 | 配置位图 | — |
| 保存/恢复 Guest 状态 | ✔ 段/CR/RIP/RSP/RAX | ✔ 15 个通用寄存器 | — |
| 给出退出原因 | ✔ exit_code | 翻译成 KVM_EXIT_* | 读取分发 |
| 解码指令（MMIO 时） | — | ✔ x86 模拟器 | — |
| 推进 RIP | — | ✔ | — |
| 地址翻译 GVA→GPA→HPA | ✔ 二维页表漫游 | 维护 NPT | 注册 memslot |
| **模拟设备行为** | — | 少数几个（PIC/PIT/LAPIC） | ✔ **绝大部分** |
| 决定 Guest 内存布局 | — | — | ✔ |

最后一行是重点：**VMM 存在的意义，就是那张"绝大部分设备"的表。** CPU 和内存的虚拟化，硬件和 KVM 已经替你做完了；从这里往后的所有工作——串口、块设备、网卡、中断路由、VirtIO 协议、快照——都是在这个 `while (KVM_RUN)` 循环的各个 `case` 分支里填内容。

## 十三、调试清单

写第一个 VMM 时会撞上的坑，按出现频率排序：

**`KVM_RUN` 返回 `KVM_EXIT_FAIL_ENTRY`，`hardware_entry_failure_reason = 0xffffffffffffffff`。**
硬件的状态合法性检查失败。按顺序检查：`rflags` 的 bit 1 是不是 1；段寄存器的属性位是不是从 `KVM_GET_SREGS` 读出来再改的；如果开了保护模式，`CR0.PE`、`CR4`、`EFER.LME/LMA` 和实际的段属性是否自洽。这个错误不给任何细节，只能逐项排除。此时可以打开内核的 `kvm` tracepoint 或者看 `dmesg`，SVM 在某些情况下会打印完整的 VMCB dump。

**`KVM_EXIT_SHUTDOWN`。**
Guest 触发了 triple fault——异常处理时又产生异常，连续三次。在真机上这会导致 CPU 复位。最常见的原因是 Guest 跳到了没有代码的地址，或者 IDT 没设好就产生了异常。检查代码是否真的被拷进了 memslot 覆盖的 GPA、`RIP` 和 `CS.base` 是否匹配。

**访问 `run->io.data_offset` 时段错误。**
`mmap` 的长度用了 `sizeof(struct kvm_run)`。必须用 `KVM_GET_VCPU_MMAP_SIZE`。

**`KVM_SET_USER_MEMORY_REGION` 返回 `EINVAL`。**
`guest_phys_addr` 或 `userspace_addr` 没有页对齐，或者 `memory_size` 不是页的整数倍，或者与已有槽重叠。

**`KVM_EXIT_INTERNAL_ERROR` 且 `suberror = KVM_INTERNAL_ERROR_EMULATION`。**
KVM 的指令模拟器遇到了它解不了的指令。通常意味着 Guest 已经跑飞了，正在把随机数据当指令执行。`run->internal.data[]` 里会带上出错时的指令字节，可以拿去反汇编看看跑到哪了。

**观测工具。**
`perf kvm stat live` 可以实时看退出原因的分布，这是判断性能瓶颈的第一手段。更细的可以用 `trace-cmd record -e kvm:kvm_exit -e kvm:kvm_entry` 抓完整事件流。一台正常运行的虚拟机，退出原因分布中占大头的通常是 `#NPF`、`msr`、`io`；如果发现某个奇怪的退出原因占了 90%，那里就是问题所在。

## 十四、小结

回顾一下这条从 Popek-Goldberg 定理到一行 `fwrite` 的链路：

1. 虚拟化的本质是给操作系统提供机器抽象，难点在于 Guest 不知情、不合作。
2. x86 因为存在"敏感但不特权"的指令，无法用经典的陷入-模拟方法虚拟化。
3. 硬件辅助虚拟化引入了与特权级正交的 Host/Guest 模式，Guest 内核得以在真正的 ring 0 运行，"拦什么"由可编程的位图精确控制。
4. VMCB 是 Hypervisor 与硬件之间的共享内存契约，通用寄存器刻意交给软件管理以换取切换速度。
5. KVM 只做 CPU 和内存的虚拟化，把设备模型留给用户态，接口是三层文件描述符 + 一块共享内存页。
6. 于是一个 VMM 的骨架就是一个 `while (ioctl(KVM_RUN))` 循环，所有的功能都长在 `exit_reason` 的分支上。

从这里出发，往后每一步都是在这个骨架上加东西：让 Guest 进入 64 位长模式并加载真正的 Linux 内核（需要构造 GDT、页表和启动协议）；实现 VirtIO 让 Guest 用上块设备和网卡（需要理解 Virtqueue 这套共享内存环形队列协议）；引入 `ioeventfd` 和 `irqfd` 把热路径上的陷出压到最少；再往后是设备直通、多核和快照。

但无论加到多复杂，那个循环的形状不会变。

---

## 附：本文源码引用说明

文中引用的内核代码均来自 Linux 上游源码树，具体位置：

- `include/uapi/linux/kvm.h` —— `struct kvm_run`、`struct kvm_userspace_memory_region`、`KVM_EXIT_*` 常量
- `arch/x86/include/asm/svm.h`、`arch/x86/include/uapi/asm/svm.h` —— `struct vmcb`、`SVM_EXIT_*`、`SVM_IOIO_*` 编码
- `arch/x86/kvm/svm/svm.c` —— `init_vmcb()`、`io_interception()`、`svm_exit_handlers[]`、`svm_vcpu_enter_exit()`
- `arch/x86/kvm/svm/svm.h` —— `IOPM_SIZE`、`MSRPM_SIZE`
- `arch/x86/kvm/svm/vmenter.S` —— `__svm_vcpu_run`
- `arch/x86/kvm/x86.c` —— `kvm_fast_pio()`、`emulator_pio_in_out()`、`__kvm_vcpu_halt()`、`kvm_vcpu_reset()`
- `virt/kvm/kvm_main.c` —— `kvm_vcpu_fault()`、`KVM_GET_VCPU_MMAP_SIZE` 的处理

不同版本和发行版的内核里，个别函数的实现细节可能存在差异，但本文涉及的接口语义和数据结构布局是稳定的。
