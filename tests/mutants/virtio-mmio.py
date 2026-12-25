# tests/mutants/virtio-mmio.py — 里程碑 virtio-mmio 的源码变异体，由
# tests/mutate.py 读取
#
# 判据是 VirtIO 1.3 第 4.2 节（寄存器布局、version 2、InterruptStatus/ACK、
# QueueReady、只允许对齐的 32 位控制寄存器访问、不存在的共享内存区读回全 1），
# Linux drivers/virtio/virtio_mmio.c 对发现方式的要求（命令行 IRQ 是
# request_irq 的 Linux IRQ 号，ACPI 设备按 _HID LNRO0005 绑定、中断从 _CRS 取），
# 以及 include/virtio/mmio_transport.h 的契约（窗口和 GSI 布局、ACK 后仍有
# 未清的位时补一个边沿、QueueNotify 的 ioeventfd 按队列号 datamatch）。
# 单元 mutant 由 virtio_mmio_test 和 boot_tables_test 挡住。
#
# 命令行发现方式要真实 guest 内核解析 virtio_mmio.device= 才看得出来，是
# e2e mutant（suite=），只在点名运行或带 --e2e 时跑：
#   tests/mutate.py virtio-mmio

MMIO = "src/virtio/mmio_transport.c"
ACPI = "src/boot/acpi.c"
BOOT = "src/boot/linux_boot.c"
T = ["virtio_mmio_test"]

MUTANTS = [
    dict(
        name="magic-byte-swapped",
        breaks="VirtIO 4.2.2: MagicValue reads 0x74726976 (\"virt\" little endian)",
        file=MMIO,
        old="#define MMIO_MAGIC          0x74726976u",
        new="#define MMIO_MAGIC          0x76697274u",
        tests=T,
    ),
    dict(
        name="legacy-version",
        breaks="VirtIO 4.2.2: a non-legacy device reports Version 2",
        file=MMIO,
        old="#define MMIO_VERSION        2",
        new="#define MMIO_VERSION        1",
        tests=T,
    ),
    dict(
        name="feature-select-mixed",
        breaks="VirtIO 4.2.2: DeviceFeatures shows the word picked by DeviceFeaturesSel",
        file=MMIO,
        old="        *v = virtio_get_device_features(vd, mio->device_feature_select);",
        new="        *v = virtio_get_device_features(vd, mio->driver_feature_select);",
        tests=T,
    ),
    dict(
        name="shm-reads-zero",
        breaks="VirtIO 4.2.2: SHMLen of a region that does not exist reads all ones",
        file=MMIO,
        old="#define MMIO_SHM_NONE       0xFFFFFFFFu",
        new="#define MMIO_SHM_NONE       0u",
        tests=T,
    ),
    dict(
        name="config-irq-as-queue",
        breaks="VirtIO 4.2.2: a configuration change sets InterruptStatus bit 1",
        file=MMIO,
        old="    isr_raise(to_mio(vd), MMIO_INT_CONFIG);",
        new="    isr_raise(to_mio(vd), MMIO_INT_QUEUE);",
        tests=T,
    ),
    dict(
        name="ack-clears-all",
        breaks="VirtIO 4.2.2: InterruptACK clears only the bits written",
        file=MMIO,
        old="    mio->isr &= ~bits;",
        new="    mio->isr = 0;",
        tests=T,
    ),
    dict(
        name="ack-no-new-edge",
        breaks="mmio_transport.h: bits left set after an ACK raise the line again, so an edge-triggered pin sees a new interrupt",
        file=MMIO,
        old="""    line_set(mio, false);
    if (mio->isr)
        line_set(mio, true);""",
        new="""    if (!mio->isr)
        line_set(mio, false);""",
        tests=T,
    ),
    dict(
        name="reset-keeps-interrupt",
        breaks="VirtIO 4.2.2: a device reset clears InterruptStatus and drops the line",
        file=MMIO,
        old="""    mio->isr = 0;
    line_set(mio, false);
""",
        new="",
        tests=T,
    ),
    dict(
        name="ready0-live-silent",
        breaks="disabling a live queue through QueueReady is not supported and is reported",
        file=MMIO,
        old="    else if (v != 0 || enabled)",
        new="    else if (v != 0)",
        tests=T,
    ),
    dict(
        name="ready0-never-stops",
        breaks="a driver that fails halfway through its queues stops the ones it has enabled",
        file=MMIO,
        old="        virtio_queue_disable(vd, qi);",
        new="        ;",
        tests=T,
    ),
    dict(
        name="ready0-idle-warns",
        breaks="Linux writes QueueReady 0 to idle queues on its error and teardown paths, which is no guest error",
        file=MMIO,
        old="    else if (v != 0 || enabled)",
        new="    else",
        tests=T,
    ),
    dict(
        name="addr-halves-swapped",
        breaks="VirtIO 4.2.2: the low 32 bits of each ring address are at the lower offset",
        file=MMIO,
        old="off % 0x10 != 0, v);",
        new="off % 0x10 == 0, v);",
        tests=T,
    ),
    dict(
        name="narrow-register-read",
        breaks="VirtIO 4.2.2: control registers are accessed only as aligned 32-bit words",
        file=MMIO,
        old="""    if (size == 4 && off % 4 == 0 && off < VIRTIO_MMIO_CONFIG_OFF &&
        reg_read(mio, (uint32_t)off, &v)) {""",
        new="""    if (off < VIRTIO_MMIO_CONFIG_OFF &&
        reg_read(mio, (uint32_t)off, &v)) {""",
        tests=T,
    ),
    dict(
        name="config-past-window",
        breaks="an access starting inside the config window must also end inside it",
        file=MMIO,
        old="           off - VIRTIO_MMIO_CONFIG_OFF + size <= virtio_config_window(mio->vd);",
        new="           off - VIRTIO_MMIO_CONFIG_OFF < virtio_config_window(mio->vd);",
        tests=T,
    ),
    dict(
        name="notify-any-queue",
        breaks="VirtIO 4.2.2: QueueNotify carries an existing queue index; a larger one would index past the queue array",
        file=MMIO,
        old="        if (v >= vd->nr_queues) {",
        new="        if (0) {",
        tests=T,
    ),
    dict(
        name="ioeventfd-no-datamatch",
        breaks="mmio_transport.h: all queues share one QueueNotify address, so each eventfd matches its queue index",
        file=MMIO,
        old="gpa, MMIO_NOTIFY_LEN, qi,",
        new="gpa, MMIO_NOTIFY_LEN, 0,",
        tests=T,
    ),
    dict(
        name="windows-overlap",
        breaks="mmio_transport.h: device i owns window i",
        file=MMIO,
        old="    mio->base = VMM_BOARD_MMIO_START + (uint64_t)i * VIRTIO_MMIO_WINDOW;",
        new="    mio->base = VMM_BOARD_MMIO_START;",
        tests=T,
    ),
    dict(
        name="cmdline-gsi-above-15",
        breaks="mmio_transport.h: the guest pre-allocates only IRQ descriptors 0-15, so command-line devices take ISA IRQs",
        file=MMIO,
        old="    mio->gsi  = mio->cmdline ? isa_irqs[i] : (uint8_t)(VIRTIO_MMIO_ACPI_GSI + i);",
        new="    mio->gsi  = (uint8_t)(VIRTIO_MMIO_ACPI_GSI + i);",
        tests=T,
    ),
    dict(
        name="device-limit-off-by-one",
        breaks="mmio_transport.h: IOAPIC pins 20-23 leave room for four devices",
        file=MMIO,
        old="    if (i >= BOOT_VIRTIO_MMIO_MAX) {",
        new="    if (i > BOOT_VIRTIO_MMIO_MAX) {",
        tests=T,
    ),
    dict(
        name="config-overflows-window",
        breaks="mmio_transport.h: the device configuration starts at 0x100 and must fit the 4KiB window",
        file=MMIO,
        old="    if (VIRTIO_MMIO_CONFIG_OFF + virtio_config_window(vd) > VIRTIO_MMIO_WINDOW) {",
        new="    if (0) {",
        tests=T,
    ),
    dict(
        name="dsdt-edge-trigger",
        breaks="the ACPI-described line is level triggered so a pending InterruptStatus keeps it asserted",
        file=ACPI,
        old="    aml_byte(&r, 0x01);\n    aml_byte(&r, 1);                        /* 中断个数 */",
        new="    aml_byte(&r, 0x03);\n    aml_byte(&r, 1);                        /* 中断个数 */",
        tests=["boot_tables_test"],
    ),
    dict(
        name="dsdt-lists-cmdline-devices",
        breaks="a device described on the kernel command line must not be probed a second time through ACPI",
        file=ACPI,
        old="        if (!devs->virtio_mmio[i].cmdline)\n",
        new="",
        tests=["boot_tables_test"],
    ),
    dict(
        name="cmdline-device-dropped",
        breaks="discovery=cmdline devices reach the guest as virtio_mmio.device=<size>@<base>:<irq>",
        file=BOOT,
        old="        if (m->cmdline)\n            n += (size_t)snprintf",
        new="        if (0)\n            n += (size_t)snprintf",
        suite="virtio-mmio",
        case="两种发现方式的 virtio-blk-mmio",
    ),
]
