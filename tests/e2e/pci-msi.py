#!/usr/bin/env python3
# tests/e2e/pci-msi.py — AHCI 的 MSI：PCI-MSI、运行中回退 INTx、非法消息的诊断
#
#   AHCI 打开 MSI 后 guest 走 PCI-MSI，读盘的每次完成都经 MSI 送达
#   guest 运行中关掉 MSI 回到 INTx、再打开切回 MSI，两种方式下读盘都正确
#   guest 把 MSI 地址或数据写坏：VMM 报出 BDF、地址、数据和原因，不静默丢弃
#
# capability 的布局、MSI Enable 与 INTx 的互斥、消息格式检查由单元测试
# pci_bus_test 验证，AHCI 什么时候发消息（AHCI 1.3.1 第 10.7.2.1 节图 22）
# 由 ahci_test 验证；这里验证没改过的 Linux 驱动真的把它们用起来了。
#
# 判据的来源：guest 的 /proc/interrupts 里 ahci 那一行的中断源类型和计数，
# 读到的 1 MiB 数据的 sha256，以及 VMM 日志里 MSI enabled/disabled 和非法
# 消息的诊断。

import hashlib
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Guest, Result, Suite

MEM = "512M"
PCIDEV = "/sys/bus/pci/devices/0000:00:01.0"
DRV = "/sys/bus/pci/drivers/ahci"
SDATTR = "/sys/class/scsi_disk/0:0:0:0"


def soft(g: Guest, cmd: str, log: list[tuple[str, Result]]) -> Result:
    r = g.run(cmd, check=False)
    log.append((cmd, r))
    return r


def read_round(g: Guest, log: list[tuple[str, Result]]) -> tuple[str, int, str]:
    # 一轮读盘：前后各读一次 ahci 那一行的中断计数，中间按 4 KiB 直读 1 MiB
    # （256 条命令，每条完成至少一次中断）。
    a = int(soft(g, "awk '/ahci/ {print $2}' /proc/interrupts", log).out.strip())
    sha = soft(g, "dd if=/dev/sda bs=4k count=256 iflag=direct 2>/dev/null | "
                  "sha256sum | cut -c1-64", log).out.strip()
    b = int(soft(g, "awk '/ahci/ {print $2}' /proc/interrupts", log).out.strip())
    irq = soft(g, "grep -a ahci /proc/interrupts | tr -s ' '", log).out.strip()
    return sha, b - a, irq


def rebind(g: Guest, msi_bus: int, log: list[tuple[str, Result]]) -> None:
    # 解绑再绑定 ahci 驱动，等新的 sda 出现。msi_bus 决定驱动 probe 时能不能
    # 申请 MSI（drivers/pci/pci-sysfs.c msi_bus_store 只影响以后的驱动）。
    # 解绑时驱动 pci_free_irq_vectors 关掉 MSI Enable，这是 guest 在运行中把
    # 设备从 MSI 切回 INTx 的真实路径。等待的信号是 /sys/block/sda 消失、再
    # 重新出现；循环没有自己的上限，卡住时由命令的 60 秒超时兜底。
    cmd = (f"echo {msi_bus} > {PCIDEV}/msi_bus; echo 0000:00:01.0 > {DRV}/unbind; "
           f"while [ -e /sys/block/sda ]; do sleep 0.1; done; "
           f"echo 0000:00:01.0 > {DRV}/bind; "
           f"until [ -e /sys/block/sda ]; do sleep 0.1; done")
    soft(g, cmd, log)


def switch_cases(t: Suite, g: Guest, want: str) -> None:
    t.head("MSI 与 INTx 之间切换")

    log: list[tuple[str, Result]] = []
    rounds = {}
    with t.case("guest 启动、两次重新绑定驱动后正常关机") as c:
        rounds["A"] = read_round(g, log)
        rebind(g, 0, log)
        rounds["B"] = read_round(g, log)
        rebind(g, 1, log)
        rounds["C"] = read_round(g, log)
        c.eq("exit code", g.poweroff(), 0)
        for cmd, r in log:
            c.eq(f"guest command exit code ({cmd[:60]})", r.rc, 0)
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log.text + g.console.text, "not delivered")

    # Linux 先写好地址和数据再置 MSI Enable（drivers/pci/msi/msi.c
    # msi_capability_init），所以打开那一刻记下的就是真正使用的消息
    with t.case("MSI capability 被驱动打开，guest 用 PCI-MSI，每次完成都送达") as c:
        c.has(g.log, "pci 00:01.0 ahci [1234:0003] class 010601, MSI capable")
        c.match(g.log, r"^\[INFO\] pci 00:01\.0 ahci: MSI enabled, address "
                        r"0xfee[0-9a-f]{5} data 0x00[1-9a-f][0-9a-f]$")
        sha, delta, irq = rounds["A"]
        c.match(irq, r"^[0-9]+: [0-9]+ PCI-MSI-0000:00:01\.0 0-edge ahci\[0000:00:01\.0\]$")
        c.true(f"MSI completion interrupts grew by {delta}", delta >= 256)
        c.eq("data read through MSI", sha, want)

    # 关掉 MSI 的那一刻，ahci 回到 INTA：_PRT 给出的 GSI 17，电平触发
    with t.case("guest 关掉 MSI 后回到 INTx，读盘照常") as c:
        c.has(g.log, "pci 00:01.0 ahci: MSI disabled, interrupts go to INTA")
        sha, delta, irq = rounds["B"]
        c.match(irq, r"^17: [0-9]+ IO-APIC 17-fasteoi ahci\[0000:00:01\.0\]$")
        c.true(f"INTx completion interrupts grew by {delta}", delta >= 256)
        c.eq("data read through INTx", sha, want)

    with t.case("重新允许 MSI 后切回 PCI-MSI，读盘照常") as c:
        sha, delta, irq = rounds["C"]
        c.match(irq, r"^[0-9]+: [0-9]+ PCI-MSI-0000:00:01\.0 0-edge ahci\[0000:00:01\.0\]$")
        c.true(f"MSI completion interrupts after re-enable grew by {delta}", delta >= 256)
        c.eq("data read after re-enabling MSI", sha, want)


def bad_msi_case(t: Suite, g: Guest, name: str, off: int, byte: int, want: str) -> None:
    # guest 用 sysfs 的 config 文件改写 MSI capability 里的一个字节，然后发一条
    # 读命令。消息发不出去，命令的完成中断就到不了，请求停在 inflight 里；
    # 等待的信号就是 inflight 变成非零，之后 VMM 日志里应当有这次丢弃的原因。
    #
    # 中断丢了之后 IS 一直是置位的，后面的完成不再改变 IS，也就不再发消息
    # （AHCI 1.3.1 图 22），驱动要等 30 秒超时才恢复，所以一种坏消息单独启动
    # 一次。关机时 sd_shutdown 会发 FLUSH 和 STANDBY 并等它们的中断，同样要
    # 等超时；事先把写缓存改成 write through、关掉 start/stop 管理
    # （drivers/scsi/sd.c sd_shutdown），关机就不再发命令。
    with t.case(name) as c:
        g.run(f"echo 'write through' > {SDATTR}/cache_type; "
              f"echo 0 > {SDATTR}/manage_system_start_stop; "
              f"echo 0 > {SDATTR}/manage_shutdown")
        g.run(f"printf '\\{byte:03o}' | dd of={PCIDEV}/config bs=1 seek={off} "
              f"conv=notrunc 2>/dev/null")
        g.run("dd if=/dev/sda of=/dev/null bs=4k count=1 skip=100 iflag=direct "
              "2>/dev/null &")
        stuck = g.out("until [ \"$(awk '{print $1 + $2}' /sys/block/sda/inflight)\" "
                      "-ge 1 ]; do sleep 0.1; done; cat /sys/block/sda/inflight | tr -s ' '")
        c.eq("exit code", g.poweroff(), 0)
        c.has(g.log, "guest requested poweroff via ACPI S5")
        inflight = stuck.split()
        c.true(f"request in flight ({stuck!r})",
               len(inflight) >= 2 and int(inflight[0]) + int(inflight[1]) >= 1)
        c.has(g.log, want)


def bad_msi_cases(t: Suite, guests: list[tuple[str, int, int, str, Guest]]) -> None:
    t.head("非法的 MSI 地址和数据")

    # Linux 给出的消息是地址 0xfee00000、数据 0x0021 这类（向量随分配变化，
    # 所以只改不随分配变化的那个字节）。偏移：capability 在 0x40，地址在
    # +4（0x44-0x47），数据在 +0xC（0x4C）。
    #
    # 目标 ID 在地址的 bit 19:12，0x45 这个字节的高 4 位是它的低 4 位。写 0xE0
    # 得到目标 0x0E：物理目标模式下是 APIC ID 14，扁平逻辑模式下是 CPU 1-3 的
    # 位图，用例只有一个 vCPU（APIC ID 0），两种模式下都没人匹配。不能写 0：
    # 64 位 Linux 只用物理目标模式（arch/x86/kernel/apic/apic_flat_64.c 只剩
    # apic_physflat），消息本来就发给 APIC ID 0，写 0 等于没改，请求照常完成，
    # 等 inflight 的循环永远等不到。
    for name, off, byte, want, g in guests:
        bad_msi_case(t, g, name, off, byte, want)


BAD_MSI = [
    ("向量写成 0x05（异常向量）：报出原因，不投递", 76, 0x05,
     "data 0x0005 not delivered: vector outside 0x10-0xfe "
     "(1 with this address/data, 1 in total)"),
    ("地址最高字节写成 0（不在中断窗口里）：报出原因，不投递", 71, 0x00,
     "not delivered: address is outside the interrupt window "
     "0xfee00000-0xfeefffff (1 with this address/data, 1 in total)"),
    ("目标 ID 写成 0x0E（没有 vCPU 匹配）：KVM 没有收下，报出原因", 69, 0xE0,
     "not delivered: no vCPU accepted it"),
]


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    if not setup:
        return
    disk = t.disk("disk.img", 64 << 20)
    disk.write_bytes(os.urandom(64 << 20))
    with open(disk, "rb") as f:
        want = hashlib.sha256(f.read(1 << 20)).hexdigest()
    # 四台 guest 各 512 MiB，一起引导（总内存 2 GiB）；每台坏消息 guest
    # 用自己的一块空盘，因为块设备文件带排他锁
    switch = t.vmm("switch", "--drive", f"id=d0,file={disk}",
                   "--device", "ahci,drive=d0", mem=MEM)
    bads = []
    for name, off, byte, diag in BAD_MSI:
        bad_disk = t.disk(f"bad-{off}.img", 64 << 20)
        g = t.vmm(f"bad-{off}", "--drive", f"id=d0,file={bad_disk}",
                  "--device", "ahci,drive=d0", mem=MEM)
        bads.append((name, off, byte, diag, g))
    switch_cases(t, switch, want)
    bad_msi_cases(t, bads)


def manual_guide() -> None:
    vmtest.guide(
        "看 guest 用的是哪种中断",
        "grep ahci /proc/interrupts                 # PCI-MSI-... 或 IO-APIC 17-fasteoi\n"
        "echo 0 > /sys/bus/pci/devices/0000:00:01.0/msi_bus   # 之后重新绑定驱动就回到 INTx",
        "VMM 日志里 'MSI enabled, address ... data ...' 是 guest 打开 MSI 时写进去的消息")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
