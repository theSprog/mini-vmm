/* include/memory.h — guest 物理内存管理与 GPA→HVA 转换
 *
 * 这是整个 VMM 里最容易埋雷的模块之一：DMA 描述符、virtqueue 里所有
 * 地址都是 guest 自己填的 GPA，如果转换函数不做长度校验，
 * 一个恶意/错乱的 guest 就能让 VMM 进程段错误。所以从一开始
 * 就把边界检查做进接口签名里（gpa_to_hva 强制要求传 len）。
 */
#ifndef VMM_MEMORY_H
#define VMM_MEMORY_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct mem_blocks;
struct mem_listener;
struct vmm_vm;

#define VMM_MEM_MAX_SLOTS 8

/* guest 物理地址布局。
 *
 *   [0, low)                 RAM，slot 0，low = min(ram_size, 3GiB)
 *   [3GiB, 4GiB)             32 位 MMIO hole：32 位 PCI BAR、板上 MMIO 设备、
 *                            IOAPIC 0xfec00000、LAPIC 0xfee00000 都在这里
 *   [4GiB, 4GiB + 剩余部分)  RAM，slot 1，只在 ram_size > 3GiB 时存在
 *
 * hole 必须在 4GiB 以下，因为只有 32 位地址能力的设备 BAR 和固定的平台设备
 * 地址都在这一段；留 1GiB 是为了给 pci-bus 的 BAR 和 pcie-ecam 的 256MiB
 * 配置空间窗口都留出余量。hole 在 E820 里不出现：Linux 的
 * e820_search_gap() 把 4GiB 以下最大的未描述空隙交给 PCI 分配 BAR，
 * 标成 reserved 反而会让它找不到这段空间。 */
#define VMM_MEM_HOLE_START  0xC0000000ULL

/* hole 里紧挨 IOAPIC 下面的 1MiB 给不在 PCI 上、地址由 VMM 分配的 MMIO
 * 设备（例如 virtio-mmio）。它们不能落在 PCI 窗口里：guest 内核会在窗口里
 * 给 BAR 重新分配地址，可能压到它们身上 */
#define VMM_BOARD_MMIO_START 0xFEB00000ULL
#define VMM_BOARD_MMIO_END   0xFEC00000ULL     /* 不含 */
#define VMM_MEM_HIGH_START  0x100000000ULL

/* 一个 slot 对应一次 KVM_SET_USER_MEMORY_REGION。 */
struct vmm_mem_slot {
    uint32_t slot;      /* KVM slot 号，全 VM 唯一 */
    uint64_t gpa;       /* guest 物理起始地址 */
    uint64_t size;      /* 字节，须页对齐 */
    void    *hva;       /* host 侧 mmap 得到的用户态虚拟地址 */
    uint32_t flags;     /* KVM_MEM_LOG_DIRTY_PAGES / KVM_MEM_READONLY */
    bool     mmap_owned;/* 是否由本模块 mmap，决定 destroy 时要不要 munmap */
    /* 承载这段内存的文件和它在文件里的偏移，把内存交给别的进程时用；fd 为 -1
     * 表示没有文件，别的进程看不到这段内存 */
    int      fd;
    uint64_t fd_offset;
    bool     fd_owned;  /* fd 只属于这个 slot，destroy 时关掉 */
    struct mem_blocks *blocks;  /* 非 NULL 时可以按块插拔，见 mem_plug.h */
    bool     ram;       /* guest RAM，进 E820；false 是设备提供的内存，由设备的驱动发现 */
    bool     used;
};

struct vmm_mem {
    struct vmm_mem_slot slots[VMM_MEM_MAX_SLOTS];
    uint32_t            nr_slots;
    uint64_t            ram_size;   /* 所有 RAM slot 之和 */
    int                 ram_fd;     /* 承载全部 guest RAM 的文件，-1 表示匿名内存 */
    const char         *shared_with;/* 见 mem_share_layout，NULL 表示还没有 */
    const char         *discarder;  /* 见 mem_allow_discard */
    const char         *pinned_by;  /* 见 mem_forbid_discard */
    struct mem_listener *listeners; /* 见 mem_plug.h */
};

/* 按 vm->cfg.mem_backend 分配 ram_size 字节，按上面的布局注册成一个或两个
 * RAM slot。两个 slot 共用同一次 mmap，HVA 上连续，GPA 上被 hole 隔开。 */
int  mem_init(struct vmm_vm *vm, uint64_t ram_size);
void mem_destroy(struct vmm_vm *vm);

/* 注册一块已有的 host 内存为 guest 物理内存。hva 须页对齐。
 * mmap_owned=false 表示内存由调用方管理（如后面 VFIO 的 BAR 映射）。 */
int  mem_add_region(struct vmm_vm *vm, uint64_t gpa, uint64_t size,
                    void *hva, uint32_t flags, bool mmap_owned);

/* 把映射在 hva 处的整个文件 fd 注册成设备内存。成功后映射归本模块，mem_destroy
 * 时解除；fd 仍归调用方，要活到最后一个设备挂载完 */
int  mem_add_file(struct vmm_vm *vm, uint64_t gpa, uint64_t size, void *hva, int fd);

/* 设备内存放在哪里：高于所有已有 slot 和 4GiB，按 1GiB 对齐。这里 guest 不会有
 * 别的东西：E820 没有描述它，PCI 的 BAR 只在 32 位窗口里；1GiB 对齐让两级页表
 * 都能用最大的页 */
uint64_t mem_free_gpa(struct vmm_vm *vm);

/* 查 slot；找不到返回 NULL */
struct vmm_mem_slot *mem_find_slot(struct vmm_vm *vm, uint64_t gpa);

/* 起始 GPA >= gpa 的 slot 里起点最低的一个，没有返回 NULL。按 GPA 升序遍历：
 *   for (s = mem_next_slot(vm, 0); s; s = mem_next_slot(vm, s->gpa + s->size))
 * 前者遍历全部内存，后者只有 RAM。告诉 guest“哪些内存归你分配”时用后者；让设备
 * 能访问 guest 内存时用前者，因为设备内存在 guest 里也可以是 DMA 的目标 */
const struct vmm_mem_slot *mem_next_slot(struct vmm_vm *vm, uint64_t gpa);
const struct vmm_mem_slot *mem_next_ram_slot(struct vmm_vm *vm, uint64_t gpa);

/* 遍历 slot 并把结果交给 VMM 以外的处理方（内核或别的进程）之前调用，who 出现在错
 * 误信息里，要一直有效。那份拷贝不会跟着更新，之后新增的 slot 对方看不到，guest
 * 让它访问时才以难懂的方式失败，所以从这时起 mem_add_region 拒绝新的 slot */
void mem_share_layout(struct vmm_vm *vm, const char *who);

/* 运行中把 guest 不用的 RAM 还给 host。
 *
 * GPA 到 HVA 的映射不变，只是背后没有页了：KVM 经 MMU notifier 撤掉 guest 页表里的对
 * 应项，之后谁再碰到（guest、本进程、映射同一个文件的别的进程），host 都重新分配一
 * 个清零的页。所以使用者只需要确认 guest 不在乎内容，不必协调“拿回去”。
 *
 * 前提是所有的访问都经过页表。把页钉住再交给设备做 DMA 的一方（VFIO、vhost-vdpa）不
 * 是这样：页还回去之后，设备仍然读写被钉住的旧页，guest 看到的是新页，数据从此分成两
 * 份。这两种使用者因此互相排斥，各自在启动时声明，后来的一方得到错误，who 要一直有效 */
int  mem_allow_discard(struct vmm_vm *vm, const char *who);
int  mem_forbid_discard(struct vmm_vm *vm, const char *who);

/* 还掉完整落在 [gpa, gpa+len) 里的页，两头不满一页的部分保留。范围不在一个 RAM slot 或者
 * 插上的块里时返回 VMM_ERR_GUEST：别的设备内存背后是用户的文件，不能清掉。调用过
 * mem_allow_discard 才能用 */
int  mem_discard(struct vmm_vm *vm, uint64_t gpa, uint64_t len);

/* 还掉 s 里的 [gpa, gpa+len)，按页对齐。调用方自己确认了没有人钉着它们 */
int  mem_release(struct vmm_vm *vm, const struct vmm_mem_slot *s, uint64_t gpa, uint64_t len);

/* gpa_to_hva 的结果。拒绝的原因分开报，是因为它们指向不同的 bug：
 * WRAP 几乎总是 guest 填了垃圾地址，CROSSES_SLOT 是调用方该拆分却没拆，
 * PAST_END 是长度算错或者访问了 hole。 */
enum gpa_status {
    GPA_OK = 0,
    GPA_ERR_ZERO_LEN,       /* len == 0 */
    GPA_ERR_WRAP,           /* 结束地址 gpa + len >= 2^64，64 位表示不了 */
    GPA_ERR_UNMAPPED,       /* gpa 不在任何 slot 里 */
    GPA_ERR_CROSSES_SLOT,   /* 从一个 slot 延伸进紧邻的另一个 slot */
    GPA_ERR_PAST_END,       /* 从 slot 延伸到没有 slot 的地址 */
    GPA_ERR_UNPLUGGED,      /* 碰到可插拔的 slot 里没有插上的块 */
};

const char *gpa_status_str(enum gpa_status st);

/* 核心转换函数。
 * 保证 [gpa, gpa+len) 完整落在同一个 slot 内才返回 GPA_OK 并写 *hva，
 * 否则返回拒绝原因、*hva 不动。len 必须 > 0。跨 slot 的访问一律非法：
 * 相邻 slot 在 GPA 上相接不代表 HVA 上相接，需要跨 slot 的调用方自己拆分。
 * 返回值不是指针，是为了让调用方拿到失败原因并写进日志。 */
enum gpa_status gpa_to_hva(struct vmm_vm *vm, uint64_t gpa, uint64_t len,
                           void **hva);

/* 带边界检查的读写，内部走 gpa_to_hva，失败时日志里带上原因 */
int  mem_read(struct vmm_vm *vm, uint64_t gpa, void *dst, size_t len);
int  mem_write(struct vmm_vm *vm, uint64_t gpa, const void *src, size_t len);

/* 把文件整个读进 GPA 处；out_len 可为 NULL。裸 payload 模式用来载入 payload.bin */
int  mem_load_file(struct vmm_vm *vm, uint64_t gpa, const char *path,
                   size_t *out_len);

/* 调试：hexdump 一段 guest 物理内存到 stderr。验证长模式 payload 写入的 0x500000 用 */
void mem_hexdump(struct vmm_vm *vm, uint64_t gpa, size_t len);

#endif /* VMM_MEMORY_H */
