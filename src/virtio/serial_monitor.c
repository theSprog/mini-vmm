/* src/virtio/serial_monitor.c — monitor 的 info virtio-serial
 *
 * 和 serial.c 分开放：serial.c 被单元测试单独链接，那里没有 monitor。 */
#include "vmm.h"
#include "monitor.h"
#include "virtio/serial.h"

static int info_virtio_serial(struct mon_req *req, int argc, char **argv)
{
    (void)argc; (void)argv;
    virtio_serial_report(mon_out(req));
    return MON_OK;
}

int virtio_serial_monitor_register(struct monitor *m)
{
    const struct mon_cmd c = {
        "virtio-serial", "", "ports of each virtio-serial device and their state",
        0, 0, info_virtio_serial, NULL,
    };

    return monitor_register(m, MON_INFO, &c);
}
