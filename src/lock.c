/* src/lock.c — 语义见 include/lock.h */
#include <stdlib.h>

#include "vmm.h"
#include "lock.h"

/* 够持有每一层各一把 */
#define MAX_HELD  8

/* 本线程持有的锁，按拿的先后，因而层级递增，最后一项最内层 */
static _Thread_local struct ranked_lock *t_held[MAX_HELD];
static _Thread_local unsigned t_nr_held;

void lock_init(struct ranked_lock *l, int rank, const char *name)
{
    pthread_mutex_init(&l->mutex, NULL);
    pthread_cond_init(&l->served_cond, NULL);
    l->rank = rank;
    l->name = name;
    atomic_init(&l->waiting, 0);
    l->served   = 0;
    l->yielding = 0;
}

void lock_destroy(struct ranked_lock *l)
{
    pthread_cond_destroy(&l->served_cond);
    pthread_mutex_destroy(&l->mutex);
}

static void check_order(const struct ranked_lock *l)
{
    const struct ranked_lock *top = t_nr_held ? t_held[t_nr_held - 1] : NULL;

    if (top && l->rank <= top->rank) {
        vmm_err("lock order violation: taking %s (rank %d) while holding %s (rank %d)",
                l->name, l->rank, top->name, top->rank);
        abort();
    }
    if (t_nr_held == MAX_HELD) {
        vmm_err("lock: %u locks held while taking %s", t_nr_held, l->name);
        abort();
    }
}

void lock_take(struct ranked_lock *l)
{
    check_order(l);
    atomic_fetch_add(&l->waiting, 1);
    pthread_mutex_lock(&l->mutex);
    atomic_fetch_sub(&l->waiting, 1);
    t_held[t_nr_held++] = l;
}

/* 放锁的次序不影响死锁，不要求和拿的次序相反 */
static void forget(struct ranked_lock *l)
{
    unsigned i = t_nr_held;

    while (i && t_held[i - 1] != l)
        i--;
    if (i == 0) {
        vmm_err("lock: releasing %s, which this thread does not hold", l->name);
        abort();
    }
    for (; i < t_nr_held; i++)
        t_held[i - 1] = t_held[i];
    t_nr_held--;
}

void lock_release(struct ranked_lock *l)
{
    forget(l);
    l->served++;
    if (l->yielding)
        pthread_cond_broadcast(&l->served_cond);
    pthread_mutex_unlock(&l->mutex);
}

void lock_yield(struct ranked_lock *l)
{
    uint64_t seen = l->served;

    /* waiting 不为 0，就有线程已经登记、正要拿或正在等这把锁。它拿到之后不是放锁，
     * 就是自己也调 lock_yield；后者只有还有别人登记时才睡，这样推下去，登记的线程里
     * 总有一个会放锁，所以下面的等待必然结束 */
    if (atomic_load(&l->waiting) == 0)
        return;
    l->yielding++;
    while (l->served == seen)
        pthread_cond_wait(&l->served_cond, &l->mutex);
    l->yielding--;
}

bool lock_held(const struct ranked_lock *l)
{
    unsigned i;

    for (i = 0; i < t_nr_held; i++)
        if (t_held[i] == l)
            return true;
    return false;
}
