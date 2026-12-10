/* tests/unit/cpuid_test.c — cpuid_init_vcpu 的失败语义和改写结果
 *
 * 契约（include/cpuid.h）：交给 guest 的 CPUID 取自 KVM_GET_SUPPORTED_CPUID，
 * 改写拓扑并置上 hypervisor 位后用 KVM_SET_CPUID2 设进 vCPU。两个 ioctl
 * 任何一个失败，vCPU 都没有可用的 CPUID：Linux guest 执行 CPUID 拿到全 0，
 * 判定 CPU 不支持长模式后停住，症状离原因很远。所以失败必须让 vCPU 创建
 * 失败，而不是告警后照常启动。
 *
 * 两个 KVM 封装和拓扑改写换成桩，按测试设定成功或失败，并记下交给
 * KVM_SET_CPUID2 的表。用真 KVM 测不了失败路径：这两个 ioctl 在能创建
 * VM 的 host 上不会失败。
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/kvm.h>

#include "vmm.h"
#include "cpuid.h"
#include "kvm_wrappers.h"
#include "smp.h"
#include "harness.h"

int vmm_log_level = 0;
static char g_last_log[256];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

#define CPUID_1_ECX_HYPERVISOR (1u << 31)

static int g_get_ret, g_set_ret;
static int g_set_calls, g_fixup_calls;
static uint32_t g_set_leaf1_ecx;

int kvm_get_supported_cpuid(int kvm_fd, struct kvm_cpuid2 **out)
{
    struct kvm_cpuid2 *c;

    (void)kvm_fd;
    if (g_get_ret != VMM_OK)
        return g_get_ret;
    c = calloc(1, sizeof(*c) + 2 * sizeof(struct kvm_cpuid_entry2));
    c->nent = 2;
    c->entries[0].function = 0x0;
    c->entries[1].function = 0x1;
    c->entries[1].ecx = 0x1;
    *out = c;
    return VMM_OK;
}

int kvm_set_cpuid2(int vcpu_fd, struct kvm_cpuid2 *cpuid)
{
    uint32_t i;

    (void)vcpu_fd;
    g_set_calls++;
    for (i = 0; i < cpuid->nent; i++)
        if (cpuid->entries[i].function == 0x1)
            g_set_leaf1_ecx = cpuid->entries[i].ecx;
    return g_set_ret;
}

void smp_fixup_cpuid(const struct vmm_vcpu *vcpu, struct kvm_cpuid2 *cpuid)
{
    (void)vcpu; (void)cpuid;
    g_fixup_calls++;
}

static struct vmm_vm g_vm;

static int run(int get_ret, int set_ret)
{
    struct vmm_vcpu *v = &g_vm.vcpus[0];

    v->vm = &g_vm;
    v->id = 0;
    g_get_ret = get_ret;
    g_set_ret = set_ret;
    g_set_calls = g_fixup_calls = 0;
    g_set_leaf1_ecx = 0;
    g_last_log[0] = '\0';
    return cpuid_init_vcpu(v);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();

    T_CASE("success: the supported table goes to KVM_SET_CPUID2, rewritten");
    CHECK_U64(run(VMM_OK, VMM_OK), VMM_OK, "return");
    CHECK_U64(g_set_calls, 1, "KVM_SET_CPUID2 calls");
    CHECK_U64(g_fixup_calls, 1, "topology rewrite calls");
    CHECK_U64(g_set_leaf1_ecx, 0x1 | CPUID_1_ECX_HYPERVISOR,
              "leaf 1 ECX keeps KVM's bits and gains the hypervisor bit");

    T_CASE("KVM_GET_SUPPORTED_CPUID fails: vCPU creation fails");
    CHECK(run(VMM_ERR_SYS, VMM_OK) != VMM_OK,
          "a vCPU without CPUID was reported usable (log: %s)", g_last_log);
    CHECK_U64(g_set_calls, 0, "KVM_SET_CPUID2 calls");

    T_CASE("KVM_SET_CPUID2 fails: vCPU creation fails");
    CHECK(run(VMM_OK, VMM_ERR_SYS) != VMM_OK,
          "a vCPU without CPUID was reported usable (log: %s)", g_last_log);

    return T_SUMMARY();
}
