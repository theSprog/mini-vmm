/* src/arch/amd/svm.c — AMD/海光 SVM 后端
 *
 * 参考 AMD64 APM Vol.2 Ch.15。这里做的事情非常少，因为 VMCB 的构造、
 * VMRUN 的执行、#VMEXIT 的解码全部在 host 内核的 kvm_amd 模块里完成。
 * 用户态 VMM 能做的只有：确认硬件能力、告诉 KVM 我们要什么。
 */
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include "vmm.h"
#include "kvm_wrappers.h"
#include "arch/arch.h"
#include "arch/amd/svm.h"

int svm_query_caps(struct svm_caps *caps)
{
    uint32_t r[4], max_ext;

    memset(caps, 0, sizeof(*caps));

    arch_cpuid(0x80000000, 0, r);
    max_ext = r[0];
    if (max_ext < CPUID_SVM_LEAF) {
        vmm_err("CPU lacks extended CPUID leaf 0x%x (max=0x%x)",
                CPUID_SVM_LEAF, max_ext);
        return VMM_ERR_UNSUPPORTED;
    }

    arch_cpuid(0x80000001, 0, r);
    if (!(r[2] & CPUID_EXT_FEAT_SVM)) {
        vmm_err("CPUID Fn8000_0001_ECX.SVM is clear: virtualization disabled in BIOS?");
        return VMM_ERR_UNSUPPORTED;
    }
    caps->svm_supported = true;

    arch_cpuid(CPUID_SVM_LEAF, 0, r);
    caps->svm_rev   = r[0] & 0xff;
    caps->nr_asids  = r[1];
    caps->features  = r[3];
    return VMM_OK;
}

/*
 * 这里输出的特性名严格照抄 Linux 在 /proc/cpuinfo 里用的拼写，
 * 见 arch/x86/include/asm/cpufeatures.h 的 word 15：
 *
 *     X86_FEATURE_NPT           (15*32+0)  "npt"
 *     X86_FEATURE_LBRV          (15*32+1)  "lbrv"
 *     X86_FEATURE_SVML          (15*32+2)  "svm_lock"
 *     X86_FEATURE_NRIPS         (15*32+3)  "nrip_save"
 *     X86_FEATURE_TSCRATEMSR    (15*32+4)  "tsc_scale"
 *     X86_FEATURE_VMCBCLEAN     (15*32+5)  "vmcb_clean"   <- 带下划线
 *     X86_FEATURE_FLUSHBYASID   (15*32+6)  "flushbyasid"
 *     X86_FEATURE_DECODEASSISTS (15*32+7)  "decodeassists"
 *     X86_FEATURE_AVIC          (15*32+13) "avic"
 *
 * 为什么要跟内核对齐：我们是自己跑 CPUID Fn8000_000A 读的位，内核是
 * 另一条独立路径读的同一份硬件寄存器。名字一致，两边输出才能直接
 * 做集合比对，位定义抄错时能当场发现（见 tests/e2e/kvm-basics.sh 的人工验收）。
 * 名字不一致的话，这个交叉验证就退化成人肉对照两份命名表，
 * 迟早对错。
 */
void svm_dump_caps(const struct svm_caps *c)
{
    /* 位 -> 名字的映射表。分散在一串三元表达式里的话，加一个特性
     * 就要同时改格式串的 %s 个数和参数列表，非常容易漏。 */
    static const struct {
        uint32_t    bit;
        const char *name;
    } tbl[] = {
        { SVM_FEAT_NP,              "npt"             },
        { SVM_FEAT_LBR_VIRT,        "lbrv"            },
        { SVM_FEAT_SVM_LOCK,        "svm_lock"        },
        { SVM_FEAT_NRIP_SAVE,       "nrip_save"       },
        { SVM_FEAT_TSC_RATE_MSR,    "tsc_scale"       },
        { SVM_FEAT_VMCB_CLEAN,      "vmcb_clean"      },
        { SVM_FEAT_FLUSH_BY_ASID,   "flushbyasid"     },
        { SVM_FEAT_DECODE_ASSISTS,  "decodeassists"   },
        { SVM_FEAT_PAUSE_FILTER,    "pausefilter"     },
        { SVM_FEAT_AVIC,            "avic"            },
        { SVM_FEAT_V_VMSAVE_VMLOAD, "v_vmsave_vmload" },
        { SVM_FEAT_VGIF,            "vgif"            },
    };
    char buf[256];
    size_t off = 0, i;

    vmm_info("SVM rev=%u, ASIDs=%u", c->svm_rev, c->nr_asids);

    for (i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        int n;

        if (!(c->features & tbl[i].bit))
            continue;
        n = snprintf(buf + off, sizeof(buf) - off, " %s", tbl[i].name);
        if (n < 0 || (size_t)n >= sizeof(buf) - off)
            break;
        off += (size_t)n;
    }
    buf[off] = '\0';

    /* 必须是单独一行、单一前缀，tests/e2e/kvm-basics.sh 的人工验收会用
     * sed 把这行剪下来跟 /proc/cpuinfo 做集合比对。 */
    vmm_info("SVM features:%s", off ? buf : " (none)");
}

static bool amd_match(enum arch_vendor v)
{
    /* 海光 CPU 的 vendor string 是 HygonGenuine，但微架构派生自
     * Zen1，SVM 行为与 AMD 一致，host 侧也是同一个 kvm_amd 模块
     * （驱动里 hygon 走的就是 svm.c）。所以共用 AMD 后端。 */
    return v == ARCH_VENDOR_AMD || v == ARCH_VENDOR_HYGON;
}

static int amd_check_features(struct vmm_vm *vm)
{
    struct svm_caps caps;
    int r;

    (void)vm;

    r = svm_query_caps(&caps);
    if (r != VMM_OK)
        return r;

    svm_dump_caps(&caps);

    if (!(caps.features & SVM_FEAT_NP)) {
        /* 没有 NPT 的话 KVM 会退回影子页表（shadow paging）。功能上
         * 仍然能跑，但长模式 payload 的恒等映射页表会被 KVM 接管重写，
         * 调试时看到的现象会非常反直觉，这里显式警告。 */
        vmm_warn("no NPT support: KVM falls back to shadow paging, "
                 "slower and much harder to debug");
    }
    if (!(caps.features & SVM_FEAT_NRIP_SAVE))
        vmm_warn("no nrip_save: KVM must decode instruction length in "
                 "software, the MMIO path will be slower");

    return VMM_OK;
}

static int amd_prepare_vm(struct vmm_vm *vm)
{
    (void)vm;
    /* SVM 不需要 KVM_SET_TSS_ADDR / KVM_SET_IDENTITY_MAP_ADDR。
     *
     * 这两个 ioctl 是 Intel VMX 的历史包袱：早期 VT-x 不支持
     * "unrestricted guest"，CPU 无法在 CR0.PE=0（实模式）下直接进
     * VMX non-root，KVM 只能用 vm86 模式模拟实模式，而 vm86 需要一个
     * 真实的 TSS；EPT 开启后还需要一块恒等映射页给实模式过渡用。
     * SVM 从第一代起就能直接跑实模式，所以这里什么都不用做。 */
    vmm_dbg("AMD/SVM: TSS_ADDR / IDENTITY_MAP_ADDR not needed");
    return VMM_OK;
}

/* HWCR 的 bit 24 TscFreqSel 表示 TSC 按 P0 频率计数。guest 内核在
 * constant_tsc 时检查它（arch/x86/kernel/cpu/amd.c 的 bsp_init_amd()、
 * hygon.c 的 bsp_init_hygon()），为 0 就打印
 * "[Firmware Bug]: TSC doesn't count with P0 frequency!"。KVM 模拟的 HWCR
 * 初值是 0，所以由 VMM 置上；TSC 在 KVM 下本来就恒定，这一位只影响这行日志。
 *
 * 较老的 host KVM 只接受用户态写 HWCR 的 bit 18 McStatusWrEn，写 bit 24
 * 会让 KVM_SET_MSRS 返回 0；KVM 提交 8b0e00fba934（"KVM: x86: Virtualize
 * HWCR.TscFreqSel[bit 24]"）起才接受。写不进不影响运行，只告警一次，
 * 让 guest 里那行日志有据可查。写在 vm_power_on_save() 之前，HWCR 在 KVM
 * 的 MSR 列表里，复位时会和其他 MSR 一起恢复成这个值。 */
#define MSR_K7_HWCR             0xc0010015u
#define HWCR_TSC_FREQ_SEL       (1ull << 24)

static void hwcr_set_tsc_freq_sel(struct vmm_vcpu *vcpu)
{
    union kvm_msrs_one buf;

    memset(&buf, 0, sizeof(buf));
    buf.hdr.nmsrs = 1;
    buf.hdr.entries[0].index = MSR_K7_HWCR;
    if (ioctl(vcpu->fd, KVM_GET_MSRS, &buf.hdr) != 1) {
        vmm_warn("vCPU %d: cannot read HWCR.TscFreqSel (MSR 0x%x)",
                 vcpu->id, MSR_K7_HWCR);
        return;
    }
    buf.hdr.entries[0].data |= HWCR_TSC_FREQ_SEL;
    if (ioctl(vcpu->fd, KVM_SET_MSRS, &buf.hdr) != 1 && vcpu->id == 0)
        vmm_warn("host KVM rejected HWCR.TscFreqSel (MSR 0x%x bit 24); "
                 "guest will log a TSC P0 frequency firmware bug",
                 MSR_K7_HWCR);
}

static int amd_init_vcpu(struct vmm_vcpu *vcpu)
{
    hwcr_set_tsc_freq_sel(vcpu);
    return VMM_OK;
}

const struct arch_cpu_ops arch_ops_amd = {
    .name           = "amd-svm",
    .vendor         = ARCH_VENDOR_AMD,
    .match          = amd_match,
    .check_features = amd_check_features,
    .prepare_vm     = amd_prepare_vm,
    .init_vcpu      = amd_init_vcpu,
};