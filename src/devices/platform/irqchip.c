/* src/devices/platform/irqchip.c — 内核态中断控制器（irqchip_kernel_ops），以及设备拉线、发 MSI 的公共入口 */
#define _GNU_SOURCE
#include <string.h>
#include <errno.h>
#include <sys/ioctl.h>

#include "vmm.h"
#include "kvm_wrappers.h"
#include "devices/platform/irqchip.h"
#include "devices/platform/gsi_route.h"

/* KVM_CREATE_IRQCHIP 装上的默认路由（arch/x86/kvm/irq.c default_routing）：
 * GSI 0-15 同时接 IOAPIC 和 PIC 的同号引脚（8-15 在从片），16-23 只接
 * IOAPIC。KVM_SET_GSI_ROUTING 会整表替换，所以 VMM 要提交 MSI 路由时，
 * 这一段必须原样带上，否则 KVM_IRQ_LINE 和内核 PIT 的中断都找不到去处 */
#define NR_DEFAULT_ROUTES (24 + 16)

static void default_routes(struct kvm_irq_routing_entry *e, unsigned *nr)
{
    unsigned n = 0;
    uint32_t gsi;

    memset(e, 0, sizeof(*e) * NR_DEFAULT_ROUTES);
    for (gsi = 0; gsi < 24; gsi++) {
        e[n].gsi = gsi;
        e[n].type = KVM_IRQ_ROUTING_IRQCHIP;
        e[n].u.irqchip.irqchip = KVM_IRQCHIP_IOAPIC;
        e[n++].u.irqchip.pin = gsi;
        if (gsi >= 16)
            continue;
        e[n].gsi = gsi;
        e[n].type = KVM_IRQ_ROUTING_IRQCHIP;
        e[n].u.irqchip.irqchip = gsi < 8 ? KVM_IRQCHIP_PIC_MASTER : KVM_IRQCHIP_PIC_SLAVE;
        e[n++].u.irqchip.pin = gsi % 8;
    }
    *nr = n;
}

static int kernel_create(struct vmm_vm *vm)
{
    struct kvm_irq_routing_entry routes[NR_DEFAULT_ROUTES];
    unsigned nr_routes;
    int r;
    struct kvm_pit_config pit;
    struct kvm_reinject_control reinject;

    if (!kvm_check_extension(vm->kvm_fd, KVM_CAP_IRQCHIP)) {
        vmm_err("kernel does not support KVM_CAP_IRQCHIP");
        return VMM_ERR_UNSUPPORTED;
    }
    if (!kvm_check_extension(vm->kvm_fd, KVM_CAP_SIGNAL_MSI) ||
        !kvm_check_extension(vm->kvm_fd, KVM_CAP_IRQ_ROUTING)) {
        vmm_err("kernel does not support KVM_CAP_SIGNAL_MSI/KVM_CAP_IRQ_ROUTING");
        return VMM_ERR_UNSUPPORTED;
    }

    /* 一次性创建 2 片 8259 PIC + 1 个 IOAPIC，并让之后创建的每个
     * vCPU 都带一个内核态 LAPIC。GSI 0-15 默认同时路由到 PIC 和
     * IOAPIC，guest 用哪个都行。 */
    if (ioctl(vm->vm_fd, KVM_CREATE_IRQCHIP, 0) < 0) {
        vmm_err("ioctl(KVM_CREATE_IRQCHIP) failed: %s", strerror(errno));
        return VMM_ERR_SYS;
    }

    /* 8254 PIT，挂在 GSI 0。Linux 用它校准 TSC / LAPIC timer。
     *
     * KVM_PIT_SPEAKER_DUMMY 名字有误导性：它的作用是让 KVM 在内核里
     * 接管端口 0x61。0x61 bit0 是 PIT 通道 2 的 GATE，bit5 是通道 2
     * 的 OUT。Linux 的 quick_pit_calibrate / pit_calibrate_tsc 靠
     * 拉 GATE、读 OUT 来测 TSC 频率。不带这个 flag，0x61 会落到用户态，
     * 我们不处理的话 GATE 永远拉不起来，校准间歇性失败，表现为
     * jiffies 停在 0.001000 不动（见 host i8254.c kvm_create_pit）。 */
    memset(&pit, 0, sizeof(pit));
    pit.flags = KVM_PIT_SPEAKER_DUMMY;
    if (ioctl(vm->vm_fd, KVM_CREATE_PIT2, &pit) < 0) {
        vmm_err("ioctl(KVM_CREATE_PIT2) failed: %s", strerror(errno));
        return VMM_ERR_SYS;
    }

    /* 补发策略（api.rst KVM_REINJECT_CONTROL）。reinject 时 KVM 给 GSI 0
     * 挂确认通知，上一个 tick 被 PIC 清 ISR 或 IOAPIC 收到 EOI 之后才送下
     * 一个，积压的逐个补；关掉时每个 tick 到期直接送，前一个没确认就和它
     * 合并（arch/x86/kvm/i8254.c pit_timer_fn、pit_do_work、kvm_pit_ack_irq） */
    if (!kvm_check_extension(vm->kvm_fd, KVM_CAP_REINJECT_CONTROL)) {
        vmm_err("kernel does not support KVM_CAP_REINJECT_CONTROL");
        return VMM_ERR_UNSUPPORTED;
    }
    memset(&reinject, 0, sizeof(reinject));
    reinject.pit_reinject = vm->cfg.pit_reinject;
    if (ioctl(vm->vm_fd, KVM_REINJECT_CONTROL, &reinject) < 0) {
        vmm_err("ioctl(KVM_REINJECT_CONTROL pit_reinject=%d) failed: %s",
                reinject.pit_reinject, strerror(errno));
        return VMM_ERR_SYS;
    }

    default_routes(routes, &nr_routes);
    r = gsi_route_create(vm, routes, nr_routes);
    if (r != VMM_OK)
        return r;

    vmm_info("in-kernel irqchip: PIC + IOAPIC + LAPIC, PIT on GSI 0 "
             "(reinject %s)", vm->cfg.pit_reinject ? "on" : "off");
    return VMM_OK;
}

static int kernel_set_irq(struct vmm_vm *vm, int gsi, int level)
{
    struct kvm_irq_level il;

    il.irq   = (uint32_t)gsi;
    il.level = level;
    if (ioctl(vm->vm_fd, KVM_IRQ_LINE, &il) < 0) {
        vmm_err("ioctl(KVM_IRQ_LINE gsi=%d level=%d) failed: %s",
                gsi, level, strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

/* KVM 不导出内核 PIT/PIC/IOAPIC 的中断计数，guest 的 /proc/interrupts
 * 是唯一的来源 */
static void kernel_report(struct vmm_vm *vm, FILE *out)
{
    fprintf(out, "kernel irqchip: PIC + IOAPIC + PIT + LAPIC in KVM\n");
    fprintf(out, "pit: reinject %s\n", vm->cfg.pit_reinject ? "on" : "off");
    gsi_route_report(vm, out);
}

/* 中断注入、EOI 都在 KVM 里完成，芯片随 VM fd 一起释放，所以 pre_run、
 * eoi、attach、destroy 都不需要 */
const struct irqchip_ops irqchip_kernel_ops = {
    .kvm_owns_chips = true,
    .create         = kernel_create,
    .set_irq        = kernel_set_irq,
    .report         = kernel_report,
};

int irqchip_set_irq(struct vmm_vm *vm, int gsi, int level)
{
    if (!vm->irqchip || gsi < 0)
        return VMM_OK;
    return vm->irqchip->set_irq(vm, gsi, level);
}

void irqchip_irq_cb(void *opaque, int gsi, int level)
{
    irqchip_set_irq(opaque, gsi, level);
}

/* KVM_SIGNAL_MSI 的返回值（kvm_send_userspace_msi -> kvm_set_msi ->
 * kvm_irq_delivery_to_apic，arch/x86/kvm/irq_comm.c、lapic.c）：
 *   > 0  收下这条消息的 vCPU 个数；
 *   = 0  有匹配的路径但没有 vCPU 收下：快速路径里目标 APIC ID 不存在
 *        （kvm_apic_map_get_dest_lapic 返回空位图），或者目标 LAPIC 被
 *        软件禁用（__apic_accept_irq 里 apic_enabled 为假）；
 *   -1   慢速路径里没有任何 LAPIC 匹配目标。内核把 -1 原样当 ioctl 的
 *        返回值，用户态看到的是 errno == EPERM，不是一个真正的权限错误；
 *   其他负值是真正的错误（例如没有内核态 irqchip 时 EINVAL）。
 * api.rst 把 0 写成“guest 屏蔽了这条 MSI”，上面是对照源码得到的具体情形。
 * 这两种“没人收”对 guest 来说都是中断丢了，原因要报出来。 */
int irqchip_signal_msi(struct vmm_vm *vm, uint64_t addr, uint32_t data,
                       const char **why)
{
    struct kvm_msi msi;
    int r;

    if (!vm->irqchip) {
        *why = "no in-kernel irqchip";
        return VMM_ERR_SYS;
    }
    memset(&msi, 0, sizeof(msi));
    msi.address_lo = (uint32_t)addr;
    msi.address_hi = (uint32_t)(addr >> 32);
    msi.data       = data;
    r = ioctl(vm->vm_fd, KVM_SIGNAL_MSI, &msi);
    if (r > 0)
        return VMM_OK;
    if (r == 0) {
        *why = "no vCPU accepted it (no LAPIC with that destination ID, or it is software-disabled)";
        return VMM_ERR_GUEST;
    }
    if (errno == EPERM) {
        *why = "no LAPIC matches the destination";
        return VMM_ERR_GUEST;
    }
    vmm_err("ioctl(KVM_SIGNAL_MSI addr=0x%llx data=0x%x) failed: %s",
            (unsigned long long)addr, data, strerror(errno));
    *why = "KVM_SIGNAL_MSI failed";
    return VMM_ERR_SYS;
}
