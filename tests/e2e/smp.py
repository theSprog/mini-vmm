#!/usr/bin/env python3
# tests/e2e/smp.py — SMP：多 vCPU 启动、CPUID 拓扑、停机
#
#   SMP：每 vCPU 一个线程、CPUID 拓扑、AP 经 INIT/SIPI 启动、
#   任一 vCPU 触发的停机能让所有 vCPU 线程退出
#
# 可选环境变量：
#   SMP_MANY=16   多 vCPU 用例的 vCPU 数（默认 16，上限 VMM_MAX_VCPUS）
#
# 判据的来源：guest 内核的启动日志与 /proc/cpuinfo、sysfs 的拓扑视图，
# 以及 cpuidprobe 直接读到的每个 vCPU 的原始 CPUID 拓扑字段。期望值按
# 1 socket × n core × 1 thread、APIC ID = vCPU 序号从规范推出来，和
# src/smp.c 的实现无关：
#   CPUID.1:EBX[31:24] = i，[23:16] = n
#   0xB 子叶 0 SMT：移位 0、1 个处理器、类型 1（ECX = 0 | 1<<8 = 256）
#       子叶 1 Core：移位 ceil(log2 n)、n 个、类型 2（ECX = 1 | 2<<8 = 513）
#       子叶 2 终止：类型 0（ECX = 2），每个子叶 EDX = i
#   0x80000008:ECX = ApicIdSize<<12 | (n-1)
#   0x8000001E = EAX i、EBX i（核号 i、每核 1 线程）、ECX 0（单节点）
#   0x8000001D 的 L3 由 n 个线程共享
# guest 内核会用后读的叶子覆盖先读的（0xB 的 EDX 盖掉 CPUID.1 的 APIC ID），
# 只看 /proc/cpuinfo 时，被盖住的字段填错了也看不出来，所以逐项比原始值。
# host 的最大基本叶小于 0xB 时 KVM 不给 0xB，guest 也读不到它。

import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import vmtest
from vmtest import Case, Guest, Suite

SERIAL64 = str(vmtest.ROOT / "build" / "serial64.bin")
MEM = "512M"
SMP = 4
# 并行启动（guest 的 CONFIG_HOTPLUG_PARALLEL）会把所有 AP 一起踢醒，它们
# 随后一起抢实模式跳板的那把锁（Linux arch/x86/realmode/rm/
# trampoline_64.S 的 tr_lock）。4 个 vCPU 压不到这条路径，用一个大一些的
# 数再跑一遍。VMM_MAX_VCPUS 是 32，host 物理核少于这个数也没关系，超卖
# 只是慢一点。
SMP_MANY = int(os.environ.get("SMP_MANY", "16"))
MEM_MANY = "1024M"


def check_topology(c: Case, probe: str, n: int) -> None:
    order = 0
    while (1 << order) < n:
        order += 1
    level = 0
    for line in Path("/proc/cpuinfo").read_text().splitlines():
        if line.startswith("cpuid level"):
            level = int(line.split(":", 1)[1])
            break
    for i in range(n):
        if level >= 11:
            b = f"B0=0,1,256,{i} B1={order},{n},513,{i} B2=0,0,2,{i}"
        else:
            b = "B0=- B1=- B2=-"
        want = (f"CPUID-{i} L1={i},{n} {b} "
                f"E8={(order << 12) | (n - 1)} E1E={i},{i},0 L3={n}")
        c.has(probe, want)


def param_cases(t: Suite) -> None:
    t.head("参数校验")

    with t.case("--smp > 1 只能配合 --mode linux") as c:
        p = t.start("smp-long64", t.paths.vmm, "--mode", "long64", "--smp", "2", SERIAL64)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--smp > 1 requires --mode linux")

    with t.case("--smp 越界给出明确报错") as c:
        p = t.start("smp-zero", t.paths.vmm, "--mode", "linux", "--smp", "0", SERIAL64)
        c.eq("exit code", p.wait(), 1)
        c.has(p.err, "--smp must be an integer in 1..32")


def panic_case(t: Suite, g: Guest) -> None:
    t.head("SMP 启动")

    # panic 发生在哪个 vCPU 上不确定，i8042 reset 由它触发，其余 vCPU
    # 必须被 vm_request_stop() 踢出 KVM_RUN，否则 VMM 挂住直到 timeout。
    # rdinit=/nonexistent 让内核在 initramfs 里找不到 init，从而 VFS panic
    with t.case(f"{SMP} vCPU 启动到 VFS panic 并经 i8042 reset 全部退出") as c:
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, f"MP table @ GPA 0x9fc00: {SMP} CPU(s), IOAPIC id {SMP}")
        c.has(g.log, f"{SMP} vCPU thread(s) running")
        c.has(g.console, f"CPU topo: Allowing {SMP} present CPUs plus 0 hotplug CPUs")
        c.has(g.console, f"smp: Brought up 1 node, {SMP} CPUs")
        c.has(g.log, "guest requested reset via i8042")
        # AP 唤醒失败、APIC ID 和固件表对不上、TSC 不同步的典型报错
        c.lacks(g.console, "failed to report alive state")
        c.lacks(g.console, "do_boot_cpu failed")
        c.lacks(g.console, "APIC ID mismatch")
        c.lacks(g.console, "TSC synchronization")
        c.lacks(g.log, "stopped with error")
        c.lacks(g.log, "SHUTDOWN")


def sigmask_case(t: Suite, g: Guest) -> None:
    # 信号掩码会被子进程继承，有的启动器（pasta 就是一个）阻塞了 SIGUSR1 再
    # exec 子进程。VMM 只装处理函数而不解除阻塞时，踢 vCPU 的 SIGUSR1 一直
    # 挂在 pending 里，HLT 中的 AP 不会醒，VMM 挂住直到 timeout。
    # 外层用 python 阻塞掩码后 exec sh，sh 的 exec 保留掩码，VMM 因此继承它
    with t.case(f"父进程阻塞 SIGUSR1 时，{SMP} vCPU 照样在 reset 后全部退出") as c:
        c.eq("exit code", g.wait_exit(), 0)
        c.has(g.log, "guest requested reset via i8042")


def topo_case(t: Suite, g: Guest) -> None:
    with t.case(f"{SMP} vCPU initramfs：nproc + 拓扑 + poweroff") as c:
        nproc = g.out("nproc")
        apic = g.out("sed -n 's/^apicid.*: //p' /proc/cpuinfo").splitlines()
        core = g.out("sed -n 's/^core id.*: //p' /proc/cpuinfo").splitlines()
        pkg = g.out("sed -n 's/^physical id.*: //p' /proc/cpuinfo | sort -u").splitlines()
        l3 = g.out("cat /sys/devices/system/cpu/cpu0/cache/index3/shared_cpu_list")
        l2 = g.out("cat /sys/devices/system/cpu/cpu1/cache/index2/shared_cpu_list")
        probe = g.out("cpuidprobe")
        c.eq("exit code", g.poweroff(), 0)
        c.match(g.console, r"mini-vmm initramfs: Linux [0-9]+\.[0-9]+")
        c.eq("nproc", nproc, str(SMP))
        # 拓扑：1 socket × 4 core × 1 thread，APIC ID = vcpu id
        c.eq("APIC IDs", apic, ["0", "1", "2", "3"])
        c.eq("core IDs", core, ["0", "1", "2", "3"])
        c.eq("package IDs", pkg, ["0"])
        c.eq("L3 shared CPUs", l3, "0-3")
        c.eq("L2 shared CPUs", l2, "1")
        check_topology(c, probe, SMP)
        c.has(g.log, "guest requested poweroff via ACPI S5")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "stopped with error")


def many_case(t: Suite) -> None:
    t.head(f"多 vCPU（{SMP_MANY}）")

    with t.case(f"{SMP_MANY} vCPU：全部上线 + LLC 域 + poweroff") as c:
        g = t.vmm("many", smp=SMP_MANY, mem=MEM_MANY)
        nproc = g.out("nproc")
        pkg = g.out("sed -n 's/^physical id.*: //p' /proc/cpuinfo | sort -u").splitlines()
        l3a = g.out("cat /sys/devices/system/cpu/cpu0/cache/index3/shared_cpu_list")
        l3b = g.out(f"cat /sys/devices/system/cpu/cpu{SMP_MANY - 1}/cache/index3/shared_cpu_list")
        probe = g.out("cpuidprobe")
        c.eq("exit code", g.poweroff(), 0)
        c.has(g.log, f"{SMP_MANY} vCPU thread(s) running")
        c.has(g.console, f"CPU topo: Allowing {SMP_MANY} present CPUs plus 0 hotplug CPUs")
        c.has(g.console, f"smp: Brought up 1 node, {SMP_MANY} CPUs")
        c.eq("nproc", nproc, str(SMP_MANY))
        c.eq("package IDs", pkg, ["0"])
        # AP 争跳板锁失败、APIC ID 对不上、TSC 不同步的典型报错
        c.lacks(g.console, "failed to report alive state")
        c.lacks(g.console, "do_boot_cpu failed")
        c.lacks(g.console, "APIC ID mismatch")
        c.lacks(g.console, "TSC synchronization")
        c.lacks(g.console, "Kernel panic")
        c.lacks(g.log, "stopped with error")
        check_topology(c, probe, SMP_MANY)
        # LLC 域：VMM 在 CPUID 0x8000001D 里报的是所有 vCPU 共享 L3，Zen2 之后的
        # AMD guest 按它算 LLC 域，所有 vCPU 在同一个域里。海光和 AMD Zen1 上
        # Linux 不看这个字段，直接 llc_id = apicid >> 3（cacheinfo.c 的
        # cacheinfo_hygon_init_llc_id()、cacheinfo_amd_init_llc_id()），按 8 个
        # APIC ID 一组切开，这时 VMM 的 smp_warn_llc_split() 会打印一行警告。
        # 哪一种由 host 的 CPU 型号决定，以 VMM 是否警告为准：警告了却没切开、
        # 或者切开了却没警告，都说明 VMM 对 guest 行为的判断错了。
        warned = "derives the LLC id from APIC ID bit 3" in (g.log.text + g.console.text)
        if SMP_MANY > 8 and warned:
            c.eq("L3 shared CPUs on CPU0", l3a, "0-7")
            first = (SMP_MANY - 1) // 8 * 8
            want = str(first) if first == SMP_MANY - 1 else f"{first}-{SMP_MANY - 1}"
            c.eq(f"L3 shared CPUs on CPU{SMP_MANY - 1}", l3b, want)
        else:
            c.eq("L3 shared CPUs on CPU0", l3a, f"0-{SMP_MANY - 1}")
            c.eq(f"L3 shared CPUs on CPU{SMP_MANY - 1}", l3b, f"0-{SMP_MANY - 1}")
        c.has(g.log, "guest requested poweroff via ACPI S5")


def auto_tests(t: Suite) -> None:
    setup = t.setup()
    param_cases(t)
    if not setup:
        return
    # 前三个 guest 各 512 MiB，一起引导；16 vCPU 的另开
    wrap = [sys.executable, "-c",
            "import os, signal, sys; "
            "signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGUSR1}); "
            "os.execvp(sys.argv[1], sys.argv[1:])"]
    panic = t.vmm("panic", "--no-reboot", append="rdinit=/nonexistent",
                  smp=SMP, mem=MEM)
    sigmask = t.vmm("sigmask", "--no-reboot", append="rdinit=/nonexistent",
                    smp=SMP, mem=MEM, wrap=wrap)
    topo = t.vmm("topo", smp=SMP, mem=MEM)
    panic_case(t, panic)
    sigmask_case(t, sigmask)
    topo_case(t, topo)
    many_case(t)


def manual_guide() -> None:
    vmtest.guide(
        "多线程 workload 真的跑在多个 vCPU 上",
        "./build/vmm --mode linux --smp 4 --mem 512M --initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
        "# guest 里：\n"
        "for i in 1 2 3 4; do (while :; do :; done) & done\n"
        "# 另一个 host 终端：\n"
        "top -H -p $(pgrep -x vmm)",
        "host 上 vcpu0..vcpu3 四个线程各自接近 100%；guest 里\n"
        "grep '^cpu[0-9]' /proc/stat 四个 CPU 的累计时间同步增长。")
    vmtest.guide(
        "Ctrl-A x 能停下所有 vCPU",
        "./build/vmm --mode linux --smp 4 --mem 512M --initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
        "# shell 起来后按 Ctrl-A x",
        "VMM 立即退出（不会卡在某个 AP 的 HLT 里），依次打印 vCPU 0..3 的现场，\n"
        "终端恢复 cooked 模式。")
    vmtest.guide(
        "AP 在收到 SIPI 之前不占 CPU",
        "./build/vmm --mode linux --smp 4 --mem 512M --append 'maxcpus=1' \\\n"
        "    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux\n"
        "top -H -p $(pgrep -x vmm)",
        "guest 只启动 BSP，vcpu1..vcpu3 线程阻塞在 KVM 里（KVM_MP_STATE_UNINITIALIZED），\n"
        "CPU 占用为 0；guest 里 nproc 为 1。")


if __name__ == "__main__":
    vmtest.suite_main(auto_tests, manual_guide)
