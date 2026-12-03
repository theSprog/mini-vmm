/* include/io_lock.h — vm->io_lock 在 vCPU 线程和 I/O 线程之间的交接
 *
 * io_lock 是普通的 pthread_mutex，不保证先来先得：线程放锁后马上再拿，通常
 * 能抢在正被 futex 唤醒的等待者前面。I/O 线程的回调分批处理请求时正是这种
 * 用法，批与批之间放了锁，等着访问设备寄存器的 vCPU 仍然拿不到；guest 的
 * 另一个 vCPU 不停补请求，这个等待就没有上限。
 *
 * 所以分批的回调在还有剩余工作时调 io_lock_yield：如果有 vCPU 在等，就睡到
 * 至少一个 vCPU 用过锁为止。没有换成先来先得的锁，理由是那样每次争用都必然
 * 切换线程，多个 vCPU 同时访问设备时最慢的路径会成为常态；而长时间反复持锁
 * 的只有 I/O 线程的回调。
 *
 * 只有 exit 分发路径用 io_lock_vcpu / io_unlock_vcpu；别处照旧直接对 io_lock
 * 加解锁，它们不参与让出。
 */
#ifndef VMM_IO_LOCK_H
#define VMM_IO_LOCK_H

struct vmm_vm;

void io_lock_init(struct vmm_vm *vm);

void io_lock_vcpu(struct vmm_vm *vm);
void io_unlock_vcpu(struct vmm_vm *vm);

/* 只在 I/O 线程上、持有 io_lock 时调用。可能临时放开锁，返回时重新持有，
 * 所以调用者之前读到的设备状态全部作废 */
void io_lock_yield(struct vmm_vm *vm);

#endif
