/* include/virtio/serial.h — virtio console 设备（--device virtio-serial-pci /
 * virtio-serial-mmio）和它上面的端口（virtconsole / virtserialport）
 *
 * 一个设备有若干个端口，每个端口是一条双向字节流，host 一侧接一个 chardev
 * （chardev/chardev.h），guest 一侧是 /dev/hvcN（console 端口）或
 * /dev/vportNpM（普通端口，guest 的 udev 按名字建 /dev/virtio-ports/<name>）。
 *
 * 队列：端口 0 用 0（receiveq）和 1（transmitq）；协商了 MULTIPORT 时 2、3
 * 是控制队列（device→driver、driver→device），端口 n（n≥1）用 2n+2、2n+3。
 * 队列数在设备创建时就定了，所以端口的上限 max_ports 也是那时定的，热插拔
 * 只是在已有的队列上启用一个端口号。VIRTIO_MAX_QUEUES 是 32，端口最多 15 个。
 *
 * 控制队列上的协议（spec 5.3.6.2）：驱动发 DEVICE_READY，设备对每个端口发
 * PORT_ADD；驱动给端口准备好接收 buffer 之后发 PORT_READY，设备再发
 * CONSOLE_PORT（console 端口）、RESIZE、PORT_NAME、PORT_OPEN（host 侧已连上）。
 * 两侧的打开状态各自独立：host 侧是 chardev 有没有连上对端，guest 侧是
 * 驱动发来的 PORT_OPEN。设备要发的控制消息先进一个队列，guest 给了控制
 * buffer 才发出去，见 serial.c。
 *
 * 不协商 MULTIPORT 时只有端口 0，它在 DRIVER_OK 时就算两侧都打开；终端
 * 大小通过 config 空间的 cols/rows 和配置变更通知告诉驱动。
 *
 * 参考：OASIS VirtIO 1.4 第 5.3 节（Console Device）；Linux
 * drivers/char/virtio_console.c。
 */
#ifndef VMM_VIRTIO_SERIAL_H
#define VMM_VIRTIO_SERIAL_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <linux/virtio_console.h>

#include "devices/device.h"
#include "virtio/virtio.h"

/* (15 + 1) * 2 = VIRTIO_MAX_QUEUES */
#define VSER_MAX_PORTS    15
#define VSER_QUEUE_SIZE   128
#define VSER_CTRL_RXQ     2
#define VSER_CTRL_TXQ     3
/* 一个端口最多同时排着 6 种消息（ADD、CONSOLE_PORT、RESIZE、NAME、OPEN，
 * 加上同一端口号上一个端口的 REMOVE），同种消息合并，所以队列不会满 */
#define VSER_FIFO         (6 * VSER_MAX_PORTS)
/* 端口名最长 255 字节：guest 拿它做 /dev/virtio-ports/ 下的文件名 */
#define VSER_NAME_MAX     255
/* 一次回调最多发送多少个 chain，理由同 virtio-rng 的 VIRTIO_RNG_BATCH */
#define VSER_TX_BATCH     64

struct chardev;
struct virtio_serial;

struct vser_port {
    struct virtio_serial *bus;      /* attach 之后有效 */
    const char *dev_id;             /* --device 的 id=，可能为 NULL */
    unsigned    nr;
    bool        console;
    char       *name;               /* 可能为 NULL */
    struct chardev *chr;            /* 可能为 NULL：输出丢弃，没有输入 */
    /* 属性，attach 时解析 */
    char       *bus_name;           /* bus= 去掉 ".0"，没写时为 NULL */
    int         want_nr;            /* nr=，没写时为 -1 */

    /* guest 一侧，设备复位时清掉 */
    bool        add_sent;           /* 驱动知道这个端口：PORT_ADD 已经交给它，或者它说过 READY */
    bool        ready;              /* 驱动发了 PORT_READY 1 */
    bool        guest_open;         /* 驱动发了 PORT_OPEN 1 */
    uint32_t    tx_off;             /* 发送队列头一个 chain 已经写出的字节 */
    bool        tx_wait;            /* chardev 写不下，等它可写；console 端口不等 */
    /* host 一侧 */
    bool        host_open;
    uint16_t    cols, rows;         /* console 端口的终端大小，0 表示不知道 */

    uint64_t    rx_bytes, tx_bytes, tx_dropped;
};

struct vser_msg {
    uint32_t id;
    uint16_t event, value;
};

struct virtio_serial {
    struct virtio_dev vd;
    struct virtio_console_config config;    /* 小端 */
    const char *dev_id;
    unsigned    max_ports;
    bool        multiport_prop;
    struct virtio_serial *next;             /* 进程内的设备表，端口按 bus= 找 */

    struct vser_port *ports[VSER_MAX_PORTS];
    /* 协商结果和驱动状态，设备复位时清掉 */
    bool        multiport;
    bool        f_size;
    bool        driver_ready;               /* 驱动可以收控制消息了 */
    struct vser_msg fifo[VSER_FIFO];
    unsigned    fifo_head, fifo_len;

    uint64_t    ctrl_dropped;               /* 控制 buffer 太短而丢掉的消息 */
    struct vq_seg seg[VSER_QUEUE_SIZE];
};

/* 填好 s->vd，之后交给某个 transport 挂载。s 已清零 */
void virtio_serial_init(struct virtio_serial *s, const char *name, unsigned max_ports,
                        bool multiport);

/* 把端口接到 s 上：分配端口号、登记 chardev 的前端。失败时已打印原因 */
int  vser_port_plug(struct virtio_serial *s, struct vser_port *p);
/* 撤掉端口，驱动看到 PORT_REMOVE */
void vser_port_unplug(struct vser_port *p);

/* monitor 的 info virtio-serial */
void virtio_serial_report(FILE *f);
struct monitor;
int  virtio_serial_monitor_register(struct monitor *m);

extern const struct vmm_device_type virtio_serial_pci_device_type;
extern const struct vmm_device_type virtio_serial_mmio_device_type;
extern const struct vmm_device_type virtconsole_device_type;
extern const struct vmm_device_type virtserialport_device_type;

#endif /* VMM_VIRTIO_SERIAL_H */
