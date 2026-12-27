/* include/boot/boot_devices.h — 装载器要告诉 guest 的板上设备
 *
 * PCI 设备由 guest 自己枚举。不在可枚举总线上的设备，guest 只能从固件表或
 * 内核命令行知道它们在哪：设备 attach 成功时在这里登记，装载 Linux 时
 * （boot/linux_boot.h）据此在 DSDT 里生成 Device 对象、往内核命令行追加参数。
 * 每次装载都重新生成，所以登记一次就覆盖整机复位之后的启动。
 */
#ifndef BOOT_BOOT_DEVICES_H
#define BOOT_BOOT_DEVICES_H

#include <stdbool.h>
#include <stdint.h>

/* 最多几个 virtio-mmio 设备，由能分给它们的中断线决定，
 * 见 virtio/mmio_transport.h */
#define BOOT_VIRTIO_MMIO_MAX 4

/* 一个 virtio-mmio 设备的寄存器窗口和中断线 */
struct boot_virtio_mmio {
    uint64_t base;
    uint32_t size;
    uint8_t  gsi;
    /* true：经内核命令行 virtio_mmio.device= 描述；false：经 DSDT 描述 */
    bool     cmdline;
};

/* virtio-iommu 自己是 PCI 设备，会被枚举到，但它管哪些设备只能从固件表（ACPI 的 VIOT）得知 */
struct boot_viot {
    bool     present;
    uint16_t iommu_bdf;
};

struct boot_devices {
    bool pvpanic;          /* --device pvpanic，见 devices/platform/pvpanic.h */
    bool com2;             /* --device isa-serial，位置见 devices/platform/serial8250.h */
    struct boot_virtio_mmio virtio_mmio[BOOT_VIRTIO_MMIO_MAX];
    unsigned nr_virtio_mmio;
    struct boot_viot viot;
};

#endif /* BOOT_BOOT_DEVICES_H */
