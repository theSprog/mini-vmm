/* include/devices/pci/@ident@_regs.h — @name@ 的编程接口，设备和 guest 驱动共用
 *
 * BAR 0 是 4 KiB 的 MMIO 寄存器区，寄存器都是 32 位，只接受对齐的 4 字节访问；别的宽度和没有
 * 定义的偏移读到 0，写入被忽略。
 */
#ifndef DEVICES_PCI_@UPPER@_REGS_H
#define DEVICES_PCI_@UPPER@_REGS_H

#define @UPPER@_VENDOR_ID    0x1234
#define @UPPER@_DEVICE_ID    @device_id@

#define @UPPER@_BAR0_SIZE    0x1000

#define @UPPER@_REG_ID       0x00        /* 只读，@UPPER@_ID_VALUE */
#define @UPPER@_REG_SCRATCH  0x04        /* 读写，写什么读到什么 */
#define @UPPER@_REG_IRQ      0x08        /* 读：挂着的中断原因。写：对应位置 1，发出中断 */
#define @UPPER@_REG_IRQ_ACK  0x0c        /* 只写：对应位清 0，全部清掉后中断撤下 */

#define @UPPER@_ID_VALUE     0x44455631  /* "1VED" */

#endif /* DEVICES_PCI_@UPPER@_REGS_H */
