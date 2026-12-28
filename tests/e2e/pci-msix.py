#!/usr/bin/env python3
# tests/e2e/pci-msix.py — MSI-X：edu 的 4 个向量各自计数，单项屏蔽、Function Mask 与 PBA 补发在真实 guest 驱动里可观察（无镜像时 SKIP）
#
#   edu 驱动以 irq_mode=msix 加载：Linux 经 MSI-X capability 找到 BAR1 里的
#     table，申请 4 个向量，/proc/interrupts 里出现 4 行 PCI-MSIX
#   eductl selftest：DMA 完成走向量 0，软件中断按所在字节走向量 1-3，每个
#     向量认领的次数和处理函数被调用的次数都与按轮数算出的值精确相等
#   eductl masktest（PCI 3.0 第 6.8.3.5 节）：单个向量屏蔽、Function Mask、
#     屏蔽期间原因被确认三种情形下，PBA 位和中断次数都对得上
#   之后换成 INTx 加载，INTA 回到线上；卸载后 MSI-X Enable 和中断全部归还
#
# 判据的来源：capability 的布局、table/PBA 的读写属性、屏蔽和补发的每条规则由
# 单元测试 pci_bus_test 逐条验证，edu 按字节分项由 edu_test 验证；这里验证的是
# Linux 的 MSI-X 实现按规范把这些机制用起来，以及屏蔽语义在真实 guest 里可观察。

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import edu_guest
import vmtest
from vmtest import Case, Guest, Suite

BDF = edu_guest.EDU_BDF
ROUNDS = 20
CYCLES = 20


def per_vector(n: int) -> str:
    # 第 r 轮（从 0 数）的软件中断位是 1 << (8 + r % 24)，落在第 1 + (r % 24) / 8
    # 个字节；DMA 完成每轮 3 次，都在向量 0
    v = [0, 0, 0, 0]
    for r in range(n):
        v[0] += 3
        v[1 + (r % 24) // 8] += 1
    return " ".join(f"+{x}" for x in v)


# 资源状态每样打一行，多了 MSI-X Enable 和 Function Mask。MSI 在 0x40（14 字节，
# 下一项 DWORD 对齐），MSI-X 在 0x50，它的 Message Control 在 0x52：bit 15 是
# Enable，bit 14 是 Function Mask。先核对 0x50 处确实是 MSI-X（ID 0x11），位置
# 不对时打 WRONGCAP 而不是读错的字节。
STATE_SH = r"""# 用法: state.sh TAG
tag=$1
D=/sys/bus/pci/devices/0000:00:01.0
echo "$tag-MOD-$(grep -c '^edu ' /proc/modules)"
echo "$tag-IRQ-$(grep -c ' edu$' /proc/interrupts)"
echo "$tag-DRV-$([ -e $D/driver ] && basename "$(readlink $D/driver)" || echo none)"
id=$(od -An -tu1 -j80 -N1 $D/config | tr -d ' ')
[ "$id" = 17 ] || echo "$tag-WRONGCAP-$id"
ctl=$(od -An -tu2 -j82 -N2 $D/config | tr -d ' ')
[ -n "$ctl" ] || exit 1
echo "$tag-MSIXEN-$(( (ctl >> 15) & 1 )) $tag-MASKALL-$(( (ctl >> 14) & 1 ))"
"""

# 加载卸载 n 次，每次跑一轮 selftest 和一次 Function Mask 测试
CYCLE_SH = r"""# 用法: cycle.sh N
set -e
n=$1
cd /root/edu || exit 1
dmesg -C
for i in $(seq "$n"); do
    insmod edu.ko irq_mode=msix || { echo "CYC-FAIL insmod $i"; break; }
    ./eductl selftest 1 > /dev/null || echo "CYC-FAIL selftest $i"
    ./eductl masktest function > /dev/null || echo "CYC-FAIL masktest $i"
    rmmod edu || { echo "CYC-FAIL rmmod $i"; break; }
done
echo "CYC-PROBE-$(dmesg | grep -c '/dev/edu0, irqs [0-9]*-[0-9]* (MSI-X, 4 vectors)')"
dmesg -t --level=err,warn > /tmp/messages
grep -v -e 'taints kernel' -e 'module verification failed' /tmp/messages > /tmp/warn || [ $? = 1 ]
echo "CYC-DMESG-WARN-$(wc -l < /tmp/warn)"
sed "s/^/CYC-DMESG /" /tmp/warn
"""


def state(c: Case, g: Guest, tag: str, enabled: int) -> None:
    driver = "edu" if enabled else "none"
    c.eq(tag, g.out(f"bash /root/edu/state.sh {tag}").splitlines(), [
        f"{tag}-MOD-{enabled}", f"{tag}-IRQ-{4 * enabled}", f"{tag}-DRV-{driver}",
        f"{tag}-MSIXEN-{enabled} {tag}-MASKALL-0",
    ])


def check_cases(t: Suite, g: Guest) -> None:
    bdf = re.escape(BDF)
    ctl = "/root/edu/eductl"
    with t.case("guest 编出驱动，以 MSI-X 加载：4 个向量，table 在 BAR1，资源看得见") as c:
        g.run("cd /root/edu && make", timeout=180)
        g.run("insmod /root/edu/edu.ko irq_mode=msix")
        c.match(g.out("dmesg"), rf"edu {bdf}: /dev/edu0, irqs [0-9]+-[0-9]+ "
                                r"\(MSI-X, 4 vectors\), BAR0 \[mem 0x[0-9a-f]+-0x[0-9a-f]+\]")
        irqs = g.out("cat /proc/interrupts")
        for v in range(4):
            c.match(irqs, rf"PCI-MSIX-{bdf} +{v}-edge +edu$")
        c.has(g.log, "pci 00:01.0 edu MSI-X: 4 entries, table BAR1+0x0, PBA BAR1+0x800")
        c.match(g.log, r"pci 00:01\.0 edu: MSI-X enabled, 4 entries")
        state(c, g, "LOADED", 1)

    with t.case(f"每个向量独立计数：{ROUNDS} 轮，DMA 完成在向量 0，"
                "软件中断按字节分到向量 1-3") as c:
        c.eq("selftest", g.out(f"{ctl} selftest {ROUNDS}", timeout=120),
             f"selftest: {ROUNDS} rounds ok (MSI-X), irqs +{4 * ROUNDS}, dma +{3 * ROUNDS}, "
             f"per vector {per_vector(ROUNDS)}")

    with t.case("单个向量屏蔽：屏蔽期间只置 PBA 位、不发消息，解除屏蔽补发一条并清 PBA") as c:
        expected = [
            "masktest vector 1: masked pba 0x2 calls +0 +0 +0 +0; "
            "after pba 0x0 calls +0 +1 +0 +0",
            "masktest vector 2: masked pba 0x4 calls +0 +0 +0 +0; "
            "after pba 0x0 calls +0 +0 +1 +0",
            "masktest vector 3: masked pba 0x8 calls +0 +0 +0 +0; "
            "after pba 0x0 calls +0 +0 +0 +1",
        ]
        for v, line in enumerate(expected, 1):
            c.eq(f"vector {v}", g.out(f"{ctl} masktest vector {v}").splitlines(), [line, "masktest vector: ok"])

    with t.case("Function Mask：三个向量同时只记 pending，清掉后各补发一条，"
                "各自的 Mask 位不受影响") as c:
        c.eq("function mask", g.out(f"{ctl} masktest function").splitlines(), [
            "masktest function: masked pba 0xe calls +0 +0 +0 +0; after pba 0x0 calls +0 +1 +1 +1",
            "masktest function: ok",
        ])
        state(c, g, "FMASK", 1)

    with t.case("屏蔽期间原因被确认：PBA 位跟着清掉，解除屏蔽后不补发") as c:
        expected = [
            "masktest acked 1: masked pba 0x2 calls +0 +0 +0 +0; "
            "acked pba 0x0; after pba 0x0 calls +0 +1 +0 +0",
            "masktest acked 3: masked pba 0x8 calls +0 +0 +0 +0; "
            "acked pba 0x0; after pba 0x0 calls +0 +0 +0 +1",
        ]
        for v, line in zip((1, 3), expected, strict=True):
            c.eq(f"acked {v}", g.out(f"{ctl} masktest acked {v}").splitlines(), [line, "masktest acked: ok"])
        c.match(g.out(f"{ctl} info"), r"^mode MSI-X irqs [0-9]+ dma_done [0-9]+ int_status 0x0 vectors 4 ")

    with t.case("卸载后 MSI-X Enable 和中断归还，INTx 与 MSI 照常工作") as c:
        g.run("rmmod edu")
        state(c, g, "UNLOADED", 0)
        c.has(g.log, "pci 00:01.0 edu: MSI-X disabled, interrupts go to INTA")
        g.run("insmod /root/edu/edu.ko irq_mode=intx")
        c.eq("INTx", g.out(f"{ctl} selftest 4", timeout=120), "selftest: 4 rounds ok (INTx), irqs +16, dma +12")
        g.run("rmmod edu && insmod /root/edu/edu.ko irq_mode=msi")
        msi_mask = g.run(f"{ctl} masktest function", check=False)
        c.eq("masktest under MSI exit code", msi_mask.rc, 1)
        c.has(msi_mask.err, "EDU_IOC_MASKTEST: Operation not supported")
        g.run("rmmod edu")

    with t.case(f"加载卸载 {CYCLES} 次：每次都拿到 4 个向量，计数和屏蔽测试都通过，"
                "没有内核告警") as c:
        cycle = g.out(f"bash /root/edu/cycle.sh {CYCLES}", timeout=300)
        c.eq("cycle report", cycle.splitlines(), [f"CYC-PROBE-{CYCLES}", "CYC-DMESG-WARN-0"])
        state(c, g, "AFTER", 0)

    with t.case("VMM 侧没有丢消息，也没有非法的 table 访问") as c:
        g.start("systemctl poweroff")
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.log, "not delivered")
        c.lacks(g.log, "table and PBA take aligned")
        c.lacks(g.log, "pci_msix_notify(")


def auto_tests(t: Suite) -> None:
    t.setup()
    if not t.paths.initrd:
        return
    t.head("edu 驱动以 MSI-X 加载，多向量计数与屏蔽语义")
    g = edu_guest.prepare(t, "pci-msix 用例",
                          {"/root/edu/state.sh": STATE_SH, "/root/edu/cycle.sh": CYCLE_SH})
    if g is None:
        return
    check_cases(t, g)

def manual_guide() -> None:
    vmtest.guide(
        "在 Arch guest 里用 MSI-X 加载驱动，观察屏蔽和补发",
        "cp --sparse=always arch-image/disk.img /path/to/copy.img\n"
        "# 把 tools/guest/edu/ 下的文件和 include/devices/pci/edu_regs.h 放进 guest 的同一个"
        "目录（例如 scp，或在 host 上用 debugfs -w 写进镜像副本）\n"
        "./build/vmm --mode linux --smp 2 --mem 1G --device edu \\\n"
        "    --device ahci,drive=d0 --drive id=d0,file=/path/to/copy.img \\\n"
        "    --initrd arch-image/initramfs-linux.img \\\n"
        "    --append \"root=UUID=$(blkid -p -o value -s UUID /path/to/copy.img) rw\" "
        "arch-image/vmlinuz-linux\n"
        "# guest 里：\n"
        "make && insmod edu.ko irq_mode=msix\n"
        "grep edu /proc/interrupts\n"
        "./eductl selftest 24 && ./eductl masktest vector 2 && ./eductl masktest function && "
        "./eductl info",
        "/proc/interrupts 有 4 行 PCI-MSIX-0000:00:01.0 0..3-edge edu；selftest 打印 "
        "'per vector +72 +8 +8 +8'；masktest vector 2 打印 'masked pba 0x4 calls +0 +0 +0 +0; "
        "after pba 0x0 calls +0 +0 +1 +0' 和 'ok'")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
