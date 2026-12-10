/* src/cpuid.c — 交给 guest 的 CPUID，做法见 include/cpuid.h */
#include <stdlib.h>

#include "vmm.h"
#include "cpuid.h"
#include "kvm_wrappers.h"
#include "smp.h"

/*
 * CPUID.1:ECX[31]，Linux 里叫 X86_FEATURE_HYPERVISOR（/proc/cpuinfo 的
 * "hypervisor" 标志）。物理 CPU 上这一位恒为 0（Intel SDM 标为未使用，
 * AMD APM 写明保留给 hypervisor 表示 guest 状态），虚拟化软件用它告诉
 * guest“你在虚拟机里”。KVM_GET_SUPPORTED_CPUID 不报告这一位，要 VMM
 * 自己置上（QEMU 默认也会置上）。
 *
 * 写 0（不置位）：guest 认为自己跑在物理机上。以 Linux guest 为例：
 *   - 早期微码加载器启用，会去 initrd 里找微码并尝试更新（虚拟机里
 *     改不了物理 CPU 的微码，只是白做）；
 *   - 按物理机处理勘误：AMD 上会直接写 host 才有意义的 MSR（如
 *     Zenbleed 的 chicken bit、erratum 1485 的 BP_CFG），海光
 *     model <= 3 会按 APIC ID 第 6 位推算 socket 编号；
 *   - ACPI 进入 S1-S3 前执行 WBINVD（ACPI_FLUSH_CPU_CACHE）；
 *   - 漏洞与缓解按“裸机、host 状态已知”报告；
 *   - 用户态的 systemd-detect-virt 之类工具判定为 "none"。
 *
 * 写 1（置位）：上面几项都按虚拟机处理：跳过微码加载和 host 专属的
 * 勘误 MSR，不在睡眠前 WBINVD，漏洞按“可能迁移到有漏洞的主机”保守
 * 报告（Intel 上的 ITS、AMD/海光上的 NULL_SEG），MDS 等条目注明
 * "SMT Host state unknown"。
 * 另外，开了 CONFIG_KVM_GUEST 的内核（发行版内核都开）只有看到这一位
 * 才会继续查 0x40000000 叶的 "KVMKVMKVM" 签名，进而启用 kvmclock、
 * PV EOI、steal time 等半虚拟化特性；这两片叶子 KVM_GET_SUPPORTED_CPUID
 * 已经给出，功能本身也都由 KVM 内核实现，VMM 不需要额外做什么。
 * tools/build_guest_kernel.sh 构建的测试内核开了 CONFIG_KVM_GUEST，启动日志里的
 * "Hypervisor detected: KVM" 和 "kvm-clock: Using msrs" 都依赖这一位。
 */
#define CPUID_1_ECX_HYPERVISOR (1u << 31)

static void cpuid_mark_hypervisor(struct kvm_cpuid2 *cpuid)
{
    uint32_t i;

    for (i = 0; i < cpuid->nent; i++) {
        if (cpuid->entries[i].function == 0x1)
            cpuid->entries[i].ecx |= CPUID_1_ECX_HYPERVISOR;
    }
}

int cpuid_init_vcpu(struct vmm_vcpu *vcpu)
{
    struct kvm_cpuid2 *cpuid = NULL;
    int r;

    /* 两个 ioctl 任何一个失败都让 vCPU 创建失败：没有 CPUID 的 Linux guest
     * 会判定 CPU 不支持长模式后停住，症状离原因很远 */
    r = kvm_get_supported_cpuid(vcpu->vm->kvm_fd, &cpuid);
    if (r != VMM_OK) {
        vmm_err("vCPU %d: cannot get the CPUID table KVM supports", vcpu->id);
        return r;
    }

    smp_fixup_cpuid(vcpu, cpuid);
    cpuid_mark_hypervisor(cpuid);
    r = kvm_set_cpuid2(vcpu->fd, cpuid);
    free(cpuid);
    if (r != VMM_OK) {
        vmm_err("vCPU %d: KVM_SET_CPUID2 failed", vcpu->id);
        return r;
    }

    vmm_dbg("vCPU %d: host CPUID passed through, topology rewritten",
            vcpu->id);
    return VMM_OK;
}
