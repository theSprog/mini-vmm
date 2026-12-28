# 单元测试只接到模拟的 PCI 核心和单个队列。实际接到哪条中断线、关机时整个后端的统计由整机验证。
MUTANTS = [
    dict(
        name="guest-wrong-intx",
        breaks="slot 1 INTA routes to IOAPIC input 17",
        file="src/devices/pci/e1000.c",
        old="    p->intx_pin         = 1;",
        new="    p->intx_pin         = 2;",
        suite="emu-net",
        case="INTx 经 IOAPIC 送达",
    ),
    dict(
        name="guest-rx-pauses-lost",
        breaks="the netdev total includes pauses when the guest RX ring fills",
        file="src/net/netdev.c",
        old="        t.rx_pauses  += s->rx_pauses;",
        new="        t.rx_pauses  += 0;",
        suite="emu-net",
        case="host -> guest UDP 洪泛",
    ),
]
