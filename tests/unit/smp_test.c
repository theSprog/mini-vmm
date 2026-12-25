/* tests/unit/smp_test.c — vCPU 线程的停机：不给已经结束的线程发信号
 *
 * 链接真实的 smp.c，vCPU 的运行循环是替身：1 号马上返回（整机因此停下），其余等到
 * should_stop。判据来自 POSIX pthread_join：join 返回之后这个线程号就失效，再传给
 * pthread_kill 是未定义行为（glibc 会访问已经释放的线程栈）。
 *
 * 出错的窗口很短：一个 vCPU 线程看到目标线程还在，正要发信号，目标线程这时结束并被 join。
 * pthread_kill 的替身把第一次发信号的窗口撑开：先等目标线程被 join，再判断还能不能发。踢人
 * 的一方按约定挡住了目标线程结束时，这个等待等不到，到时限才继续，所以时限只影响测试的耗
 * 时。只撑开第一次，因为每个线程结束之前自己也要踢一遍别人，都等的话目标线程在时限内结束
 * 不了。
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vmm.h"
#include "smp.h"
#include "arch/arch.h"
#include "gdb/gdbstub.h"
#include "harness.h"

#define NR_VCPUS   4
#define WINDOW_MS  300

int vmm_log_level = -1;
void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{ (void)level; (void)file; (void)line; (void)fmt; }
enum arch_vendor arch_detect_vendor(char vendor[13]) { (void)vendor; return ARCH_VENDOR_UNKNOWN; }
void arch_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t r[4])
{ (void)leaf; (void)subleaf; memset(r, 0, 16); }
void gdbstub_vm_stopping(struct gdbstub *g) { (void)g; abort(); }

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_joined[NR_VCPUS];
static unsigned        g_nr_joined, g_nr_kills, g_dead_kills;

static bool joined(pthread_t t)
{
    unsigned i;
    bool r = false;

    pthread_mutex_lock(&g_lock);
    for (i = 0; i < g_nr_joined; i++)
        r = r || pthread_equal(g_joined[i], t);
    pthread_mutex_unlock(&g_lock);
    return r;
}

int pthread_join(pthread_t t, void **ret)
{
    static int (*real)(pthread_t, void **);
    int r;

    if (!real)
        real = (int (*)(pthread_t, void **))dlsym(RTLD_NEXT, "pthread_join");
    r = real(t, ret);
    pthread_mutex_lock(&g_lock);
    g_joined[g_nr_joined++] = t;
    pthread_mutex_unlock(&g_lock);
    return r;
}

/* 目标线程不需要真的收到信号，替身的运行循环自己看 should_stop */
int pthread_kill(pthread_t t, int sig)
{
    int left = __atomic_fetch_add(&g_nr_kills, 1, __ATOMIC_RELAXED) ? 0 : WINDOW_MS;

    (void)sig;
    for (; left && !joined(t); left--)
        usleep(1000);
    if (joined(t))
        __atomic_add_fetch(&g_dead_kills, 1, __ATOMIC_RELAXED);
    return 0;
}

static unsigned g_loops;

int vcpu_run_loop(struct vmm_vcpu *v)
{
    __atomic_add_fetch(&g_loops, 1, __ATOMIC_RELAXED);
    while (v->id != 1 && !__atomic_load_n(&v->should_stop, __ATOMIC_ACQUIRE))
        usleep(100);
    return VMM_OK;
}

static struct vmm_vm    g_vm;
static struct kvm_run   g_run[NR_VCPUS];

static void setup(void)
{
    int i;

    memset(&g_vm, 0, sizeof(g_vm));
    g_vm.nr_vcpus = NR_VCPUS;
    for (i = 0; i < NR_VCPUS; i++) {
        struct vmm_vcpu *v = &g_vm.vcpus[i];

        v->id = i;
        v->vm = &g_vm;
        v->run = &g_run[i];
        v->work_tail = &v->work_head;
        pthread_mutex_init(&v->work_lock, NULL);
    }
    g_nr_joined = g_nr_kills = g_dead_kills = g_loops = 0;
}

static void case_stop(void)
{
    int i;

    T_CASE("one vCPU stops the VM: every thread ends, none is signalled after it was joined");
    setup();
    CHECK_U64(vm_run(&g_vm), VMM_OK, "vm_run");
    CHECK_U64(g_loops, NR_VCPUS, "every vCPU ran");
    CHECK_U64(g_nr_joined, NR_VCPUS, "every thread joined");
    CHECK(g_nr_kills > 0, "running vCPUs are signalled");
    CHECK_U64(g_dead_kills, 0, "signals to joined threads");

    T_CASE("after vm_run a kick only leaves immediate_exit behind");
    g_nr_kills = 0;
    for (i = 0; i < NR_VCPUS; i++) {
        g_run[i].immediate_exit = 0;
        vcpu_kick(&g_vm.vcpus[i]);
        CHECK_U64(g_run[i].immediate_exit, 1, "vCPU %d", i);
    }
    CHECK_U64(g_nr_kills, 0, "no thread to signal");
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    T_MAIN_BEGIN();
    alarm(60);                      /* 只兜停机死锁 */
    case_stop();
    return T_SUMMARY();
}
