# tests/mutants/emu-blk.py — 里程碑 emu-blk 的源码变异体，由 tests/mutate.py 读取
#
# HBA 寄存器语义、命令和 PRDT 由单元测试 ahci_test 挡住，后端的参数和读写由
# blockdev_test 挡住。设备报给 guest 的 PCI ID 和关闭时报告的 I/O 错误数只有
# 整机运行才看得到，是 e2e mutant（suite=），要跑它们：
#   tests/mutate.py emu-blk

AHCI = "src/devices/pci/ahci.c"
BLK = "src/block/blockdev.c"

MUTANTS = [
    dict(
        name="e2e-device-id",
        breaks="the AHCI controller presents the device ID the VMM log names",
        file=AHCI,
        old="    p->device_id  = PCI_DEVICE_ID_AHCI;\n",
        new="    p->device_id  = 0x0004;\n",
        suite="emu-blk",
        case="ahci 驱动绑定",
    ),
    dict(
        name="e2e-error-count-hidden",
        breaks="the backend reports how many I/O errors happened when it closes",
        file=BLK,
        old="             (unsigned long long)s->flush_ops, (unsigned long long)s->errors);\n",
        new="             (unsigned long long)s->flush_ops, 0ULL);\n",
        suite="emu-blk",
        case="读出错：Linux 报 READ FPDMA QUEUED 的 UNC",
    ),
]
