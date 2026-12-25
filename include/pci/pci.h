/* include/pci/pci.h — PCI 总线：Type 1 配置机制、type 0 配置空间、BAR、INTx 路由
 *
 * 一条总线（bus 0），最多 32 个 slot，每个 slot 只有 function 0。slot 0 固定
 * 是 host bridge，其余 slot 按 pci_register_device 的调用顺序分配。
 *
 * 配置空间按字节建模：每个设备有 256 字节的 cfg[] 和同样大小的 wmask[]，
 * guest 写入时只有 wmask 里为 1 的位会改变（只读位、未实现的寄存器自然
 * 写不进去）。BAR 的大小探测完全由 wmask 表达：一个 size 字节的 BAR，
 * 地址位里低于 size 的那些位不可写，guest 写全 1 再读回，得到的就是
 * ~(size - 1) 加上只读的类型位，不需要为“探测”写专门的代码。
 *
 * BAR 的 decode 由 command 寄存器的 IO/MEM 位和 BAR 当前的值共同决定。
 * 任何触及 command 或 BAR 的配置写之后重新计算每个 BAR 应当响应的地址，
 * 有变化就调 vmm_io_move 把对应的 I/O 表项挪过去或撤掉。
 *
 * BAR 地址由 VMM 在注册设备时分配，并打开 decode，这是固件的职责：
 * 真实机器上 BIOS/UEFI 在启动 OS 之前就给每个 BAR 分好了地址，Linux 默认
 * 沿用固件的分配（pcibios_resource_survey），只给没分配的 BAR 补分配。
 * 直启 Linux 时没有固件，VMM 替它做这一步，guest 看到的就是“固件已经
 * 分配好”的状态。
 *
 * INTx 是电平信号。设备用 pci_set_irq 报告自己“有没有待处理的中断”，
 * 核心据此维护三样东西：
 *   - status 的 Interrupt Status 位：如实反映设备的电平，不受屏蔽影响；
 *   - 设备实际驱动到线上的电平：电平为 1 且 command 的 INTx Disable 为 0；
 *   - 每根 INTx 线的电平：线上所有设备输出的“或”（INTx# 是开漏、低有效，
 *     任何一个设备拉低整根线就有效），只在变化时调 KVM_IRQ_LINE。
 * 线电平必须按“或”算，而不是让每个设备直接拉 GSI：同一根线上的两个设备，
 * 一个撤销中断时会把另一个仍在请求的中断一起拉低，后者的中断就丢了。
 * 撤销同样要真的拉低：IOAPIC 的 PCI 引脚是电平触发，线一直高着，guest 每次
 * EOI 后 IOAPIC 都会再投递一次，表现为中断风暴。
 *
 * MSI（PCI 3.0 第 6.8 节）：设备声明 msi 后，核心在配置空间里生成 MSI
 * capability，guest 写什么地址和数据、什么时候打开，全部由 wmask 和配置写
 * 处理，设备不用碰配置空间。打开 MSI Enable 之后设备不得再用 INTx 引脚
 * （第 6.8.3.3 节），所以 INTx 的输出电平里多了一个条件；设备照样用
 * pci_set_irq 报告电平，guest 关掉 MSI 的那一刻，还挂着的请求立刻回到
 * INTx 线上，不会丢。
 *
 * 什么时候发一条 MSI 由设备决定，核心只提供 pci_msi_notify“发一条”：电平
 * 和消息之间没有通用的换算，AHCI 就规定 IS 寄存器的某些变化各发一条
 * （AHCI 1.3.1 第 10.7.2.1 节），不是简单地在电平上升沿发。
 *
 * 发不出去的消息（Bus Master 关着、地址或数据不合法、KVM 没有 vCPU 收下）
 * 都记日志，带 BDF、地址、数据和原因。换成一条新的地址/数据组合时立刻记，
 * 同一个组合连续失败按第 1、2、4、8……次记：配置写坏时日志不会刷屏，丢了
 * 多少条也看得出来，guest 接连写出几种坏配置时每一种都能看到。MSI-X 的消息
 * 走同一条发送路径，规则相同。
 *
 * MSI capability 的形状固定为：单个向量（MMC = 0）、64 位地址、没有
 * per-vector masking。64 位地址是规范的要求：设备作为 master 支持 64 位寻址
 * 时必须实现 Message Upper Address（第 6.8.1.5 节脚注），而做 DMA 的设备都是
 * 64 位的。需要多个向量或屏蔽的设备用 MSI-X。
 *
 * MSI-X（PCI 3.0 第 6.8.2、6.8.3 节）：设备声明向量数 msix_vectors 和一个
 * 空着的 BAR 号 msix_bar，核心把这个 BAR 整个拿来放 MSI-X table 和 PBA，读写
 * 都由核心处理，设备只调 pci_msix_notify(dev, n)“第 n 项要发一条”。用独占
 * 的 BAR 是规范实现注记推荐的做法：table 和设备自己的寄存器不共用一个
 * 4 KiB 页，设备的 BAR 回调也不用为 MSI-X 留出一段地址再转交。
 *
 * 屏蔽和 pending 位的规则全部在核心里：
 *   - 一项被屏蔽，是它自己的 Mask 位为 1，或者 Function Mask 为 1。
 *   - notify 时这一项被屏蔽，就不发，只置 PBA 里它的 pending 位。
 *   - 屏蔽解除时（清 Mask 位、清 Function Mask、打开 MSI-X Enable），
 *     pending 的项立刻补发一条并清 pending。
 *   - 设备的中断原因被软件处理掉了（比如驱动轮询后确认），设备调
 *     pci_msix_clear_pending 清掉 pending，免得解除屏蔽后补发一条已经
 *     没有原因的消息（第 6.8.3.5 节）。
 * 补发用的是解除屏蔽那一刻 table 里的地址和数据，所以核心不缓存表项：
 * 规范允许设备缓存未屏蔽表项的值，但要求解除屏蔽时更新，每次发都现读
 * table 就天然满足。
 *
 * table 项只接受对齐的 4 字节或 8 字节访问（第 6.8.2 节实现注记，其他访问
 * 结果未定义），这里读回全 1、写丢弃并记一次日志。8 字节访问按先低后高拆成
 * 两次 4 字节：规范允许软件在一项已屏蔽时用一次 8 字节写同时填 Message
 * Data 和 Vector Control，数据先于屏蔽位生效，拆分的顺序保证了这一点。
 * Vector Control 只有 Mask 位，保留位读 0；PBA 只读，写被丢弃。
 *
 * MSI-X 经 irqfd（设备置 msix_irqfd）：每个表项配一个 eventfd 和一个 GSI
 * （devices/platform/gsi_route.h 的 MSI 段），GSI 的路由就是这一项的地址和数据，
 * eventfd 用 KVM_IRQFD 挂在这个 GSI 上。发一条消息变成写一次 eventfd，KVM
 * 在写的那一刻按路由注入（virt/kvm/eventfd.c irqfd_wakeup），不再经
 * KVM_SIGNAL_MSI。核心让 irqfd 的状态始终跟着 table 走：
 *   - 一项“该挂上”，是 MSI-X 打开、这一项没被屏蔽、消息通过
 *     irqchip_msi_invalid 的检查；
 *   - 清 Mask 位、清 Function Mask、打开 Enable、没屏蔽时改地址或数据，
 *     核心都重新对一遍：该挂上的先把路由改成当前的地址和数据（没变就不
 *     提交）再挂上，不该挂上的摘下；复位时全部摘下。
 * 屏蔽期间 irqfd 一定是摘下的，所以“KVM 绝不注入一条被屏蔽的消息”不依赖
 * 写 eventfd 的是谁。vhost 这类内核里的后端可以直接写挂着的 irqfd
 * （pci_msix_irqfd），中断不经过本进程；挂摘之后核心调设备的
 * msix_irqfd_changed，设备把交给后端的 eventfd 换掉：摘下时换成自己读的
 * eventfd，读到后调 pci_msix_notify，屏蔽和 PBA 照常由核心处理。摘下和
 * 换掉之间后端写进 irqfd 的计数留在 eventfd 里，下次挂上时 KVM 发现已有
 * 计数立即注入，相当于解除屏蔽时补发；复位时读掉，因为那是复位之前的通知。
 * eventfd 和 GSI 在一项第一次该挂上时才分配，驱动没用到的项不占 KVM 的
 * 路由；分配了就不再回收，设备和 VM 同生共死。分配或 ioctl 失败的项留在
 * KVM_SIGNAL_MSI 路径上，中断照样送达，日志里有失败的 ioctl 和 errno。
 * 没有内核 irqchip（裸 payload 模式）时 irqfd 无从挂起，注册时就清掉
 * msix_irqfd，记一行日志。
 * 代价是看不到投递结果：KVM_SIGNAL_MSI 返回有几个 vCPU 收下了消息，写
 * eventfd 只知道写成功了，目标 APIC 不存在这类错误不再出现在日志里。
 *
 * capability 由核心依次排在 0x40 起：有 MSI 时 MSI 在前，然后是 MSI-X，
 * 最后是设备自己的 vendor-specific capability（第 6.7 节，ID 0x09），按
 * vcaps 数组的次序。偏移记在 msi_cap/msix_cap/vcaps[].at 里，guest 按链表
 * 找，不依赖具体位置。
 *
 * vendor-specific capability 的内容由设备定义，核心只管排布和按 wmask 存下
 * guest 的写。内容需要随访问产生动作时（virtio 的 PCI 配置访问窗口把对
 * pci_cfg_data 的读写转成一次 BAR 访问），设备填 cfg_read/cfg_written 两个
 * 回调：前者在取值之前调，设备可以先更新 cfg[]；后者在写入生效之后调。
 *
 * DMA 经 pci_dma_read/pci_dma_write，它们先检查 command 的 Bus Master
 * Enable：规范规定这一位为 0 时设备不能发起总线访问（第 6.2.2 节），驱动
 * 在 probe 里调 pci_set_master 打开它。没打开就 DMA 说明设备模型或驱动
 * 次序有问题，拒绝并记一次日志，而不是悄悄读写 guest 内存。
 *
 * 并发：注册发生在 guest 启动之前，之后有两类状态。
 *   - 配置空间和 BAR 是控制面，guest 的访问经 exit 分发进来，持 vm->io_lock。
 *   - 中断状态（MSI 和 MSI-X 的控制位、table、pending、irqfd、INTx 电平、投递计数，
 *     以及决定能不能投递的 command 寄存器）除了控制面还有设备的数据面在用：设备处理完
 *     请求就要发中断，那时可以不持 io_lock。它们由设备自己的 irq_lock 保护。
 * 控制面改动中断状态时两把锁都持有，所以持其中任意一把都能读。发中断的函数
 * （pci_set_irq、pci_msi_notify、pci_msix_notify、pci_msix_clear_pending）自己拿
 * irq_lock；设备要把“看是哪种模式”和“发中断”合成一步时自己拿这把锁，调带 _locked 的
 * 版本。几个设备共用的 INTx 线由总线的 intx_lock 保护，层级在 irq_lock 里面。
 * msix_irqfd_changed 在放开 irq_lock 之后调用，因为设备在里面要查 irqfd、改自己的状态。
 *
 * 参考：PCI Local Bus Spec 3.0（ref/PCI_Local_Bus_3.0.pdf）第 3.2.2.3.2 节
 * （Type 1 配置机制）、第 6.1 节（配置空间头）、第 6.2.5 节（BAR）、
 * 第 6.7 节（capability 链表）、第 6.8 节（MSI）；linux/pci_regs.h；
 * Linux arch/x86/pci/direct.c（pci_check_type1）、drivers/pci/probe.c
 * （__pci_read_base 的探测顺序）。
 */
#ifndef PCI_PCI_H
#define PCI_PCI_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "lock.h"
#include "vmm.h"
#include "memory.h"

struct vmm_vm;

#define PCI_MAX_SLOTS        32
#define PCI_CFG_SPACE_SIZE   256
#define PCI_NUM_BARS         6

/* Type 1 配置机制的两个端口：CONFIG_ADDRESS（只认 32 位访问）和
 * CONFIG_DATA（0xCFC-0xCFF，1/2/4 字节访问选中 dword 里的对应字节） */
#define PCI_CONF1_ADDR_PORT  0xCF8
#define PCI_CONF1_DATA_PORT  0xCFC

/* host bridge 向下转发的地址窗口，DSDT 的 _CRS 和 BAR 分配共用。
 *
 * MMIO 窗口就是 guest-memory 留出的 3G-4G 空洞去掉顶上的平台设备：
 * 板上 MMIO 设备区（memory.h），然后 0xFEC00000 起依次是 IOAPIC、HPET、
 * LAPIC 和固件区，这些地址不经过 PCI。
 *
 * IO 窗口覆盖整个 64K 端口空间，只挖掉 conf1 自己的 0xCF8-0xCFF：传统 ISA
 * 设备（串口、i8042、ACPI PM）在真实机器上也挂在 host bridge 下面，由
 * PCI-ISA 桥做减法译码，所以它们的端口本来就落在根总线窗口里。 */
#define PCI_MMIO_WINDOW_START  VMM_MEM_HOLE_START
#define PCI_MMIO_WINDOW_END    VMM_BOARD_MMIO_START   /* 不含 */
#define PCI_IO_WINDOW_END      0x10000U               /* 不含 */

/* VMM 分配 IO BAR 时从这里开始：0x1000 以下是 ISA 时代的固定端口，
 * Linux 自己分配时也从这里起（arch/x86 的 PCIBIOS_MIN_IO）。 */
#define PCI_IO_ALLOC_START     0x1000U

/* INTx 接线：slot s 的 INTA..INTD（pin 1..4）接 IOAPIC 引脚
 * 16 + ((s + pin - 1) & 3)。
 *
 * IOAPIC 的 0-15 脚留给 ISA IRQ（KVM 默认 GSI 路由是恒等的），PCI 从 16
 * 开始。相邻 slot 的同一个 pin 错开一根线（swizzle），这样都只用 INTA 的
 * 单功能设备会均匀分到 4 根线上，而不是全挤在一根上共享。
 *
 * DSDT 的 _PRT 和 MP table 的 PCI 中断项都由这个函数生成，两种固件表
 * 描述的是同一套接线。 */
#define PCI_INTX_GSI_BASE      16
#define PCI_INTX_LINES         4

static inline int pci_intx_gsi(int slot, int pin)
{
    return PCI_INTX_GSI_BASE + ((slot + pin - 1) & (PCI_INTX_LINES - 1));
}

/* 本项目自己的设备用的 vendor ID。0x1234 不在 PCI-SIG 的分配表里
 * （pci.ids 没有这个 vendor），QEMU 也拿它标识自己的模拟设备。Linux 里
 * 唯一按 0x1234 匹配 vendor 的驱动是 bochs（device 0x1111），本项目的
 * device ID 都避开了它，所以按 vendor/device 匹配的驱动不会绑上来。按类代码
 * 匹配的驱动不看 vendor ID：ahci 设备（类代码 01/06/01）靠 Linux ahci 驱动的
 * 通用类匹配表项绑定，见 include/devices/pci/ahci.h。 */
#define PCI_VENDOR_ID_MINIVMM      0x1234
#define PCI_DEVICE_ID_HOST_BRIDGE  0x0001

enum pci_bar_type {
    PCI_BAR_UNUSED = 0,
    PCI_BAR_IO,          /* 16 位 IO 地址，size 至少 4 */
    PCI_BAR_MEM32,       /* 32 位、不可预取，size 至少 16 */
};

struct pci_bar {
    /* 由设备填写 */
    enum pci_bar_type type;
    uint32_t size;                 /* 2 的幂 */
    void    *opaque;
    int (*read)(void *opaque, uint64_t offset, uint32_t size, void *data);
    int (*write)(void *opaque, uint64_t offset, uint32_t size,
                 const void *data);
    /* 可选。decode 打开、关闭或基址改变之后调用（持 io_lock），新的状态在
     * base、mapped 里。把 BAR 里的地址另外交给 KVM 的设备（ioeventfd）靠它
     * 跟着搬，旧地址上注册了什么由设备自己记着 */
    void (*moved)(void *opaque);

    /* 以下由 PCI 核心维护 */
    char     name[32];             /* "<设备名>.bar<i>"，exit 统计里的设备名 */
    int      io_slot;              /* 在 vm 的 PIO/MMIO 表里的下标 */
    uint64_t base;                 /* 当前 decode 的起始地址 */
    bool     mapped;               /* 当前是否在响应 */
};

/* MSI-X 的上限和 BAR 内布局。64 项让 PBA 正好是一个 qword；table 1 KiB、
 * PBA 放在 BAR 的后半，两者不重叠，各自 QWORD 对齐（第 6.8.2.4、6.8.2.5 节）。
 * BAR 取 4 KiB，是 table 不和任何别的东西共用一个页的最小大小。名字避开
 * linux/pci_regs.h 里 capability 寄存器字段的 PCI_MSIX_TABLE_OFFSET 等。 */
#define PCI_MSIX_MAX_VECTORS   64
#define PCI_MSIX_BAR_SIZE      0x1000
#define PCI_MSIX_BAR_TABLE     0x000
#define PCI_MSIX_BAR_PBA       0x800

/* 设备自己的 vendor-specific capability。data 是头两个字节（ID、next 指针，
 * 由核心填）之后的内容，从 capability 的第三个字节起；规范规定这个字节是
 * capability 的总长度，所以 data[0] 也由核心填。wmask 和 data 一一对应 */
#define PCI_VCAP_DATA_MAX      22

struct pci_vcap {
    /* 由设备填写 */
    uint8_t len;                       /* 总长度，含头两个字节，3..24 */
    uint8_t data[PCI_VCAP_DATA_MAX];
    uint8_t wmask[PCI_VCAP_DATA_MAX];

    /* 由 PCI 核心填写：capability 在配置空间里的偏移 */
    uint8_t at;
};

/* 一个 MSI-X table 项，字段次序即 BAR 里的布局（第 6.8.2 节图 6-11） */
struct pci_msix_entry {
    uint32_t addr_lo;
    uint32_t addr_hi;
    uint32_t data;
    uint32_t ctrl;
};

/* 一个 MSI-X 表项的 irqfd。fd 和 gsi 第一次该挂上时分配，之前为 -1 */
struct pci_msix_irqfd {
    int  fd;                       /* eventfd */
    int  gsi;                      /* gsi_route 的 MSI 段 */
    bool attached;                 /* 此刻挂在 KVM 上 */
};

struct pci_bus;

struct pci_device {
    /* 由设备填写 */
    const char *name;
    uint16_t vendor_id;
    uint16_t device_id;
    uint32_t class_code;           /* 24 位：base class | sub class | prog-if */
    uint8_t  revision;
    /* 0 表示不填（保持 0）。真实板卡由 EEPROM 或固件写入，驱动有时按它区分
     * 同一芯片的不同板型 */
    uint16_t subsys_vendor_id;
    uint16_t subsys_id;
    uint8_t  intx_pin;             /* 0 = 不用 INTx，1..4 = INTA..INTD */
    bool     bus_master;           /* 会做 DMA：command 的 Bus Master 位可写 */
    bool     msi;                  /* 有 MSI capability，Bus Master 位也随之可写 */
    /* MSI-X 的项数，0 表示没有 MSI-X。非 0 时 bars[msix_bar] 必须留空，
     * 由核心放 table 和 PBA；Bus Master 位也随之可写 */
    uint16_t msix_vectors;
    uint8_t  msix_bar;
    /* MSI-X 经 irqfd 注入，见文件头。没有内核 irqchip 时注册时被清掉 */
    bool     msix_irqfd;
    /* 可选。某一项的 irqfd 挂上或摘下之后调用，持 io_lock、不持 irq_lock。把 irqfd 交给
     * 内核后端直接写的设备据此重新查 pci_msix_irqfd */
    void (*msix_irqfd_changed)(struct pci_device *dev);
    /* 可选。guest 改了 command 的 Bus Master 位之后、整机复位关掉它之前调用，持 io_lock、不
     * 持 irq_lock。数据面不持 io_lock 的设备不能直接读 cfg，据此把自己的那份状态改过来，
     * 关掉时等正在进行的访问结束再返回 */
    void (*bus_master_changed)(struct pci_device *dev, bool on);
    struct pci_vcap *vcaps;        /* 生命周期同设备；没有时 nr_vcaps 为 0 */
    unsigned nr_vcaps;
    /* 配置空间访问的回调，可以为 NULL，见文件头。持 io_lock 调用，reg 和
     * size 已经检查过 */
    void (*cfg_read)(struct pci_device *dev, uint16_t reg, uint32_t size);
    void (*cfg_written)(struct pci_device *dev, uint16_t reg, uint32_t size);
    struct pci_bar bars[PCI_NUM_BARS];

    /* 以下由 PCI 核心维护 */
    struct pci_bus *bus;
    int      slot;
    uint8_t  cfg[PCI_CFG_SPACE_SIZE];
    uint8_t  wmask[PCI_CFG_SPACE_SIZE];
    /* 注册完成时的配置空间，也就是"固件交给 OS"时的样子（BAR 已分配、
     * decode 已打开），整机复位时拷回 cfg */
    uint8_t  cfg_power_on[PCI_CFG_SPACE_SIZE];
    struct ranked_lock irq_lock;   /* 见文件头“并发” */
    bool     irqfds_changed;       /* 持 irq_lock 期间有 irqfd 挂上或摘下 */
    bool     intx_level;           /* 设备内部的中断请求电平 */
    bool     dma_blocked_logged;   /* Bus Master 关闭时的 DMA 只记一次日志 */
    bool     msi_was_enabled;      /* 上次配置写之后的 MSI Enable，用来记切换 */
    uint64_t msi_sent;             /* 交给 KVM 的消息数（MSI 与 MSI-X 合计）：
                                    * KVM_SIGNAL_MSI 收下的，加上写进 irqfd 的 */
    uint64_t msi_irqfd_sent;       /* msi_sent 里写进 irqfd 的 */
    uint64_t msi_dropped;          /* 没有送达的消息数 */
    uint64_t msi_drop_addr;        /* 最近一次没送达的消息，日志节流用 */
    uint32_t msi_drop_data;
    uint64_t msi_drop_run;         /* 这个组合连续没送达的次数 */
    uint8_t  msi_cap;              /* capability 偏移，没有时为 0 */
    uint8_t  msix_cap;
    bool     msix_was_enabled;     /* 上次配置写之后的 MSI-X Enable，用来记切换 */
    bool     msix_bad_access_logged;   /* table/PBA 的非法访问只记一次 */
    struct pci_msix_entry msix_table[PCI_MSIX_MAX_VECTORS];
    uint64_t msix_pba;             /* 第 n 位是第 n 项的 pending 位 */
    struct pci_msix_irqfd msix_irqfds[PCI_MSIX_MAX_VECTORS];
};

/* 总线上的 IOMMU：设备发出的地址先经它翻译成 GPA。实现它的设备用 pci_set_iommu 登记，总线不
 * 知道映射从哪来。 */
struct pci_iommu {
    /* 设备 bdf 要访问 [addr, addr+len)，len 大于 0。允许时返回 true，*gpa 是 addr 对应的 GPA，
     * *run 是从 addr 起有多少字节在 guest 内存里连续，至少为 1、不超过 len，其余部分由调用方接
     * 着问。拒绝时返回 false，记录和报告由实现者负责 */
    bool (*translate)(struct pci_iommu *iommu, uint16_t bdf, uint64_t addr, uint64_t len,
                      bool write, uint64_t *gpa, uint64_t *run);
};

struct pci_bus {
    struct vmm_vm     *vm;
    struct pci_iommu  *iommu;         /* NULL：设备用的地址就是 GPA */
    struct pci_device *devs[PCI_MAX_SLOTS];
    struct pci_device  host_bridge;
    uint32_t           conf1_addr;    /* CONFIG_ADDRESS 当前值 */
    uint64_t           mmio_next;     /* BAR 分配游标 */
    uint32_t           io_next;
    struct ranked_lock intx_lock;
    uint32_t           intx_asserted;   /* 哪些 slot 的设备正驱动着它的 INTx 线，intx_lock */
    bool               intx_line[PCI_INTX_LINES];  /* 上次送给 KVM 的线电平，intx_lock */
};

/* 注册 conf1 两个端口，把 host bridge 放进 slot 0 */
int  pci_bus_init(struct pci_bus *bus, struct vmm_vm *vm);

/* 整机复位回调（reset.h），opaque 是 struct pci_bus *。配置空间回到
 * pci_register_device 完成时的内容，BAR decode 随之更新，INTx 全部撤销。
 * 在挂在总线上的设备自己的复位回调之前调用。 */
void pci_bus_reset(void *opaque);

/* 把设备放进下一个空 slot：生成配置空间，为每个 BAR 占一个 I/O 表项，
 * 分配地址并打开 decode。dev 的生命周期必须覆盖整个 VM 运行期。 */
int  pci_register_device(struct pci_bus *bus, struct pci_device *dev);

/* 设备在总线上的编号：bus 8 位、device 5 位、function 3 位。只有 bus 0，设备都是单功能的 */
static inline uint16_t pci_bdf(const struct pci_device *dev)
{
    return (uint16_t)(dev->slot << 3);
}

/* 编号 bdf 处的设备，没有就返回 NULL */
struct pci_device *pci_find_device(struct pci_bus *bus, uint16_t bdf);

/* 让 iommu 翻译这条总线上所有设备的 DMA，在 guest 开始运行之前调用。已经有一个时返回
 * VMM_ERR_INVAL：两个都管同一批设备的话，一个地址该按谁的映射翻译就没有定义 */
int  pci_set_iommu(struct pci_bus *bus, struct pci_iommu *iommu);

/* 配置空间访问。conf1 端口在内部调用它们，以后的 ECAM 也会用；单元测试
 * 直接驱动这两个函数。不存在的设备读回全 1（master abort），写被丢弃。
 * reg + size 必须落在同一个 dword 内，size 为 1/2/4。 */
uint32_t pci_cfg_read(struct pci_bus *bus, uint8_t busno, uint8_t devfn,
                      uint16_t reg, uint32_t size);
void     pci_cfg_write(struct pci_bus *bus, uint8_t busno, uint8_t devfn,
                       uint16_t reg, uint32_t size, uint32_t val);

/* 设备报告自己的中断请求电平。重复设置同一电平没有副作用。
 * 设备没有 INTx（intx_pin == 0）时调用是设备模型的 bug，只记日志。 */
void pci_set_irq(struct pci_device *dev, bool level);
void pci_set_irq_locked(struct pci_device *dev, bool level);    /* 持 irq_lock */

/* guest 是否打开了 MSI，持 io_lock 或 irq_lock 时调用。设备没有 MSI capability 时恒为 false。 */
bool pci_msi_enabled(const struct pci_device *dev);

/* 按当前的地址和数据发一条 MSI。只在 pci_msi_enabled 为真时调用；发不出去
 * 的原因见文件头，记日志、计入 msi_dropped，不返回错误：设备对一次丢掉的
 * 中断也做不了什么，它该做的状态更新照常做。 */
void pci_msi_notify(struct pci_device *dev);

/* guest 是否打开了 MSI-X，持 io_lock 或 irq_lock 时调用。设备没有 MSI-X 时恒为 false。 */
bool pci_msix_enabled(const struct pci_device *dev);

/* 第 n 项有中断要发：没被屏蔽就按它当前的地址和数据发一条，被屏蔽就置它
 * 的 pending 位，等屏蔽解除时补发（见文件头）。只在 pci_msix_enabled 为真
 * 时调用；n 越界或 MSI-X 没打开是设备模型的 bug，只记日志。 */
void pci_msix_notify(struct pci_device *dev, unsigned n);
void pci_msix_notify_locked(struct pci_device *dev, unsigned n);    /* 持 irq_lock */

/* 第 n 项此刻挂在 KVM 上的 irqfd，没挂上（MSI-X 关着、这一项被屏蔽、消息
 * 无效、没走 irqfd）返回 -1。写它一次就是按这一项当前的消息发一条，KVM 在
 * 写的那一刻注入，可以交给内核后端直接写；它摘下时核心调设备的
 * msix_irqfd_changed（见文件头） */
int  pci_msix_irqfd(const struct pci_device *dev, unsigned n);

/* 第 n 项对应的中断原因已经没有了（软件处理掉了），清它的 pending 位。
 * 没有 pending 时什么都不做。 */
void pci_msix_clear_pending(struct pci_device *dev, unsigned n);

/* monitor 的 info pci：每个设备的中断方式、消息计数，以及 MSI-X 各项的
 * irqfd 状态。调用方持 io_lock */
void pci_bus_report(struct pci_bus *bus, FILE *out);

struct monitor;
/* 注册 info pci（实现在 pci_monitor.c），命令在 I/O 线程上拿 io_lock 调
 * pci_bus_report */
int  pci_monitor_register(struct monitor *m, struct pci_bus *bus);

/* guest 是否允许设备发起总线访问（command 的 Bus Master 位）。下面的
 * pci_dma_* 自己会查；长期保存映射的设备（virtqueue 的三块环）每次动手前
 * 用它查一遍，因为映射时是开着的不代表现在还开着 */
bool pci_bus_master_enabled(const struct pci_device *dev);

/* 设备发起的 DMA。addr 是设备看到的地址：总线上有 IOMMU 时由它翻译，没有时就是 GPA。Bus Master
 * 关闭、IOMMU 拒绝或者翻译出来的 GPA 不是 RAM 都返回 VMM_ERR_GUEST。范围跨几页时可能前面的部分
 * 已经传完才遇到拒绝，和真实总线上一次传输半路中止一样。持 io_lock 调用，IOMMU 的映射靠它保护。 */
int  pci_dma_read(struct pci_device *dev, uint64_t addr, void *dst, size_t len);
int  pci_dma_write(struct pci_device *dev, uint64_t addr, const void *src,
                   size_t len);

/* 把 [addr, addr+len) 的开头部分映射成 host 指针，给设备直接读写（例如拼成 iovec 交给 preadv），
 * 省掉一次经中间缓冲的拷贝。*run 是这个指针后面有多少字节可用：设备看来连续的地址经 IOMMU 翻译
 * 之后可以散落在 guest 内存各处，所以它可能小于 len，调用方从 addr + *run 接着映射。write 说明设
 * 备是不是要往里写。检查同上，失败时返回 VMM_ERR_GUEST，*hva 和 *run 不变，原因记进日志。guest
 * 内存布局在 VM 运行期间不变，所以指针一直有效；但调用方只在处理这一次请求时使用，不把它保存下
 * 来，免得 guest 改写描述符或撤销映射之后设备还在按旧地址访问。 */
int  pci_dma_map(struct pci_device *dev, uint64_t addr, size_t len, bool write, void **hva,
                 size_t *run);

#endif /* PCI_PCI_H */
