/* src/smp.c — 多 vCPU 线程、CPUID 拓扑、停机协调
 *
 * AP 启动流程里 VMM 不需要做任何事情：
 *   - 内核态 irqchip 存在时，KVM 在 KVM_CREATE_VCPU 里把 vcpu 0 设为
 *     RUNNABLE（BSP），其余 vCPU 设为 KVM_MP_STATE_UNINITIALIZED；
 *   - AP 线程调用 KVM_RUN 后阻塞在 KVM 内部，直到 BSP 通过 LAPIC ICR
 *     发出 INIT + SIPI。KVM 收到 SIPI 后把 AP 置成实模式、
 *     CS:IP = (vector << 8):0，AP 从 Linux 放在低 1MiB 的 trampoline 起跑。
 * 所以 VMM 的职责只有线程、CPUID 和固件表（MADT/MP table）三件事。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>

#include "vmm.h"
#include "smp.h"
#include "kvm_wrappers.h"
#include "arch/arch.h"
#include "gdb/gdbstub.h"

/* ------------------------------------------------------------------ */
/* CPUID 拓扑                                                          */
/* ------------------------------------------------------------------ */

#define CPUID_1_EDX_HTT        (1u << 28)

/* CPUID 叶 0xB（Intel 定义的扩展拓扑枚举）的子叶编码 */
#define CPUID_TOPO_LEAF        0xb
#define CPUID_TOPO_TYPE_INVAL  0       /* 类型为 0 表示子叶列表结束 */
#define CPUID_TOPO_TYPE_SMT    1
#define CPUID_TOPO_TYPE_CORE   2

static uint32_t order_base2(uint32_t n)
{
    uint32_t b = 0;

    while ((1u << b) < n)
        b++;
    return b;
}

/*
 * 填一条 0xB 的子叶。字段含义见 Intel SDM Vol.2 CPUID 指令的
 * "Extended Topology Enumeration Leaf"，guest 侧的解析在
 * Linux arch/x86/kernel/cpu/topology_ext.c cpu_parse_topology_ext()：
 *   EAX[4:0]    从本层算到下一层要把 APIC ID 右移几位
 *   EBX[15:0]   本层的逻辑处理器数；为 0 表示这一层无效
 *   ECX[7:0]    子叶号（原样回显），ECX[15:8] 层类型
 *   EDX         完整的 32 位 x2APIC ID（xAPIC 下就是 8 位 APIC ID）
 */
static void topo_leaf_set(struct kvm_cpuid_entry2 *e, uint32_t index,
                          uint32_t shift, uint32_t nr_lp, uint32_t type,
                          uint32_t apic_id)
{
    memset(e, 0, sizeof(*e));
    e->function = CPUID_TOPO_LEAF;
    e->index    = index;
    e->flags    = KVM_CPUID_FLAG_SIGNIFCANT_INDEX;
    e->eax      = shift;
    e->ebx      = nr_lp;
    e->ecx      = index | (type << 8);
    e->edx      = apic_id;
}

/*
 * 补齐 CPUID 叶 0xB。
 *
 * KVM_GET_SUPPORTED_CPUID 给出的 0xB 是 host 的原值：在不实现 0xB 的
 * host（例如海光）上是一个全零的子叶 0，在实现它的 host 上是 host 自己的
 * 拓扑，两种都不能透传。Linux 认定一个子叶有效的条件是 EBX[15:0] 逻辑
 * 处理器数非零且层类型非 0，子叶 0 无效就整片放弃（topology_ext.c
 * topo_subleaf()、parse_topology_leaf()）。0xB 有效时 Linux 对 AMD、海光、
 * Intel 都优先用它；无效时 AMD/海光退回 0x80000008 + 0x8000001E
 * （topology_amd.c parse_topology_amd()），Intel 退回 parse_legacy() 读
 * CPUID.1:EBX[23:16] 加 CPUID.4，更难填对。
 *
 * 这里按 1 socket × n core × 1 thread 填三条子叶：
 *   0  SMT  层：每核 1 个线程，移位 0
 *   1  Core 层：每 package n 个核，移位 order_base2(n)
 *   2  终止：类型 0
 * 每条子叶的 EDX 都是本 vCPU 的 APIC ID，Linux 拿后续子叶的 EDX 与子叶 0
 * 比对，不一致会打印 FW_BUG。解析出的 SMT/Core 域与 0x80000008 +
 * 0x8000001E 那条路完全一致，两条路并存也不会打架。
 *
 * 0x1F（更多层级的版本）仍然整体清零：cpu_parse_topology_ext() 先查 0x1F
 * 再查 0xB，KVM 对 0x1F 同样只给 host 原值，填一半会被采信而跳过 0xB，
 * 不如让它明确地走不通。
 *
 * cpuid 缓冲区必须来自 kvm_get_supported_cpuid()，末尾有
 * KVM_CPUID_SPARE 个空位可供追加。
 */
static void cpuid_fill_topology_leaf(struct kvm_cpuid2 *cpuid,
                                     uint32_t id, uint32_t n)
{
    const uint32_t bits = order_base2(n);
    const struct {
        uint32_t shift, nr_lp, type;
    } level[3] = {
        { 0,    1, CPUID_TOPO_TYPE_SMT   },
        { bits, n, CPUID_TOPO_TYPE_CORE  },
        { 0,    0, CPUID_TOPO_TYPE_INVAL },
    };
    uint32_t sub, i;
    uint32_t appended = 0;

    for (sub = 0; sub < 3; sub++) {
        struct kvm_cpuid_entry2 *e = NULL;

        for (i = 0; i < cpuid->nent; i++) {
            if (cpuid->entries[i].function == CPUID_TOPO_LEAF &&
                cpuid->entries[i].index == sub) {
                e = &cpuid->entries[i];
                break;
            }
        }
        if (!e) {
            if (appended >= KVM_CPUID_SPARE) {
                vmm_warn("no room to add CPUID leaf 0x%x subleaf %u",
                         CPUID_TOPO_LEAF, sub);
                return;
            }
            e = &cpuid->entries[cpuid->nent++];
            appended++;
        }
        topo_leaf_set(e, sub, level[sub].shift, level[sub].nr_lp,
                      level[sub].type, id);
    }
}

/*
 * vCPU 数超过 8 时提醒一句：部分 guest CPU 上 Linux 不看 CPUID 0x8000001D
 * 报的缓存共享关系，而是直接拿 APIC ID 的第 3 位往上当核簇（CCX）号：
 *   Linux 7.4 arch/x86/kernel/cpu/cacheinfo.c
 *     cacheinfo_hygon_init_llc_id()：所有海光型号
 *     cacheinfo_amd_init_llc_id()：AMD family 0x17 model <= 0x1f（Zen1）
 *       c->topo.llc_id = c->topo.apicid >> 3;
 * mini-vmm 让 APIC ID 等于 vCPU 序号，于是 vCPU 超过 8 个时 guest 会按 8 个
 * 一组切出多个 LLC 域（--smp 16 得到 0-7 和 8-15 两块），尽管 CPUID 里报的
 * 是所有 vCPU 共享同一个 L3。更新的 AMD 按 0x8000001D 的共享线程数算，
 * 没有这个问题。guest 看到的 family/model 就是 host 的，所以按 host 判断。
 *
 * 功能上没有问题，但会改变调度域的形状，拿 mini-vmm 做调度或缓存亲和性
 * 实验时必须知道，所以这里只提示、不改行为：要绕开只能把 APIC ID 改成
 * 稀疏编号，MADT、MP 表、CPUID、KVM LAPIC 四处都得跟着换算。
 */
#define LLC_APICID_GROUP_SIZE  8

static void smp_warn_llc_split(int nr_vcpus)
{
    uint32_t r[4], family, model;
    char vendor[13];
    enum arch_vendor v;

    if (nr_vcpus <= LLC_APICID_GROUP_SIZE)
        return;

    v = arch_detect_vendor(vendor);
    if (v != ARCH_VENDOR_HYGON && v != ARCH_VENDOR_AMD)
        return;

    arch_cpuid(0x1, 0, r);
    family = (r[0] >> 8) & 0xf;
    if (family == 0xf)
        family += (r[0] >> 20) & 0xff;
    model = (r[0] >> 4) & 0xf;
    if (family >= 0xf)
        model |= ((r[0] >> 16) & 0xf) << 4;

    if (v == ARCH_VENDOR_AMD && !(family == 0x17 && model <= 0x1f))
        return;

    vmm_warn("%d vCPUs: Linux on this CPU model derives the LLC id from "
             "APIC ID bit 3, so the guest will split the vCPUs into "
             "%d-CPU last-level-cache domains regardless of what CPUID "
             "leaf 0x8000001D reports", nr_vcpus, LLC_APICID_GROUP_SIZE);
}

/*
 * 拓扑固定为 1 socket × N core × 1 thread，APIC ID = vcpu id。
 *
 * KVM_GET_SUPPORTED_CPUID 返回的拓扑字段是 host 的原始值（例如 leaf 1
 * 里的 initial APIC ID 是 host 上执行这条 ioctl 的那颗 CPU 的），
 * 原样透传会让所有 vCPU 自报同一个 APIC ID、同一套 host 拓扑。
 * 需要改写的 leaf：
 *   1          EBX[31:24] initial APIC ID，EBX[23:16] 逻辑处理器数，
 *              EDX.HTT 表示后者有效
 *   0xB        Intel 扩展拓扑。KVM 只给出全零的 subleaf 0，这里按
 *              1 socket × n core × 1 thread 补齐三条子叶，见
 *              cpuid_fill_topology_leaf()
 *   0x1F       0xB 的多层级版本，整体清零表示“不提供”，同上函数的说明
 *   0x80000008 ECX[7:0] NC = 核数 - 1，ECX[15:12] ApicIdSize
 *   0x8000001D 每级 cache 的 EAX[25:14] 共享线程数 - 1：
 *              L1/L2 每核私有，L3 所有 vCPU 共享
 *   0x8000001E EAX 扩展 APIC ID，EBX[7:0] core id、EBX[15:8] 每核线程数 - 1，
 *              ECX[7:0] node id
 * Hygon 的 guest 拓扑代码见 Linux arch/x86/kernel/cpu/topology_amd.c
 * parse_8000_001e()（AMD 与海光共用，海光分支调 cacheinfo_hygon_init_llc_id()）。
 */
void smp_fixup_cpuid(const struct vmm_vcpu *vcpu, struct kvm_cpuid2 *cpuid)
{
    uint32_t id = (uint32_t)vcpu->id;
    uint32_t n  = (uint32_t)vcpu->vm->cfg.nr_vcpus;
    uint32_t i;

    for (i = 0; i < cpuid->nent; i++) {
        struct kvm_cpuid_entry2 *e = &cpuid->entries[i];

        switch (e->function) {
        case 0x1:
            e->ebx = (e->ebx & 0x0000ffffu) | (id << 24) |
                     ((n > 255 ? 255 : n) << 16);
            if (n > 1)
                e->edx |= CPUID_1_EDX_HTT;
            else
                e->edx &= ~CPUID_1_EDX_HTT;
            break;
        case 0x1f:
            e->eax = e->ebx = e->ecx = e->edx = 0;
            break;
        case 0x80000008:
            e->ecx = (e->ecx & ~0xf0ffu) | (order_base2(n) << 12) | (n - 1);
            break;
        case 0x8000001d: {
            uint32_t level = (e->eax >> 5) & 0x7;
            uint32_t share = (level >= 3) ? n - 1 : 0;

            if (e->eax & 0x1f)          /* cache type = 0 表示列表结束 */
                e->eax = (e->eax & ~(0xfffu << 14)) | (share << 14);
            break;
        }
        case 0x8000001e:
            e->eax = id;
            e->ebx = id & 0xff;
            e->ecx = 0;
            break;
        default:
            break;
        }
    }

    /* 0xB 要追加子叶，放在遍历之后做，避免边遍历边改 nent */
    cpuid_fill_topology_leaf(cpuid, id, n);
}

/* ------------------------------------------------------------------ */
/* 线程生命周期                                                        */
/* ------------------------------------------------------------------ */

/* 处理函数什么都不做，作用全在让 KVM_RUN 以 EINTR 返回 */
static void kick_handler(int sig)
{
    (void)sig;
}

/*
 * 把 vCPU 踢出 KVM_RUN，让它去看调用方事先写好的“要做的事”（should_stop、
 * 工作队列）。
 *
 * 要解决的竞态：目标线程刚检查完“有没有事要做”（没有），还没进 KVM_RUN，
 * 此时发信号只会被 handler 吃掉，随后它进入 KVM_RUN 并在 guest 的 HLT 里
 * 无限期睡下去。kvm_run->immediate_exit（KVM_CAP_IMMEDIATE_EXIT）正是为此
 * 设计的：KVM_RUN 入口处看到它为 1 就直接返回 -EINTR。先置位再发信号，
 * 两个窗口都被覆盖：没进 KVM_RUN 的被 immediate_exit 挡住，已经在里面的
 * 被信号踢出来。
 *
 * vCPU 线程在 EINTR 之后先清 immediate_exit，再检查要做的事
 * （vcpu_run_loop）。调用方先写事、再置位，两边都是 seq_cst，所以 vCPU 的
 * 清零要么早于调用方的置位（置位留下，下一次 KVM_RUN 立即返回），要么晚于
 * 它（那么清零之后的检查一定看得到事），不会出现事已写好、置位却被清掉、
 * vCPU 又睡回去的交错。
 *
 * 线程结束并被 join 之后线程号就失效了，再发信号会访问已经释放的线程栈。所以“线程还在”
 * 的判断和发信号在同一段 work_lock 里，vCPU 线程结束之前也拿这把锁清 thread_started。
 */
void vcpu_kick(struct vmm_vcpu *v)
{
    if (v->run)
        __atomic_store_n(&v->run->immediate_exit, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&v->work_lock);
    if (v->thread_started && !pthread_equal(v->thread, pthread_self()))
        pthread_kill(v->thread, SIGUSR1);
    pthread_mutex_unlock(&v->work_lock);
}

/* should_stop 置位后不再清零（只有 vm_reset 在所有线程 join 之后清），
 * 所以 vCPU 只在 should_stop 为假时清 immediate_exit：停机期间它必须保持
 * 为 1，正在退出的线程不能再睡进 KVM_RUN */
void vm_request_stop(struct vmm_vm *vm)
{
    int i;

    /* 复位中和 quit 之后的停机请求不改状态，见 enum vm_run_state */
    vm_run_state_move(vm, VM_RUNNING, VM_STOPPED);
    for (i = 0; i < vm->nr_vcpus; i++) {
        struct vmm_vcpu *v = &vm->vcpus[i];

        __atomic_store_n(&v->should_stop, true, __ATOMIC_SEQ_CST);
        vcpu_kick(v);
    }
    /* 被 gdb 暂停的 vCPU 不在 KVM_RUN 里，信号叫不醒它，要广播 gdbstub 的
     * 条件变量。必须在所有 should_stop 置位之后调用，见 park_locked() */
    if (vm->gdb)
        gdbstub_vm_stopping(vm->gdb);
}

void vm_request_quit(struct vmm_vm *vm)
{
    __atomic_store_n(&vm->run_state, VM_QUITTING, __ATOMIC_SEQ_CST);
    vm_request_stop(vm);
}

int vcpu_queue_work(struct vmm_vcpu *v, struct vcpu_work *w)
{
    /* 自己的线程排队等自己处理会永远等不到 */
    if (__atomic_load_n(&v->thread_started, __ATOMIC_ACQUIRE) &&
        pthread_equal(v->thread, pthread_self()))
        return VMM_ERR_INVAL;

    pthread_mutex_lock(&v->work_lock);
    if (!v->work_open) {
        pthread_mutex_unlock(&v->work_lock);
        return VMM_ERR_EXIT;
    }
    w->next = NULL;
    *v->work_tail = w;
    v->work_tail = &w->next;
    pthread_mutex_unlock(&v->work_lock);
    vcpu_kick(v);
    return VMM_OK;
}

void vcpu_run_work(struct vmm_vcpu *v)
{
    struct vcpu_work *w, *next;

    pthread_mutex_lock(&v->work_lock);
    w = v->work_head;
    v->work_head = NULL;
    v->work_tail = &v->work_head;
    pthread_mutex_unlock(&v->work_lock);

    for (; w; w = next) {
        next = w->next;     /* fn 返回后 w 可能已被释放 */
        w->fn(v, w);
    }
}

static void *vcpu_thread(void *arg)
{
    struct vmm_vcpu *v = arg;
    char name[16];

    snprintf(name, sizeof(name), "vcpu%d", v->id);
    pthread_setname_np(pthread_self(), name);
    __atomic_store_n(&v->tid, (int)gettid(), __ATOMIC_RELAXED);
    pthread_mutex_lock(&v->work_lock);
    v->work_open = true;
    pthread_mutex_unlock(&v->work_lock);

    v->result = vcpu_run_loop(v);
    if (v->result != VMM_OK)
        vmm_err("vCPU %d stopped with error %d", v->id, v->result);

    /* 任何一个 vCPU 退出（poweroff、reset、出错）都意味着整机停下 */
    vm_request_stop(v->vm);

    /* 先关队列再执行剩下的工作，被接受的工作因此恰好执行一次，见 smp.h */
    pthread_mutex_lock(&v->work_lock);
    v->work_open = false;
    pthread_mutex_unlock(&v->work_lock);
    vcpu_run_work(v);
    __atomic_store_n(&v->state, VCPU_STOPPED, __ATOMIC_RELAXED);

    /* 从这里起不会再有人给本线程发信号 */
    pthread_mutex_lock(&v->work_lock);
    __atomic_store_n(&v->thread_started, false, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&v->work_lock);
    return NULL;
}

int vm_run(struct vmm_vm *vm)
{
    struct sigaction sa;
    sigset_t kick;
    int i, started = 0, err, r = VMM_OK;

    /* 不带 SA_RESTART，保证 KVM_RUN 返回 EINTR */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = kick_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) < 0) {
        vmm_err("sigaction(SIGUSR1) failed");
        return VMM_ERR_SYS;
    }
    /* 信号掩码从父进程继承，启动器（例如 pasta）可能阻塞了 SIGUSR1。被阻塞
     * 的信号只挂在 pending 里，不会让 HLT 中的 vCPU 离开 KVM_RUN，停机时
     * vm_request_stop() 就踢不动它们。下面创建的 vCPU 线程继承本线程的
     * 掩码，所以在这里解除阻塞。 */
    sigemptyset(&kick);
    sigaddset(&kick, SIGUSR1);
    err = pthread_sigmask(SIG_UNBLOCK, &kick, NULL);
    if (err != 0) {
        vmm_err("pthread_sigmask(SIG_UNBLOCK, SIGUSR1): %s", strerror(err));
        return VMM_ERR_SYS;
    }

    smp_warn_llc_split(vm->nr_vcpus);

    for (i = 0; i < vm->nr_vcpus; i++) {
        struct vmm_vcpu *v = &vm->vcpus[i];

        /* 创建和置位在一段锁里，线程很快就结束时它的清零也排在后面 */
        pthread_mutex_lock(&v->work_lock);
        err = pthread_create(&v->thread, NULL, vcpu_thread, v);
        if (err == 0)
            __atomic_store_n(&v->thread_started, true, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&v->work_lock);
        if (err != 0) {
            vmm_err("pthread_create for vCPU %d failed: %s", i, strerror(err));
            r = VMM_ERR_SYS;
            vm_request_stop(vm);
            break;
        }
        started++;
    }
    vmm_info("%d vCPU thread(s) running", started);

    for (i = 0; i < started; i++) {
        struct vmm_vcpu *v = &vm->vcpus[i];

        pthread_join(v->thread, NULL);
        if (r == VMM_OK && v->result != VMM_OK)
            r = v->result;
    }
    return r;
}
