/* tools/payload/virtio/lib.h — 裸 payload 里的 virtio-rng 驱动零件
 *
 * 这里的代码刻意不做任何检查、每一步都单独暴露：使用者要按错误的次序、用
 * 错误的内容去调它们。寄存器偏移和标志位取自 host 的 linux/virtio_pci.h、
 * linux/virtio_config.h（UAPI，只用其中的宏）。
 *
 * guest 物理内存的用法：
 *   16M..32M   SCRATCH：环、buffer、indirect table，设备可以随便写
 *   64M..      payload 自己的代码、栈、页表
 * payload 放在高处，是因为 fuzz 时设备会把环里的小整数当成地址，落点集中在
 * 低端内存，不能让它打到 payload 自己。
 */
#ifndef PAYLOAD_VIRTIO_LIB_H
#define PAYLOAD_VIRTIO_LIB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <linux/pci_regs.h>
#include <linux/virtio_config.h>
#include <linux/virtio_pci.h>

#define PAYLOAD_BASE  0x04000000u
#define PAYLOAD_END   0x04400000u
#define SCRATCH_BASE  0x01000000u
#define SCRATCH_SIZE  0x01000000u

#define QSIZE         64u              /* 设备的最大 Queue Size */
#define DESC_GPA      (SCRATCH_BASE + 0x0000u)
#define AVAIL_GPA     (SCRATCH_BASE + 0x1000u)
#define USED_GPA      (SCRATCH_BASE + 0x2000u)
#define TABLE_GPA     (SCRATCH_BASE + 0x4000u)   /* indirect table */
#define BUF_GPA       (SCRATCH_BASE + 0x100000u)

#define F_NEXT        1u
#define F_WRITE       2u
#define F_INDIRECT    4u

#define FEAT_INDIRECT   (1ull << 28)
#define FEAT_EVENT_IDX  (1ull << 29)
#define FEAT_VERSION_1  (1ull << 32)

#define S_INIT  (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER)

struct desc  { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct avail { uint16_t flags, idx, ring[]; };
struct used  { uint16_t flags, idx; struct { uint32_t id, len; } ring[]; };

#define DESC   ((volatile struct desc *)(uintptr_t)DESC_GPA)
#define AVAIL  ((volatile struct avail *)(uintptr_t)AVAIL_GPA)
#define USED   ((volatile struct used *)(uintptr_t)USED_GPA)

/* payload 所在那块 RAM 的结尾，启动时从 E820 读出。要构造 RAM 之外的地址就用
 * 它，写成常量的话，换一个 --mem 这些地址就成了合法内存 */
extern uint64_t ram_end;

/* 设备在哪里，由 vdev_probe 填 */
struct vdev {
    uint8_t   slot;
    uint8_t   window;       /* PCI 配置访问窗口 capability 的偏移 */
    uint8_t   msix;         /* MSI-X capability 的偏移 */
    uintptr_t bar0, bar1;
    uintptr_t common, isr, device, notify;
    uint32_t  notify_mult, notify_len;
};
extern struct vdev V;

/* 端口、MMIO、内存 */
void     outb(uint16_t port, uint8_t v);
uint8_t  inb(uint16_t port);
uint32_t mmio_read(uintptr_t a, unsigned size);
void     mmio_write(uintptr_t a, unsigned size, uint32_t v);
void    *memset(void *d, int c, size_t n);
void    *memcpy(void *d, const void *s, size_t n);

/* %s %u %x（都按 64 位取参数，数字前强制转换），够用就行 */
void     say(const char *fmt, ...);
void     payload_exit(uint8_t code) __attribute__((noreturn));

/* 配置空间，经 conf1 端口 */
uint32_t cfg_read(unsigned reg, unsigned size);
void     cfg_write(unsigned reg, unsigned size, uint32_t v);

/* common configuration 的寄存器，off 是 VIRTIO_PCI_COMMON_* */
#define CR1(off)     ((uint8_t)mmio_read(V.common + (off), 1))
#define CR2(off)     ((uint16_t)mmio_read(V.common + (off), 2))
#define CR4(off)     mmio_read(V.common + (off), 4)
#define CW1(off, v)  mmio_write(V.common + (off), 1, (v))
#define CW2(off, v)  mmio_write(V.common + (off), 2, (v))
#define CW4(off, v)  mmio_write(V.common + (off), 4, (v))

bool    vdev_probe(void);
uint8_t status(void);
void    set_status(uint8_t s);
void    dev_reset(void);                    /* 写 0 并等读回 0 */
/* dev_reset 之前先让寄存器可访问、关掉 MSI-X：前面改坏过配置空间时用 */
void    dev_reset_all(void);
void    write_features(uint64_t f);
void    queue_addrs(uint64_t d, uint64_t a, uint64_t u);
void    kick(void);

/* 走完协商和队列设置，停在 DRIVER_OK 之前。环清零 */
void    dev_setup(uint64_t features);
/* dev_setup 再加 DRIVER_OK */
void    dev_start(uint64_t features);

void    put_desc(unsigned i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next);
/* 把 head 放进 avail ring 并推进 idx，不 kick */
void    make_avail(uint16_t head);

/* 轮询直到 cond 成立，每轮一次会退到用户态的端口读，最多 POLLS 轮。上限只
 * 兜住设备永远不回应，正常情况下几轮就成立 */
#define POLLS 2000000u
#define POLL_UNTIL(cond)                                                      \
    ({ unsigned n_ = 0; bool ok_;                                             \
       while (!(ok_ = (cond)) && n_++ < POLLS) (void)inb(0x3FD);              \
       ok_; })

/* 复位、重新初始化、要一次 64 字节随机数，检查 used 条目和 buffer。失败时
 * 打印原因 */
bool    roundtrip(void);

/* 使用者实现；参数是内核命令行 */
void    payload_main(const char *cmdline);

#endif
