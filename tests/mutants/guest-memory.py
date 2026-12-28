# tests/mutants/guest-memory.py — 里程碑 guest-memory 的源码变异体，由 tests/mutate.py 读取
#
# 3GiB 以上的内存布局只有在真实 VMM 里注册 memslot、让 guest 读到 E820 之后
# 才看得出来，所以这里全是 e2e mutant（suite=）：
#   tests/mutate.py guest-memory

MEM = "src/mem.c"
ZERO = "src/boot/zeropage.c"

MUTANTS = [
    dict(
        name="split-below-3g",
        breaks="the low memslot is [0, 3GiB), the rest starts at 4GiB",
        file=MEM,
        old="    low  = ram_size < VMM_MEM_HOLE_START ? ram_size : VMM_MEM_HOLE_START;\n",
        new="    low  = ram_size < VMM_MEM_HOLE_START ? ram_size : VMM_MEM_HOLE_START - (1ULL << 30);\n",
        suite="guest-memory",
        case="--mem 5G 拆成低段和 4GiB 以上的高段",
    ),
    dict(
        name="high-slot-moved",
        breaks="the high memslot starts at GPA 4GiB, right after the MMIO hole",
        file=MEM,
        old="        r = add_ram(vm, VMM_MEM_HIGH_START, high, p + low, low);\n",
        new="        r = add_ram(vm, VMM_MEM_HIGH_START + (1ULL << 30), high, p + low, low);\n",
        suite="guest-memory",
        case="--mem 5G 拆成低段和 4GiB 以上的高段",
    ),
    dict(
        name="e820-high-slot-missing",
        breaks="every RAM memslot has its own E820 entry, so the guest can use the high RAM",
        file=ZERO,
        old="            e820_add(bp, s->gpa, s->size, E820_TYPE_RAM);\n",
        new="            ;\n",
        suite="guest-memory",
        case="5G guest：E820、PCI gap、zone Normal、MemTotal",
    ),
]
