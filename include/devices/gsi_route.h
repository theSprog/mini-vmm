/* include/devices/gsi_route.h — 整个 VM 唯一的一张 KVM GSI 路由表
 *
 * KVM 用 GSI 路由表决定“第 n 号中断源”送到哪里：KVM_IRQ_LINE 拉的线、irqfd
 * 被写时注入的中断，都按 GSI 查这张表。表项有两种用法：
 *   irqchip  GSI 接到内核态 PIC/IOAPIC 的某个引脚（--kernel-irqchip on）
 *   MSI      GSI 对应一条 MSI 消息（地址 + 数据），直接交给 LAPIC
 *
 * KVM_SET_GSI_ROUTING 每次替换整张表（virt/kvm/irqchip.c kvm_set_irq_routing），
 * 没有“加一条”的接口。所以表只能有一个主人，各方把自己那部分交给它，由它
 * 拼成整表提交。否则第一次为 MSI 提交路由，就把 PIC/IOAPIC 的引脚路由冲掉，
 * 时钟和串口中断从此消失。
 *
 * 表分两段：
 *   基础段  GSI 0-23，由中断控制器提供。kernel irqchip 照搬 KVM 创建
 *           irqchip 时装的默认表（arch/x86/kvm/irq.c default_routing：
 *           GSI 0-15 同时接 PIC 和 IOAPIC 同号引脚，16-23 只接 IOAPIC）；
 *           split irqchip 是 24 条 IOAPIC RTE 换算出的 MSI 路由。
 *   MSI 段  从 GSI 24 起，给设备的 MSI-X 表项配 irqfd 用。不能和基础段共用
 *           编号：split 模式下 KVM 只扫描 GSI 小于 24 的路由来决定哪些向量
 *           的 EOI 要退出到用户态 IOAPIC（arch/x86/kvm/irq.c
 *           kvm_scan_ioapic_routes），MSI 路由混进去会让 KVM 把它当成 IOAPIC
 *           引脚；kernel 模式下这些编号已经接着 IOAPIC 引脚。
 *
 * 路由变了，挂在这个 GSI 上的 irqfd 自动跟着用新消息（virt/kvm/eventfd.c
 * kvm_irq_routing_update → irqfd_update），不用重新挂 irqfd。
 *
 * 每次提交 KVM 都要等一个 SRCU 宽限期，调用方只在内容真的变了时提交。
 * “变没变”拿内存里的表比，所以内存里的表必须就是 KVM 手上那张：提交失败
 * 时改动退回去。否则同一条消息再调进来会被当成没变而不提交，irqfd 挂到
 * KVM 从没收到过的路由上。
 *
 * 加锁：lock 是最内层的锁，持有时只调 KVM ioctl，不回头拿 VMM 的别的锁。
 * 调用方可以持 io_lock 或 split_irqchip.lock 调进来。
 *
 * 参考：linux/kvm.h（KVM_SET_GSI_ROUTING、KVM_IRQFD）、
 * Documentation/virt/kvm/api.rst 的同名小节。
 */
#ifndef DEVICES_GSI_ROUTE_H
#define DEVICES_GSI_ROUTE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
#include <linux/kvm.h>

struct vmm_vm;

#define GSI_ROUTE_MAX_BASE  48     /* 默认表 40 条（16 × 2 + 8），留余量 */
#define GSI_ROUTE_MSI_BASE  24     /* MSI 段的第一个 GSI */
/* MSI 段的条数。每个 virtio 设备最多 VIRTIO_MAX_QUEUES + 1 个向量，这个数够
 * 十几个设备；KVM 自己的上限是 KVM_MAX_IRQ_ROUTES（4096） */
#define GSI_ROUTE_MAX_MSI   512

struct gsi_router {
    pthread_mutex_t lock;
    int             vm_fd;
    struct kvm_irq_routing_entry base[GSI_ROUTE_MAX_BASE];
    unsigned        nr_base;
    /* msi[i] 是 GSI GSI_ROUTE_MSI_BASE + i 的路由；前 nr_msi 条已分配 */
    struct kvm_irq_routing_entry msi[GSI_ROUTE_MAX_MSI];
    unsigned        nr_msi;
    uint64_t        commits;        /* 成功的 KVM_SET_GSI_ROUTING 次数 */
};

/* 中断控制器创建时调用：建表，装上基础段并提交，置 vm->gsi */
int  gsi_route_create(struct vmm_vm *vm, const struct kvm_irq_routing_entry *base,
                      unsigned nr);
void gsi_route_destroy(struct vmm_vm *vm);

/* 换掉整个基础段并提交（split irqchip 的 RTE 变化） */
int  gsi_route_set_base(struct vmm_vm *vm, const struct kvm_irq_routing_entry *base,
                        unsigned nr);

/* 分配一个 MSI 段的 GSI，路由先是一条全 0 的 MSI 消息，不提交（没有 irqfd
 * 挂上之前没人会用它）。返回 GSI，表满或没有表（没有内核 irqchip）时返回
 * 负的 VMM_ERR_*。分出去的 GSI 不回收：设备和 VM 同生共死。 */
int  gsi_route_msi_alloc(struct vmm_vm *vm);

/* 把 MSI 段的 gsi 设成这条消息，和表里现有的一样就不提交 */
int  gsi_route_msi_set(struct vmm_vm *vm, int gsi, uint64_t addr, uint32_t data);

/* KVM_IRQFD：assign 时 fd 被写就按 gsi 的路由注入一次；!assign 时解除 */
int  gsi_route_irqfd(struct vmm_vm *vm, int gsi, int fd, bool assign);

/* monitor 的 info irqchip */
void gsi_route_report(struct vmm_vm *vm, FILE *out);

#endif /* DEVICES_GSI_ROUTE_H */
