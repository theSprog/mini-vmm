#!/usr/bin/env python3
# tests/e2e/edu-dev.py — edu 教学设备：Arch guest 里编译自己的驱动，DMA 与 INTx/MSI 闭环，加载卸载 100 次资源配平（无镜像时 SKIP）
#
#   Arch guest 用镜像里的 linux-headers 编译 tools/guest/edu 的驱动和 eductl
#   驱动探测 edu 设备：映射 BAR0、申请中断、注册 /dev/edu0
#   MSI 和 INTx 两种中断下各跑 eductl selftest：DMA 双向搬运，经 MMIO 窗口
#     独立核对内容；每一步都等完成中断，中断数和 DMA 完成数按轮数精确相等
#   卸载后模块、字符设备、中断、BAR 占用、Bus Master、MSI Enable 全部归还
#   加载卸载 100 次（MSI/INTx 交替）：每次探测结果一致，DMA tracepoint 记下
#     的一致性分配和释放次数配平；漏掉 dma_free_coherent 的驱动副本在同一个
#     判据下配不平，证明这个判据真能抓到泄漏
#
# 判据的来源：寄存器语义、DMA 的三种结果、MSI 什么时候发、复位丢弃命令由单元测试
# edu_test 逐条验证；这里验证的是一个真实的 Linux 驱动按规范把设备用起来，以及
# DMA tracepoint 记下的分配与释放次数。

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import edu_guest
import vmtest
from vmtest import Case, Guest, Suite

BDF = edu_guest.EDU_BDF
INTX_GSI = edu_guest.EDU_INTX_GSI
ROUNDS = 20
CYCLES = 100
LEAK_CYCLES = 10

# guest 里加载卸载 n 次，MSI 和 INTx 交替，每次跑一轮 selftest。tracepoint
# dma:dma_alloc / dma:dma_free 只记这台设备（按 device 名过滤）上的一致性
# 分配和释放，计数配平说明每次 probe 分配的 DMA 缓冲区都在 remove 里还了。
# 脚本和驱动一起写进镜像，正式驱动和漏掉释放的对照副本用同一份脚本。
CYCLE_SH = r"""# 用法: cycle.sh KO N TAG
set -e
ko=$1 n=$2 tag=$3
T=/sys/kernel/tracing
BDF=0000:00:01.0
cd /root/edu || exit 1
echo 0 > $T/tracing_on
echo > $T/trace
for e in dma_alloc dma_free; do
    echo "device == \"$BDF\"" > $T/events/dma/$e/filter
    echo 1 > $T/events/dma/$e/enable
done
echo 1 > $T/tracing_on
dmesg -C
for i in $(seq "$n"); do
    m=msi
    [ $((i % 2)) = 0 ] && m=intx
    insmod "$ko" irq_mode=$m || { echo "$tag-FAIL insmod $i"; break; }
    ./eductl selftest 1 > /dev/null || echo "$tag-FAIL selftest $i $m"
    rmmod edu || { echo "$tag-FAIL rmmod $i"; break; }
done
echo 0 > $T/tracing_on
for e in dma_alloc dma_free; do
    echo 0 > $T/events/dma/$e/enable
    echo 0 > $T/events/dma/$e/filter
done
echo "$tag-ALLOC-$(grep -c ' dma_alloc: ' $T/trace) $tag-FREE-$(grep -c ' dma_free: ' $T/trace)"
echo "$tag-PROBE-MSI-$(dmesg | grep -c '/dev/edu0, irq [0-9]* (MSI)') \
$tag-PROBE-INTX-$(dmesg | grep -c '/dev/edu0, irq [0-9]* (INTx)')"
# 加载树外、未签名的模块时内核各打一条，和驱动本身无关
dmesg -t --level=err,warn > /tmp/messages
grep -v -e 'taints kernel' -e 'module verification failed' /tmp/messages > /tmp/warn || [ $? = 1 ]
echo "$tag-DMESG-WARN-$(wc -l < /tmp/warn)"
sed "s/^/$tag-DMESG /" /tmp/warn
"""

# 驱动占用的每一样资源各打一行。加载时打一次，证明这些检查看得见资源；
# 卸载后再打，证明全部还回去了。pci_request_regions 占的是设备的全部 BAR：
# BAR0 和放 MSI-X table 的 BAR1，所以 /proc/iomem 里有两项。
STATE_SH = r"""# 用法: state.sh TAG
tag=$1
D=/sys/bus/pci/devices/0000:00:01.0
echo "$tag-MOD-$(grep -c '^edu ' /proc/modules)"
echo "$tag-CDEV-$([ -e /dev/edu0 ] && echo present || echo absent)"
echo "$tag-IRQ-$(grep -c ' edu$' /proc/interrupts)"
echo "$tag-IOMEM-$(grep -c ' : edu$' /proc/iomem)"
echo "$tag-DRV-$([ -e $D/driver ] && basename "$(readlink $D/driver)" || echo none)"
echo "$tag-ENABLE-$(cat $D/enable)"
# command 寄存器（偏移 4）的 bit 2 是 Bus Master；MSI capability 在 0x40，
# Message Control（0x42）的 bit 0 是 MSI Enable
cmd=$(od -An -tu2 -j4 -N2 $D/config | tr -d ' ')
msi=$(od -An -tu2 -j66 -N2 $D/config | tr -d ' ')
[ -n "$cmd" ] && [ -n "$msi" ] || exit 1
echo "$tag-BUSMASTER-$(( (cmd >> 2) & 1 )) $tag-MSIEN-$(( msi & 1 ))"
"""


def leaky_source() -> tuple[bytes, bool]:
    """edu.c with dma_free_coherent removed from remove(); False when the pattern moved.

    按文字定位那一处（前一行是 edu_teardown_irqs，probe 出错路径里的那一处前面是标号），
    找不到时返回 False，对照用例因此失败，而不是悄悄跑一个没改过的驱动。
    """
    text = (edu_guest.EDU_SRC / "edu.c").read_text()
    old = ("\tedu_teardown_irqs(e);\n"
           "\tdma_free_coherent(&pdev->dev, EDU_BUF_SIZE, e->dma_buf, e->dma_handle);\n"
           "\tpci_clear_master(pdev);\n")
    if text.count(old) != 1:
        return b"", False
    return text.replace(old, "\tedu_teardown_irqs(e);\n\tpci_clear_master(pdev);\n").encode(), True


def state(c: Case, g: Guest, tag: str) -> None:
    loaded = int(tag == "LOADED")
    node, driver = ("present", "edu") if loaded else ("absent", "none")
    c.eq(tag, g.out(f"bash /root/edu/state.sh {tag}").splitlines(), [
        f"{tag}-MOD-{loaded}", f"{tag}-CDEV-{node}", f"{tag}-IRQ-{loaded}",
        f"{tag}-IOMEM-{2 * loaded}", f"{tag}-DRV-{driver}", f"{tag}-ENABLE-{loaded}",
        f"{tag}-BUSMASTER-{loaded} {tag}-MSIEN-{loaded}",
    ])


def check_cases(t: Suite, g: Guest, leak_ok: bool) -> None:
    bdf = re.escape(BDF)
    with t.case("guest 用 linux-headers 编出模块和 eductl，vermagic 与运行中的内核一致") as c:
        g.run("cd /root/edu && make", timeout=180)
        vermagic = g.out("modinfo -F vermagic /root/edu/edu.ko")
        c.eq("vermagic", vermagic.split()[0], g.out("uname -r"))

    with t.case("探测：映射 BAR0、申请 MSI、注册 /dev/edu0，占用的资源都看得见") as c:
        g.run("insmod /root/edu/edu.ko")
        c.match(g.out("dmesg"), rf"edu {bdf}: /dev/edu0, irq [0-9]+ \(MSI\), "
                                r"BAR0 \[mem 0x[0-9a-f]+-0x[0-9a-f]+\]")
        c.match(g.out("cat /proc/interrupts"), rf"PCI-MSI-{bdf} +0-edge +edu$")
        state(c, g, "LOADED")
        c.match(g.log, r"pci 00:01\.0 edu: MSI enabled, address 0xfee[0-9a-f]{5} "
                       r"data 0x[0-9a-f]{4}")

    selftest = f"/root/edu/eductl selftest {ROUNDS}"
    counts = f"irqs +{4 * ROUNDS}, dma +{3 * ROUNDS}"
    with t.case(f"MSI：{ROUNDS} 轮 DMA 双向搬运经 MMIO 核对，每次完成都经中断确认") as c:
        c.eq("MSI", g.out(selftest, timeout=120), f"selftest: {ROUNDS} rounds ok (MSI), {counts}")
        c.lacks(g.log, "not delivered")

    with t.case("INTx：同样的闭环走 IOAPIC 引脚，电平触发") as c:
        g.run("rmmod edu && insmod /root/edu/edu.ko irq_mode=intx")
        c.match(g.out("cat /proc/interrupts"), rf"IO-APIC +{INTX_GSI}-fasteoi +edu$")
        c.has(g.log, "pci 00:01.0 edu: MSI disabled, interrupts go to INTA")
        c.eq("INTx", g.out(selftest, timeout=120), f"selftest: {ROUNDS} rounds ok (INTx), {counts}")

    with t.case("卸载：模块、字符设备、中断、BAR 占用、Bus Master、MSI Enable 全部归还") as c:
        g.run("rmmod edu")
        state(c, g, "UNLOADED")
        # cycle.sh 会清空 dmesg；驱动 dev_err 不一定到达串口。
        c.lacks(g.out("dmesg"), "DMA did not complete")

    with t.case(f"加载卸载 {CYCLES} 次：每次探测一致，一致性 DMA 分配与释放配平，"
                "之后资源全部归还") as c:
        cycle = g.out(f"bash /root/edu/cycle.sh /root/edu/edu.ko {CYCLES} CYC", timeout=300)
        c.eq("cycle report", cycle.splitlines(), [
            f"CYC-ALLOC-{CYCLES} CYC-FREE-{CYCLES}",
            f"CYC-PROBE-MSI-{CYCLES // 2} CYC-PROBE-INTX-{CYCLES // 2}",
            "CYC-DMESG-WARN-0",
        ])
        state(c, g, "AFTER")

    with t.case("对照：remove 漏掉 dma_free_coherent 的驱动，同一判据下分配和释放配不平") as c:
        c.true("STALE: edu_remove no longer matches the leaky-copy pattern", leak_ok)
        if leak_ok:
            g.run("make -C /root/edu-leak modules", timeout=180)
            leak = g.out(f"bash /root/edu/cycle.sh /root/edu-leak/edu.ko {LEAK_CYCLES} LEAK", timeout=180)
            c.match(leak, rf"^LEAK-ALLOC-{LEAK_CYCLES} LEAK-FREE-0$")
            c.lacks(leak, "LEAK-FAIL")
            c.lacks(leak, "DMA did not complete")

    with t.case("VMM 侧没有异常访问的日志") as c:
        g.start("systemctl poweroff")
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.log, "not delivered")
        c.lacks(g.log, "ignored while a command is running")
        c.lacks(g.log, "registers take aligned 32-bit access")
        c.lacks(g.console, "DMA did not complete")


def auto_tests(t: Suite) -> None:
    t.setup()
    if not t.paths.initrd:
        return
    t.head("Arch guest 里编译加载 edu 驱动")
    leak, leak_ok = leaky_source()
    files: dict[str, Path | bytes | str] = {
        "/root/edu/cycle.sh": CYCLE_SH,
        "/root/edu/state.sh": STATE_SH,
        "/root/edu-leak/Makefile": edu_guest.EDU_SRC / "Makefile",
        "/root/edu-leak/edu_ioctl.h": edu_guest.EDU_SRC / "edu_ioctl.h",
        "/root/edu-leak/edu_regs.h": vmtest.ROOT / "include" / "devices" / "pci" / "edu_regs.h",
    }
    if leak_ok:
        files["/root/edu-leak/edu.c"] = leak
    g = edu_guest.prepare(t, "edu 驱动用例", files)
    if g is None:
        return
    check_cases(t, g, leak_ok)

def manual_guide() -> None:
    vmtest.guide(
        "在 Arch guest 里自己编译、加载驱动并跑 selftest",
        "cp --sparse=always arch-image/disk.img /path/to/copy.img\n"
        "# 把 tools/guest/edu/ 下的文件和 include/devices/pci/edu_regs.h 放进 guest 的同一个"
        "目录（例如 scp，或在 host 上用 debugfs -w 写进镜像副本）\n"
        "./build/vmm --mode linux --smp 2 --mem 1G --device edu \\\n"
        "    --device ahci,drive=d0 --drive id=d0,file=/path/to/copy.img \\\n"
        "    --initrd arch-image/initramfs-linux.img \\\n"
        "    --append \"root=UUID=$(blkid -p -o value -s UUID /path/to/copy.img) rw\" "
        "arch-image/vmlinuz-linux\n"
        "# guest 里：\n"
        "make && insmod edu.ko            # irq_mode=intx 改用 INTx\n"
        "./eductl selftest 100 && ./eductl info",
        "dmesg 有 'edu 0000:00:01.0: /dev/edu0, irq N (MSI)'；selftest 打印 "
        "'selftest: 100 rounds ok (MSI), irqs +400, dma +300'")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
