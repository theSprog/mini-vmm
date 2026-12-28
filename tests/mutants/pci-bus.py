# tests/mutants/pci-bus.py — 里程碑 pci-bus 的源码变异体，由 tests/mutate.py 读取
#
# BAR 路由、PCI0 窗口和 _PRT 的中断路由只有让真实 guest 枚举总线、读写
# BAR 才看得出来，所以这里全是 e2e mutant（suite=）：
#   tests/mutate.py pci-bus

PCI = "src/pci/pci.c"
ACPI = "src/boot/acpi.c"

MUTANTS = [
    dict(
        name="mmio-bar-off-by-one-page",
        breaks="a BAR responds at the address the guest wrote into its configuration space",
        file=PCI,
        old="    } else {\n"
            "        space = VMM_IO_MMIO;\n"
            "        on    = cmd & PCI_COMMAND_MEMORY;\n"
            "        base  = v & PCI_BASE_ADDRESS_MEM_MASK;\n"
            "    }\n",
        new="    } else {\n"
            "        space = VMM_IO_MMIO;\n"
            "        on    = cmd & PCI_COMMAND_MEMORY;\n"
            "        base  = (v & PCI_BASE_ADDRESS_MEM_MASK) + 0x1000;\n"
            "    }\n",
        suite="pci-bus",
        case="BAR 路由：MMIO 和 IO 落到同一个设备，改写 BAR 后跟着走，关 decode 后都不响应",
    ),
    dict(
        name="pci0-window-starts-late",
        breaks="the DSDT PCI0 window covers the firmware-assigned BARs",
        file=ACPI,
        old="    res_dword(&r, RES_TYPE_MEMORY, RES_MEM_RW_UNCACHED,\n"
            "              (uint32_t)PCI_MMIO_WINDOW_START,\n",
        new="    res_dword(&r, RES_TYPE_MEMORY, RES_MEM_RW_UNCACHED,\n"
            "              (uint32_t)PCI_MMIO_WINDOW_START + 0x1000000,\n",
        suite="pci-bus",
        case="DSDT 描述 PCI0 的窗口，BAR 原样收下，不重新分配",
    ),
    dict(
        name="prt-gsi-shifted",
        breaks="the ACPI _PRT routes slot 1 INTA to GSI 17, the same as the MP table",
        file=ACPI,
        old="            aml_int(a, (uint64_t)pci_intx_gsi(slot, pin));\n",
        new="            aml_int(a, (uint64_t)(pci_intx_gsi(slot, pin) + 1));\n",
        suite="pci-bus",
        case="INTx：ACPI 启动经 _PRT 分到 GSI 17",
    ),
]
