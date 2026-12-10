/* src/pci/pci_monitor.c — monitor 的 info pci
 *
 * 和 pci.c 分开放：pci.c 被单元测试单独链接，那里没有 monitor。 */
#include <pthread.h>

#include "vmm.h"
#include "monitor.h"
#include "pci/pci.h"

static int info_pci(struct mon_req *req, int argc, char **argv)
{
    struct pci_bus *bus = mon_req_opaque(req);

    (void)argc; (void)argv;
    /* 配置空间和中断计数都在 io_lock 下更新 */
    pthread_mutex_lock(&bus->vm->io_lock);
    pci_bus_report(bus, mon_out(req));
    pthread_mutex_unlock(&bus->vm->io_lock);
    return MON_OK;
}

int pci_monitor_register(struct monitor *m, struct pci_bus *bus)
{
    const struct mon_cmd c = {
        "pci", "", "interrupt mode and message counts of each PCI device",
        0, 0, info_pci, bus,
    };

    return monitor_register(m, MON_INFO, &c);
}
