/* include/lock.h — 带层级、能让出的锁
 *
 * VMM 里会嵌套持有的锁都用这个类型。每把锁在初始化时声明自己在哪一层，
 * lock_take 检查：线程只能拿比手上所有锁都更内层的锁，否则打印两把锁的名字
 * 并 abort。死锁要两个线程恰好交错才发生，违反顺序则每次执行到那里都会被
 * 发现，所以检查一直开着，不分测试版和正式版；它只读写线程自己的数组，和锁
 * 本身以及持锁期间的系统调用相比可以忽略。
 *
 * 层级从外到内见 enum lock_rank。不在表里的锁（evl 的 table_lock、vCPU 的
 * work_lock 等）持有期间不拿任何别的锁，放在哪一层都不会构成环。
 *
 * 让出：pthread_mutex 不保证先来先得，线程放锁后马上再拿，通常能抢在正被
 * futex 唤醒的等待者前面。I/O 线程分批处理请求时正是这种用法，批与批之间放了
 * 锁，等着访问设备寄存器的 vCPU 仍然拿不到；guest 的另一个 vCPU 不停补请求，
 * 这个等待就没有上限。所以分批的回调在还有剩余工作时调 lock_yield：如果有人
 * 在等，就睡到至少一个等待者用过锁为止。没有换成先来先得的锁，理由是那样每次
 * 争用都必然切换线程，多个 vCPU 同时访问设备时最慢的路径会成为常态；而长时间
 * 反复持锁的只有分批的回调。
 */
#ifndef VMM_LOCK_H
#define VMM_LOCK_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/* 一个设备最多有这么多组队列，每组一把锁 */
#define LOCK_QUEUE_GROUPS 32

enum lock_rank {
    LOCK_VM = 1,        /* vm->io_lock：设备寄存器、PCI 配置、复位等控制操作 */
    /* virtio 设备的第 i 组队列在 LOCK_QUEUE + i，所以一个设备的各组只能按次序拿，两个
     * 设备的组不能同时持有 */
    LOCK_QUEUE,
    LOCK_SERIAL = LOCK_QUEUE + LOCK_QUEUE_GROUPS,        /* 一个 16550 */
    LOCK_DEV_IRQ,       /* 一个设备的中断状态：ISR、MSI-X table、pending */
    LOCK_INTX,          /* PCI 总线上几个设备共用的 INTx 线 */
    LOCK_IRQCHIP,       /* 用户态的 PIC、IOAPIC、PIT */
    LOCK_GSI,           /* KVM GSI 路由表 */
    LOCK_RANKS
};

struct ranked_lock {
    pthread_mutex_t mutex;
    int             rank;
    const char     *name;
    atomic_uint     waiting;    /* 正在拿、还没拿到的线程数 */
    /* 以下由 mutex 保护 */
    uint64_t        served;     /* 放锁的次数 */
    unsigned        yielding;   /* 睡在 lock_yield 里的线程数 */
    pthread_cond_t  served_cond;
};

/* name 用于报告，要一直有效 */
void lock_init(struct ranked_lock *l, int rank, const char *name);
void lock_destroy(struct ranked_lock *l);

void lock_take(struct ranked_lock *l);
void lock_release(struct ranked_lock *l);

/* 调用者持有 l。可能临时放开它，返回时重新持有，所以之前读到的、由它保护的状态
 * 全部作废。这期间手上的其他锁不会放开，所以只在 l 是唯一持有的锁时调用 */
void lock_yield(struct ranked_lock *l);

/* 本线程是否持有 l */
bool lock_held(const struct ranked_lock *l);

#endif
