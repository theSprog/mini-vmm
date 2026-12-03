/* src/io_lock.c — 语义见 include/io_lock.h */
#include "vmm.h"
#include "io_lock.h"

void io_lock_init(struct vmm_vm *vm)
{
    pthread_mutex_init(&vm->io_lock, NULL);
    pthread_cond_init(&vm->io_served_cond, NULL);
}

void io_lock_vcpu(struct vmm_vm *vm)
{
    atomic_fetch_add(&vm->io_waiting, 1);
    pthread_mutex_lock(&vm->io_lock);
    atomic_fetch_sub(&vm->io_waiting, 1);
}

void io_unlock_vcpu(struct vmm_vm *vm)
{
    vm->io_served++;
    if (vm->io_yielding)
        pthread_cond_signal(&vm->io_served_cond);
    pthread_mutex_unlock(&vm->io_lock);
}

void io_lock_yield(struct vmm_vm *vm)
{
    uint64_t seen = vm->io_served;

    /* 计数不为 0，就有 vCPU 线程已经登记、正要拿或正在等这把锁，它一定会走到
     * io_unlock_vcpu，所以下面的等待必然结束 */
    if (atomic_load(&vm->io_waiting) == 0)
        return;
    vm->io_yielding = true;
    while (vm->io_served == seen)
        pthread_cond_wait(&vm->io_served_cond, &vm->io_lock);
    vm->io_yielding = false;
}
