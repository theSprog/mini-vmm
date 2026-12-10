/* include/cpuid.h — 交给 guest 的 CPUID
 *
 * 从 KVM_GET_SUPPORTED_CPUID 出发，也就是 host 支持、KVM 也能虚拟化的
 * 全部特性，只改写两处：拓扑相关的 leaf 按 vcpu_id 改写（见 smp.h 的
 * smp_fixup_cpuid），以及置上 hypervisor 位。这些规则和 CPU 厂商无关，
 * 厂商专有的设置（例如 AMD 的 HWCR）在 arch/ 的 init_vcpu 里。
 *
 * 长模式 payload 严格说不依赖 CPUID：KVM_SET_SREGS 这条路径不会去校验
 * guest CPUID 里有没有 LM 位。但 guest 里一旦执行 CPUID 指令（Linux 内核
 * 启动第一件事就是），不设的话拿到的全是 0，内核会判定 CPU 不支持长模式
 * 然后停住。
 *
 * 拓扑字段（initial APIC ID、核数等）是 host 的原始值，必须按 vcpu_id
 * 改写，否则多个 vCPU 会自称同一个 APIC ID。
 */
#ifndef CPUID_H
#define CPUID_H

struct vmm_vcpu;

/* 创建 vCPU 之后、第一次 KVM_RUN 之前调用 */
int cpuid_init_vcpu(struct vmm_vcpu *vcpu);

#endif /* CPUID_H */
