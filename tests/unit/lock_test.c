/* tests/unit/lock_test.c — 锁的层级检查和让出（include/lock.h）
 *
 * 层级：违反顺序时 abort，所以那些用例在子进程里跑，看它是不是死于 SIGABRT、
 * 报告里有没有两把锁的名字。
 *
 * 让出：判据不用时间。等对方“登记了要拿锁”（waiting 不为 0）之后才让出，返回时
 * 检查它用过锁没有；没有让出的话它不可能用过，因为锁一直在本线程手里。
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "vmm.h"
#include "lock.h"
#include "harness.h"

int vmm_log_level = 0;
/* 子进程的报告经管道送回来 */
static int g_log_fd = -1;
void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    int n;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_log_fd >= 0 && write(g_log_fd, buf, (size_t)n) != n)
        _exit(1);
}

static struct ranked_lock g_vm, g_irq, g_irq2, g_gsi;

/* 在子进程里跑 fn，要求它 abort 并且报告里有 want */
static void expect_abort(void (*fn)(void), const char *want)
{
    char report[512];
    int p[2], status;
    size_t n = 0;
    ssize_t r;
    pid_t pid;

    CHECK(pipe(p) == 0, "pipe");
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        close(p[0]);
        g_log_fd = p[1];
        signal(SIGABRT, SIG_DFL);
        signal(SIGALRM, SIG_DFL);
        alarm(5);       /* 检查失效时 fn 会死锁；alarm 不从父进程继承 */
        fn();
        _exit(0);
    }
    close(p[1]);
    while ((r = read(p[0], report + n, sizeof(report) - 1 - n)) > 0)
        n += (size_t)r;
    report[n] = 0;
    close(p[0]);
    CHECK(waitpid(pid, &status, 0) == pid, "waitpid");
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, "aborts (status 0x%x)", status);
    CHECK(strstr(report, want) != NULL, "report has \"%s\": %s", want, report);
}

static void inner_then_outer(void) { lock_take(&g_irq); lock_take(&g_vm); }
static void same_rank(void)        { lock_take(&g_irq); lock_take(&g_irq2); }
static void twice(void)            { lock_take(&g_irq); lock_take(&g_irq); }
static void release_unheld(void)   { lock_release(&g_irq); }

/* 外层的锁先放掉，里面的还在手上：这时再拿外层的仍然违反顺序 */
static void outer_again(void)
{
    lock_take(&g_vm);
    lock_take(&g_irq);
    lock_release(&g_vm);
    lock_take(&g_vm);
}

static void case_order(void)
{
    T_CASE("locks are taken from the outside in");
    lock_take(&g_vm);
    lock_take(&g_irq);
    lock_take(&g_gsi);
    CHECK(lock_held(&g_vm) && lock_held(&g_irq) && lock_held(&g_gsi), "all three are held");
    lock_release(&g_irq);               /* 放的次序任意 */
    CHECK(lock_held(&g_vm) && !lock_held(&g_irq) && lock_held(&g_gsi), "only one was released");
    lock_release(&g_gsi);
    lock_take(&g_irq);
    lock_release(&g_irq);
    lock_release(&g_vm);
    CHECK(!lock_held(&g_vm), "nothing is held at the end");

    T_CASE("an outer lock while holding an inner one is reported");
    expect_abort(inner_then_outer, "taking vm (rank 1) while holding irq");
    expect_abort(outer_again, "taking vm (rank 1) while holding irq");

    T_CASE("two locks of the same rank are reported");
    expect_abort(same_rank, "taking irq2");
    expect_abort(twice, "taking irq");

    T_CASE("releasing a lock that is not held is reported");
    expect_abort(release_unheld, "releasing irq, which this thread does not hold");
}

static void *held_elsewhere(void *arg)
{
    *(bool *)arg = lock_held(&g_vm);
    /* 顺序按线程检查：别的线程持有 g_gsi 不妨碍这里拿外层的 g_irq */
    lock_take(&g_irq);
    lock_release(&g_irq);
    return NULL;
}

static void case_per_thread(void)
{
    pthread_t t;
    bool held = true;

    T_CASE("ownership is tracked per thread");
    lock_take(&g_vm);
    lock_take(&g_gsi);
    pthread_create(&t, NULL, held_elsewhere, &held);
    pthread_join(t, NULL);
    CHECK(!held, "a lock held by another thread is not held by this one");
    lock_release(&g_gsi);
    lock_release(&g_vm);
}

/* ------------------------------------------------------------------ */
/* 让出                                                                */
/* ------------------------------------------------------------------ */

static unsigned g_used;         /* g_vm 保护 */

static void *use_once(void *arg)
{
    (void)arg;
    lock_take(&g_vm);
    g_used++;
    lock_release(&g_vm);
    return NULL;
}

static void wait_for_waiters(unsigned n)
{
    while (atomic_load(&g_vm.waiting) != n)
        sched_yield();
}

static void case_yield(void)
{
    pthread_t t;

    T_CASE("lock_yield returns at once when nobody waits");
    lock_take(&g_vm);
    lock_yield(&g_vm);
    CHECK(lock_held(&g_vm), "the lock is still held");

    T_CASE("lock_yield hands the lock to a waiting thread");
    g_used = 0;
    pthread_create(&t, NULL, use_once, NULL);
    wait_for_waiters(1);
    CHECK_U64(g_used, 0, "the lock is still held here");
    lock_yield(&g_vm);
    CHECK_U64(g_used, 1, "the waiter used the lock during the yield");
    CHECK(lock_held(&g_vm), "the lock is held again");
    lock_release(&g_vm);
    pthread_join(t, NULL);
    CHECK_U64(atomic_load(&g_vm.waiting), 0, "no waiter left");
}

/* 拿到锁之后自己也让出，像两个分批处理请求的 I/O 线程共用一把锁 */
static void *yield_once(void *arg)
{
    (void)arg;
    lock_take(&g_vm);
    lock_yield(&g_vm);
    g_used++;
    lock_release(&g_vm);
    return NULL;
}

static void case_two_yielders(void)
{
    pthread_t a, b;

    T_CASE("two yielding threads are both woken");
    lock_take(&g_vm);
    g_used = 0;
    pthread_create(&a, NULL, yield_once, NULL);
    pthread_create(&b, NULL, yield_once, NULL);
    wait_for_waiters(2);
    lock_yield(&g_vm);
    CHECK(g_used >= 1, "at least one of them used the lock");
    lock_release(&g_vm);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    CHECK_U64(g_used, 2, "both finished");
    CHECK_U64(g_vm.yielding, 0, "nobody is left yielding");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(10);
    lock_init(&g_vm, LOCK_VM, "vm");
    lock_init(&g_irq, LOCK_DEV_IRQ, "irq");
    lock_init(&g_irq2, LOCK_DEV_IRQ, "irq2");
    lock_init(&g_gsi, LOCK_GSI, "gsi");
    case_order();
    case_per_thread();
    case_yield();
    case_two_yielders();
    return T_SUMMARY();
}
