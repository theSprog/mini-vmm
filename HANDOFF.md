# HANDOFF.md — 接手须知

<!-- HANDOFF.md -->

这里只放挂不到某一处代码上的东西：开发环境、跨模块的约束、测试环境的坑。具体某个设备或函数为什么这样写，看它旁边的注释和对应的 `blog/` 章节；进度看 `MILESTONES.md`；工作方式看 `AGENTS.md`。

## 开发环境

项目在两台机器上开发和验证过，同一份代码两边都要能通过 `make test`。

- **海光物理机**：Hygon C86 3280，vendor string `HygonGenuine`，微架构派生自 Zen1，走 `kvm_amd`，所以 `src/arch/amd/` 同时服务 AMD 和海光。Ubuntu 22.04，host 内核 5.15，经 ssh 使用。
  - host 内核源码在 `~/china_os/linux-5.15`，查这台机器上的 KVM 行为看它。
  - 两棵树都有 `compile_commands.json` 和 clangd background index，index 由 `~/.local/bin/clangd`（clangd 22）建立。非交互 ssh 的 PATH 里是 `/usr/bin/clangd`（clangd 14），版本对不上，必须显式用 22 版。符号查询用 `~/.local/bin/clangd_query.py`，带环境变量 `CLANGD=~/.local/bin/clangd`；clangd 打开第一个文件之前不加载 index，所以先对任意 `.c` 跑一次 `outline` 再用 `symbol`。`rg` 在 `~/.local/bin/`，同样不在 ssh 的 PATH 里。
  - 远端命令超时时被中断的只是连接，远端的循环和子进程可能还在跑，事后检查有没有残留的 `vmm` 或 clangd 进程。
- **WSL2**：Arch Linux，嵌套虚拟化提供 `/dev/kvm`。host 内核是用 dotfile 里的 `wsl-kernel`（`~/dotfile/tools/scripts/wsl-kernel/`，用法见它的 README）从 Microsoft 的 WSL2 内核树自编的，`uname -r` 以 `-minivmm` 结尾；不用 WSL 自带内核，因为它的 KVM 和配置跟不上项目要用的接口（guest_memfd、IOMMUFD mock、vhost、VFIO mdev 这类）。里程碑需要新的 host 内核选项时，加进那里的 `minivmm.config`，重跑 `wsl-kernel config && wsl-kernel build && wsl-kernel install` 再 `wsl.exe --shutdown`；`wsl-kernel status` 核对运行中的内核满足这份配置。上游源码集中在 `~/upstream`（布局见它的 README），guest 内核源码是其中的 worktree `~/upstream/worktrees/linux-guest`，检出在 `tools/build_guest_kernel.sh` 钉住的 commit 上；`tools/build_guest_kernel.sh --src ~/upstream/worktrees/linux-guest` 构建到仓库的 `guest-kernel/`（已被 `.gitignore` 忽略），测试自动使用那里的 vmlinux 和 bzImage。`/dev/kvm` 是否存在取决于 Windows 侧的嵌套虚拟化状态，消失时先查 Windows 更新是否改动了 Hyper-V 的嵌套特性。
  - **在 WSL2 上读 GPU 的 PCI 配置空间可能让整台 WSL2 虚拟机卡死，连带同一台机器上的其他会话。** WSL2 里的 GPU 是 Hyper-V 半虚拟化设备（驱动 dxgkrnl），读它的配置空间要经 `_hv_pcifront_read_config` 转发给 Windows 宿主，宿主不回时这颗 CPU 关着中断空转，其他 CPU 在跨核调用里等它，整机停摆。会触发的有 host 上的 `lspci`、`setpci`，以及任何加载 NVIDIA EGL/GL vendor 的程序（它会调 `nvidia-modprobe` 扫 PCI），例如 virglrenderer、带 GL 的 QEMU 显示后端、EGL 探测程序。这里的 GPU 走 Mesa 的 d3d12 驱动，跑 GL 相关程序时设 `__EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json`，只让 glvnd 加载 Mesa；`/usr/share/glvnd/egl_vendor.d/` 里出现 NVIDIA 的 json，说明装了 nvidia-utils，它在 WSL2 上用不到。是否又撞上了这个问题，看 `journalctl -k` 里有没有调用栈停在 `_hv_pcifront_read_config` 的 soft lockup 或 RCU stall。
  - **内核动手实验在 `~/upstream/kernel-lab/`，不放在 mini-vmm 仓库里。** 常驻的 Arch 盘是 `kernel-lab/arch.img`，`kernel-lab/run.sh [profile]` 在前台启动 guest（串口输出和键盘输入都在这个窗口，stdin 直接是终端），另一个窗口用 `kernel-lab/connect.sh` ssh 进 guest，`kernel-lab/share/` 和本仓库的 `workloads/` 经 virtio-fs 出现在 guest 的 `/mnt` 和 `/workloads`，挂载参数由 `run.sh` 写在内核命令行里（`systemd.mount-extra=`），不用改盘。`run.sh` 在 `unshare -rn` 的网络 namespace 里建 tap0、配 10.0.2.1/24，dnsmasq 给 guest 发固定地址 10.0.2.2，socat 把 guest 的 22 端口暴露成 unix socket，host 侧 socat 转发 `127.0.0.1:2222`。**不要换回 pasta 的 `-t` 转发**：它用用户态 TCP 栈（TGT），guest 启动约 15 到 20 秒之后新连接会在三次握手之后卡住（pasta 日志显示 flow 建立但 guest 不 ACK 后续数据），同一个镜像用 QEMU user net 或 tap 加 dnsmasq 都不复现。盘里 `/etc/ssh/sshd_config.d/99-lab.conf` 关了 sshd 的 `PerSourcePenalties`：所有连接在 guest 看来来自同一个地址 10.0.2.1，失败或未认证的连接累计到阈值后 sshd 会拒绝新连接，表现为连上后卡在 banner exchange。也不要用短命的 ssh 探测并杀掉，那会在 guest 留下 preauth 的 sshd-session，积累到 `MaxStartups` 后新连接被丢弃；`connect.sh` 的等待只重试到 sshd 真正可用。host 的 `~/.ssh/config` 开了 `ControlMaster auto` 和 `ControlPersist 10m`，guest 重启后旧 master 连接半开，新 ssh 会复用它而卡住，所以 lab 的 ssh 调用都显式加 `-o ControlMaster=no -o ControlPath=none` 和 `ServerAliveInterval=5`；`run.sh` 启动和退出时按命令行清理旧的 socat/dnsmasq/vmm，残留的旧 socat 退出时会 unlink 同路径的 `run/ssh.sock`，把新实例的 socket 文件删掉。

**guest 内核跟上游 mainline，查 guest 行为看钉住的那个 commit。** 用最新上游而不是 LTS，是为了让 guest 侧的新行为和上游回归尽早暴露；钉住 commit 让任何时候构建出的都是同一个内核，测试期望里的 dmesg 措辞和 sysfs 取值以它为准。升级的步骤写在 `tools/build_guest_kernel.sh` 的 `KERNEL_COMMIT` 旁边。

**要回答“这在最新 KVM 上还成不成立”时用 `tools/nested_kvm.sh`。** mini-vmm 的 CPU 虚拟化全部交给 host 内核的 KVM，WSL 上的 host 内核跟随 Microsoft 的 WSL2 树，比 kvm-x86/next 落后。这个脚本用 QEMU 起一台虚拟机跑被测内核（kvm-x86/next 或打了补丁的分支），把 host 的 `/` 经 9p 只读共享进去、仓库读写共享在同一路径，在里面直接跑 `make test`，用法见 `--help`。guest 处在第三层，Linux guest 从上电到切换 clocksource 要 20 秒左右（WSL 上直接跑不到 1 秒），启动 Linux 的 e2e 用例几乎全部撞上 `guest_shell.py` 的等待超时，整套 `make test` 两小时跑不完；不启动 Linux 的 suite（unit、tables、negctl、kvm-basics、exit-stats、emu-net 等）照常通过。所以在 L1 里只跑和问题直接相关的 suite 或单个裸 payload 用例，把 Linux 用例的失败先当成慢，确认没超时再当成行为差异。L1 默认占 4G 内存，这台机器一共约 7G，同一时间只跑一台 L1。它不是日常测试环境，只在怀疑问题出在 KVM、或者要验证 KVM 补丁时用。

## guest 内核配置兼容

VMM 不能假设 guest 内核是哪一份配置：换一个 vmlinux 也要能启动，测试断言也不能写死某一份配置下的日志。下面这些配置项会让 guest 走不同的路径，改设备模型或固件表时逐条想一遍：

- `CONFIG_X86_MPPARSE`：开了才读 MP table，否则只用 ACPI MADT。两份表都要提供，内容一致（CPU 数、IOAPIC ID、ISA IRQ 到 IOAPIC pin 的映射）。
- `CONFIG_HYPERVISOR_GUEST` / `CONFIG_KVM_GUEST`：开了会启用 kvmclock，TSC 频率直接取自 KVM，不做 PIT 校准，日志里只有 `tsc: Detected ... MHz processor`；没开时走 PIT 校准。判据见 `tests/lib.sh` 的 `expect_tsc_calibrated`。
- `CONFIG_SERIAL_8250_16550A_VARIANTS`：开了会在 LCR=0x80 / 0xBF / 0xE0 下探测 EFR、NatSemi、TI16750、XScale 并调用 `size_fifo()`。串口在这些组合下都要表现得像真 16550A，`tests/unit/serial8250_test.c` 回放了整段探测。
- `CONFIG_ACPI_REDUCED_HARDWARE_ONLY`：开了 ACPICA 不访问 PM1 寄存器，关机只走 FADT 的 SLEEP_CONTROL/SLEEP_STATUS，重启走 RESET_REG。三者都已在 FADT 里提供（`src/boot/acpi.c`）。
- `CONFIG_BINFMT_SCRIPT=m`：initramfs 里的 `/init` 必须是 ELF，脚本执行不了。`tools/build_initramfs.sh` 让 `/init` 就是 busybox init。
- 驱动编成 `=m`（8250、i8042、rtc_cmos，以及后面的 e1000、ahci 等）：initramfs 里要有对应模块并加载，这是准备 initramfs 的人的责任，VMM 管不了。

arch-distro 里程碑用 Arch 官方内核作为第二份配置，正是为了持续检验这一条。

## 测试环境

- **测试要在带 pty 的环境下也跑一遍。** 通过无 pty 的 ssh 运行时 stdin 不是终端，碰不到进程组和 SIGTTOU 那类问题（见 `src/chardev/stdio.c` 的注释），而用户是在交互式终端里跑测试的。用 `python3 -c 'import pty; pty.spawn(["/bin/sh","-c","..."])'` 复现。不要用 `script` 管道，它会挂住；也不要在 pty 里用 `bash -c`，它会被用户的 profile 切到 zsh。
- **人工运行 VMM 时用 `timeout --foreground`**，不带 `--foreground` 时 VMM 会被放进后台进程组，guest 输入被禁用。
- 给 guest shell 送命令、写断言标记的规则见 `tests/README.md`。

## 观测手段

`--trace-pio` 和 `--trace-mmio` 分别记录每一次落到用户态的 PIO 和 MMIO，`tools/trace_decode.py` 负责切片和标注（用法见 `README.md`）。读 trace 时要记住：

- **VMM 只看得见自己拥有的设备。** 内核态接管的 PIC、PIT、LAPIC、IOAPIC 永远不会出现在 trace 里，“trace 里没有”不等于“guest 没访问”。
- MMIO trace 的地址列是 GPA，不是寄存器偏移。PCI 设备的 BAR 基址由 VMM 分配（`src/pci/pci.c`），guest 可以改写，以启动日志里 `pci ... BAR0 [mem ...]` 那一行为准。
- 一次完整启动加关机的 PIO 次数是判断有没有轮询超时的快速指标：某个探测循环跑满超时，次数会多出几万次。这个基线依赖 guest 内核配置和串口输出量，换内核或改设备后先用 `--summary` 重新得到基线。

## 子系统与笔记索引

改动下面这些区域之前，先读对应的章节。

| 区域 | 代码 | 笔记 |
|---|---|---|
| vCPU 运行、世界切换 | `src/vcpu.c`、`src/vm.c`、`src/arch/amd/` | `blog/01`、`blog/02` |
| guest 内存、memslot、MMIO hole、承载内存 | `src/mem.c`、`src/mem_backend.c` | `blog/13`、`blog/49` |
| 中断控制器、中断注入 | `src/devices/platform/irqchip.c`；split 模式另有 `src/devices/platform/split_irqchip.c`（主板接线、KVM 接口、补发）和 `ioapic.c`、`i8259.c` | `blog/03`、`blog/04`、`blog/35`–`38` |
| 启动流程：命令行、板级装配、装载器 | `src/config.c`、`src/machine.c`、`src/main.c`、`src/boot/linux_boot.c`、`src/boot/payload.c` | `blog/08`、`blog/09`、`blog/12` |
| boot_params、E820、MP/ACPI 表 | `src/boot/` | `blog/08`、`blog/09` |
| SMP、CPUID 拓扑、停机协调 | `src/smp.c`、`src/vcpu.c` | `blog/10`、`blog/11` |
| PIT、TSC 校准、kvmclock 的发现（hypervisor CPUID 位） | `src/devices/platform/irqchip.c`、split 模式的 `src/devices/platform/i8254.c`、`src/arch/amd/svm.c` | `blog/05`、`blog/38` |
| 16550A、RTC、i8042、ACPI PM、未注册端口 | `src/devices/platform/`、`src/boot/acpi.c`、`src/io_bus.c` | `blog/06`、`blog/07`、`blog/39`、`blog/40` |
| I/O 线程、后端 fd、加锁顺序 | `src/io/event_loop.c`、`src/chardev/stdio.c` | `blog/14` |
| exit 统计、KVM 二进制统计 | `src/exit_stats.c`、`src/kvm_stats.c`、`src/vcpu.c` 和 `src/io_bus.c` 的分发路径 | `blog/15` |
| PCI 总线、BAR 路由、PCI0 的 `_CRS`/`_PRT`、AML 编码 | `src/pci/`、`src/boot/aml.c`、`src/boot/acpi.c`、`src/boot/mptable.c` | `blog/16`、`blog/17` |
| gdb 远程协议、整机暂停、guest debug 与断点 | `src/gdb/`、`src/vcpu.c` 的 `KVM_EXIT_DEBUG`、`src/smp.c` 的 `vm_request_stop` | `blog/30` |
| monitor 协议与命令注册、vCPU 工作队列（`vcpu_queue_work`）、运行中读统计 | `src/monitor.c`、`src/monitor_cmds.c`、`src/smp.c`、`src/vcpu.c` 运行循环的 `EINTR` 分支 | `blog/34` |
| virtqueue、virtio 设备状态机、PCI transport、锁的让出 | `src/virtio/`、`src/lock.c`、`tools/payload/virtio/` | `blog/44`、`blog/45` |
| packed virtqueue（wrap counter、批量发布、event suppression），和 split 共用 `include/virtio/virtqueue.h` 的接口 | `src/virtio/virtqueue_packed.c`、`include/virtio/virtqueue_impl.h` | `blog/52` |
| virtio-blk 的请求处理、落盘语义、discard、分批与通知 | `src/virtio/blk.c`、`src/block/blockdev.c`、`tests/blk_fio.py` | `blog/46` |
| virtio-net 的收发、offload 修正、接收过滤、控制队列与环满流控 | `src/virtio/net.c`、`src/net/netdev.c`、`src/net/tap.c`、`tests/net_iperf.py` | `blog/47` |
| virtio-net 多队列：收发对与 TAP 队列的对应、控制队列位置、VQ_PAIRS_SET 与 TAP 队列的挂摘 | `src/virtio/net.c`、`src/net/netdev.c`、`src/net/tap.c` | `blog/54` |
| ioeventfd、GSI 路由表、MSI-X 的 irqfd | `src/devices/platform/gsi_route.c`、`src/pci/msi.c` 的 irqfd 部分、`src/virtio/pci_transport.c` 的 ioeventfd 部分 | `blog/48` |
| virtio MMIO transport、设备类型和 transport 的绑定、ACPI 与内核命令行两种发现方式及各自的中断线 | `src/virtio/mmio_transport.c`、`src/virtio/bind.c`、`include/boot/boot_devices.h`、`src/boot/acpi.c` 和 `src/boot/linux_boot.c` 里描述 virtio-mmio 的部分 | `blog/51` |
| vhost 前端、vhost-vdpa 后端、offloaded virtio 设备、call eventfd 在 irqfd 与中转之间切换 | `src/vhost/`、`src/virtio/virtio.c` 的 offloaded 分支、`src/pci/msi.c` 的 `msix_irqfd_changed` | `blog/50` |
| vhost-net 后端、按队列 offload、改对数和 offload 时停接收的次序 | `src/vhost/net.c`、`src/virtio/net.c`、`src/net/netdev.c` 的 vhost 分支 | `blog/55` |
| vhost-user 协议两端：front end 的停环次序与断开处理，back end 作为又一个 virtio transport | `src/vhost/user*.c`、`include/vhost/user*.h` | `blog/56` |
| virtio-fs：hiprio 与 request 队列的计数、tag、两侧页缓存的一致性 | `src/vhost/user_fs.c`、`src/virtio/fs_device.c`、`tools/guest/mapfile.c` | `blog/57` |
| 内置文件服务端：host 目录的访问边界与 fd 账目、FUSE 编号和引用计数、同步执行与分批 | `include/fs/hostdir.h`、`src/fs/`、`src/virtio/fs.c` | `blog/58` |
| virtio-9p：fid 的规则、与 virtio-fs 共用的 host 目录层和请求队列循环、写缓存下的追加 | `include/fs/p9_server.h`、`src/fs/p9_server.c`、`include/virtio/msgq.h`、`src/virtio/p9.c` | `blog/59` |
| virtio-scsi：与 transport 无关的 SCSI 磁盘层，unit attention，task management 与命令的顺序 | `include/scsi/`、`src/scsi/`、`include/virtio/scsi.h`、`src/virtio/scsi.c` | `blog/60` |
| virtio-pmem：文件映射成 guest 内存，DAX，flush，设备内存与 DMA，内存布局的共享 | `include/virtio/pmem.h`、`include/memory.h`、`src/virtio/pmem.c` | `blog/61` |
| virtio-vsock：连接、credit 流控、关闭，host 一侧用 unix socket | `include/virtio/vsock.h`、`include/vsock/`、`src/vsock/` | `blog/62` |
| vhost-vsock：收发队列交给 host 内核，复位时换实例，和 vhost-net 共用的队列交接 | `include/vhost/vsock.h`、`src/vhost/vsock.c`、`src/vhost/vhost.c` | `blog/63` |
| virtio-balloon：向 guest 要回内存，空闲页上报，把页还给 host 的方法和它的前提 | `include/virtio/balloon.h`、`include/memory.h`、`src/virtio/balloon.c` | `blog/64` |
| virtio-mem：按块插拔的内存，插拔与通知后端、还页的次序，vhost 内存表和 vDPA IOTLB 跟着变 | `include/mem_plug.h`、`src/mem_plug.c`、`include/virtio/mem.h`、`src/virtio/mem.c` | `blog/65` |
| 锁的层级与让出，virtio 队列的分组、停下数据面的 pause，多个 I/O 线程 | `include/lock.h`、`include/virtio/virtio.h` 的“线程模型”、`src/virtio/virtio.c`、`include/io/iothread.h` | `blog/66` |
| guest-runner：在指定内核上跑一个测试，内核报告、崩溃、卡死的判定，同步点事件，基线对比 | `tools/guest_run/`（`--help`）、`tools/guest_run/guest/proto.h`、`tools/debug-kernel.config` | `blog/67` |
| chardev（stdio、unix socket）与前端的流控契约，virtio console 的控制队列握手、两种传终端大小的路径，`device_add`/`device_del` 的运行时设备表 | `include/chardev/chardev.h`、`src/chardev/`、`src/virtio/serial.c`、`src/devices/hotplug.c` | `blog/53` |

## 已知的小缺口

这些不属于任何里程碑，但碰到相关代码时要知道：

- 内核命令行的拼接在 `src/config.c`，没有独立成模块，因为目前只有 Linux 装载器一个使用者。
- RTC 只读，不产生 IRQ 8（见 cmos-rtc 里程碑）；i8042 的键盘只应答命令，没有 host 按键输入。
- 没有内核态 irqchip 的裸 payload 模式下，所有 vCPU 一创建就是 RUNNABLE，会从同一个入口同时开跑，所以 `--smp` 大于 1 只允许 `--mode linux`。
