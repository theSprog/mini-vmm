/* include/devices/platform/serial8250.h — 16550A UART 模拟
 *
 * 只模拟 Linux 8250 驱动真正会碰到的那部分寄存器语义：
 *   - THR 写出字符，去向有两种，见 serial8250_init
 *   - LSR 的 THRE、TEMT 说明发送一侧还能不能接着写、写出的是否都离开了
 *   - IIR/FCR 让驱动的 autoconfig 把我们识别成 16550A
 *   - MCR.LOOP 回环：autoconfig 会做回环自检，不实现的话端口被判为不存在
 *   - SCR 可读写：autoconfig 用它判断是不是 8250 以上的芯片
 *
 * 中断通过 irq_set 回调送出去，串口自己不关心中断控制器是谁。
 * 串口载荷模式下回调可以为空（纯轮询输出）。
 */
#ifndef DEVICES_SERIAL8250_H
#define DEVICES_SERIAL8250_H

#include <stdint.h>
#include <stdbool.h>

#include "lock.h"

struct vmm_vm;

/* PC 上前两个串口的惯用位置，Linux 不看固件表也会去这两处探测 */
#define SERIAL_COM1_BASE 0x3f8
#define SERIAL_COM1_IRQ  4
#define SERIAL_COM2_BASE 0x2f8
#define SERIAL_COM2_IRQ  3
#define SERIAL_NR_REGS   8

#define SERIAL_RX_BUF    256
#define SERIAL_TX_BUF    4096
/* 16550A 的发送 FIFO 深度。驱动看到 THRE 就一口气写这么多，中间不再看 LSR */
#define SERIAL_TX_FIFO   16

struct serial8250 {
    /* 寄存器 */
    uint8_t ier;
    uint8_t iir;
    uint8_t fcr;
    uint8_t lcr;
    uint8_t mcr;
    uint8_t msr;
    uint8_t scr;
    uint8_t dll;
    uint8_t dlm;

    /* 接收 FIFO：由 I/O 线程（chardev 的前端回调）写入，guest 读 RBR 取出。
     * 满了就少收，输入留在送进来的一方，FIFO 腾出空间后经 rx_space 通知它
     * 接着送：host 一次送来的输入比 FIFO 长时一个字节也不丢 */
    uint8_t  rx_buf[SERIAL_RX_BUF];
    uint32_t rx_head;
    uint32_t rx_tail;

    /* THRE 中断挂起：写 THR 后置位，读 IIR 拿到这个中断后清零 */
    bool thri_pending;
    int  irq_level;

    /* guest 的输出。out_fd 不是 -1 时直接写进去；是 -1 时留在 tx_buf 里等
     * serial8250_take_output 来取，剩的空间不够一次 FIFO 的量就撤下 THRE，guest 自己会停下来等 */
    int      out_fd;
    uint8_t  tx_buf[SERIAL_TX_BUF];
    uint32_t tx_off, tx_len;
    /* tx_buf 从空变为非空时调用，持 lock。可以为空 */
    void (*tx_pending)(void *opaque);
    void *tx_opaque;

    /* 中断线电平回调，level=1 拉高、0 拉低 */
    void (*irq_set)(void *opaque, int irq, int level);
    void *irq_opaque;
    int   irq;

    /* guest 读走字节、清空 FIFO 或关掉回环之后调用，持 lock。可以为空 */
    void (*rx_space)(void *opaque);
    void *rx_opaque;

    struct ranked_lock lock;    /* vCPU 线程与 I/O 线程共用 */
};

/* out_fd 见结构体里的说明 */
int  serial8250_init(struct serial8250 *s, int out_fd);

/* 整机复位回调（reset.h），opaque 是 struct serial8250 * */
void serial8250_reset(void *opaque);

/* 注册到 PIO 总线 [base, base+8) */
int  serial8250_attach(struct vmm_vm *vm, struct serial8250 *s,
                       uint16_t base, int irq);

/* host 侧的输入送进接收 FIFO，返回收下的字节数（0..len）。FIFO 满了，或者
 * 处于回环模式（16550 回环时外部输入断开），就少收或不收 */
size_t serial8250_receive(struct serial8250 *s, const uint8_t *buf, size_t len);

/* 取走 guest 写出、还没有取的字节，最多 cap 个，返回个数 */
size_t serial8250_take_output(struct serial8250 *s, uint8_t *buf, size_t cap);

#endif /* DEVICES_SERIAL8250_H */
