/* include/mem_plug.h — 运行中按块插拔的 guest 内存
 *
 * 可插拔的区域是一个普通的 slot（memory.h），启动时占好整段 GPA 和 HVA，但是一页 host 内存
 * 都没有。之后以块为单位插上或者拔出：
 *
 *   插上   guest 可以使用这一块。host 页仍是 guest 碰到时才分配，除非内存后端要求事先准备
 *          好（prealloc、hugetlb、lock），那时分配不到就插不上
 *   拔出   内容丢弃，页还给 host
 *
 * 布局因此仍然是启动时定死的：KVM 的 memslot、vhost-user 后端 mmap 的文件都不必改。随插拔
 * 变化的只有“哪些块可以用”，gpa_to_hva 只承认插上的块。
 *
 * 自己记着一份“guest 内存在哪”的内核后端必须跟着变，登记一个 mem_listener：
 *   - vhost-vdpa 映射时把页钉住。拔出的块不先解除映射，页就还不掉；guest 重新插上这一块
 *     之后，设备读写的仍是原来的页，和 guest 看到的不是同一份内存。
 *   - vhost 的内存表按 HVA 访问，不钉住页。留着拔出的块，guest 仍能让 vhost 写进去，已经还
 *     掉的内存又被分配出来。
 * 所以顺序固定：插上时先改状态再通知；拔出时先改状态、通知，等所有监听者都放手之后才还页。
 *
 * 限制：guest 的 CPU 访问没有插上的块不会被拦住，只会得到新分配的零页，多占 host 内存。要拦
 * 住得让 memslot 跟着块增减，而改 memslot 会让别的 vCPU 短暂看不到相邻的内存。本进程里正在
 * 执行的设备请求也是这样：驱动把它的 buffer 所在的块拔出时，它照常写完。HVA 一直有效，
 * 所以两种情况都不会访问到别的内存。
 *
 * mem_plug_add 和 mem_add_listener 在启动时调用。之后改动插拔状态要持 vm->io_lock；
 * mem_plug_run（也就是 gpa_to_hva）和 mem_next_range 在任意线程上都可以调用。
 */
#ifndef VMM_MEM_PLUG_H
#define VMM_MEM_PLUG_H

#include <stdbool.h>
#include <stdint.h>

#include "memory.h"

/* 小于它的块凑不成一个 host 大页，插拔也不省内存 */
#define MEM_BLOCK_MIN (2ULL << 20)

struct mem_blocks {
    uint64_t block_size;            /* 2 的幂 */
    uint64_t plugged_size;          /* 字节 */
    bool     plugged[];
};

struct mem_listener {
    /* [gpa, gpa+len) 按 block 一块块地插上或拔出了。插上时返回 VMM_OK 以外的值表示后端收
     * 不下，这次插上作废；拔出时必须放手，返回值不看 */
    int  (*changed)(void *opaque, uint64_t gpa, uint64_t len, uint64_t block, bool plugged);
    void                *opaque;
    struct mem_listener *next;
};

/* 在 gpa 处加一段 size 字节、全部没有插上的内存，按 --mem-backend 的种类分配。gpa 和 size
 * 是 block_size 的整数倍，block_size 是不小于 MEM_BLOCK_MIN 的 2 的幂。失败时已记日志 */
int  mem_plug_add(struct vmm_vm *vm, uint64_t gpa, uint64_t size, uint64_t block_size);

/* 插上 [gpa, gpa+len)，它在一个可插拔的区域里，按块对齐，全都没有插上。返回 VMM_ERR_NOMEM
 * 表示 host 内存不够或者某个后端收不下，状态不变 */
int  mem_plug(struct vmm_vm *vm, uint64_t gpa, uint64_t len);

/* 拔出 [gpa, gpa+len) 里插着的块。要求同上，但是可以有没插上的 */
void mem_unplug(struct vmm_vm *vm, uint64_t gpa, uint64_t len);

/* l 由调用方保管，一直有效。已经插上的内存用 mem_next_range 取，不会补发 */
void mem_add_listener(struct vmm_vm *vm, struct mem_listener *l);

/* 一段此刻可以访问的内存 */
struct mem_range {
    uint64_t gpa, len;
    void    *hva;
    uint64_t block;                 /* 将来按这么大一块拔出；0 表示一直都在 */
};

/* 从 gpa 开始往后找第一段，没有时返回 false。遍历全部内存：
 *   for (gpa = 0; mem_next_range(vm, gpa, &r); gpa = r.gpa + r.len) */
bool mem_next_range(struct vmm_vm *vm, uint64_t gpa, struct mem_range *r);

/* s 里从 gpa 开始、插拔状态和它相同的一段有多长，最多 max 字节 */
uint64_t mem_plug_run(const struct vmm_mem_slot *s, uint64_t gpa, uint64_t max, bool *plugged);

#endif /* VMM_MEM_PLUG_H */
