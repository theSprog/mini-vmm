# tests/ — 验收与回归

<!-- tests/README.md -->

```
make test                 默认集合：除 fuzz 外的全部
make test linux-boot      只跑一个 suite
make test unit fuzz       跑多个
make test all             默认集合 + fuzz；offline、e2e 各是其中一半
make test-list            列出所有 suite 和各自检查什么
./tests/run.py --manual linux-boot    只看人工验收指引
./tests/run.py --hang-after 900       多久没有输出算卡死，其余见 --help
IRQCHIP=split make test e2e           所有 Linux 模式的启动改用 --kernel-irqchip split
```

退出码：`0` 全过，`1` 有 suite 失败或卡死，`2` 用法错。

- **并行**：几个 suite 同时跑，每个结束时打一行结果，完整输出在 `build/test-logs/<suite>.log`。按时间判定的 suite 放在最后逐个单独跑，它们的脚本开头写着 `# suite: alone`：新写的用例如果判据里有时间，就给它的 suite 也标上。
- **空间检查**：临时目录或 `build/` 所在的文件系统快满时一个 suite 也不启动。空间不够时 guest 里看到的是盘坏了、文件不见了，和被测代码的 bug 分不开；临时目录常常是内存盘，占满它还会挤掉 guest 的内存。
- **卡死报警**：一个 suite 一直没有输出时，每两分钟提示一次；到了 `--hang-after` 就判为 `HUNG`，先保存它所有进程的现场（每个线程是在空转还是在等、等在内核的哪个函数，装了 gdb 时还有 C 程序的用户态栈），再停掉它们，接着跑别的 suite。判据是没有输出而不是总时长，因为总时长随机器和负载变。
- **CPU 名额**：一个 CPU 一个名额，整台机器共用，所以几个 worktree 可以同时跑测试，只是各自慢一些。每个 suite、每次编译、每个单元测试在开始前拿名额，结束就还；标着 `alone` 的要拿到全部名额才开始。直接运行 `e2e/NAME.py` 不拿名额，机器上有别的测试在跑时用 `run.py`。别的会占用很多 CPU 的命令（编译内核）用 `tests/machine_slots.py -n 8 命令...` 包起来，就不会让正在跑的 guest 超时。
- **加一个 suite**：启动 guest 的写成 `e2e/NAME.py`，用 `vmtest.py`；不启动的写成 `offline/NAME.sh`，用 `lib.sh`。文件名就是 suite 名，第二行是 `# tests/e2e/NAME.py — 检查什么`。
- **加一个单元测试**：`unit/NAME_test.c` 会自动构建和运行；名字以 `_threads_test.c` 结尾的用 ThreadSanitizer 构建，别的用 ASan 和 UBSan。PCI 设备的测试用 `unit/pci_guest.h`，virtio 设备的用 `unit/virtio_driver.h`。日志、事件循环、guest 内存等常用替身是 `unit/*.h`，按需包含，文件开头写着各自的语义：要写替身前先看有没有合适的，语义不同就写在自己的测试里，不要给公共的加开关。

选择用例的原则、每条证据的判据、未决问题和剩余风险在 [`TEST_DESIGN.md`](TEST_DESIGN.md)，改测试之前先看那份。

## 目录结构

```
tests/
├── run.py             测试总入口，选择、调度 suite 并汇总结果
├── watch.py           看住一条命令，卡死时留下现场
├── machine_slots.py   分配整台机器共用的 CPU 名额
├── runner_test.py     检验调度、卡死检测和结果汇总
├── mutate.py          运行源码变异测试，检验判据能否发现错误
├── mutants/           按里程碑组织的源码变异体
├── vmtest.py          Python 用例与断言、guest 与进程、namespace、机器锁、Arch 磁盘和清理
├── vmtest_test.py     用伪终端和 testagent 检验 Python 测试框架
├── lib.sh             shell 用例入口、guest 启动、构建前提与断言
├── vmm_irqchip.sh     按 IRQCHIP 给 Linux 启动命令补上中断控制器选项
├── guest_shell.py     经串口提示符驱动 guest shell
├── guest_transcript.py  按标记切分 guest_run 日志，检查分段输出和最终结果
├── monitor_client.py  连接 monitor socket，发送命令并检查回复
├── vmm_counters.py    读取 exit、MSI-X、线程切换和 fd 计数，比较负载前后的快照
├── disk_share.py      host 文件摘要、根磁盘制作和镜像内容核对
├── fs_share.py        共享目录操作、映射一致性、访问边界和资源回收判据
├── mem_share.py       guest 与 host 内存占用、状态等待和数值判据
├── mem_peer.py        在 host 侧定位并改写 guest RAM 文件中的标记
├── edu_guest.py       把 edu 源码和附加文件写入 Arch 磁盘副本，以固定 PCI 插槽启动
├── vmvdpa.py          按设备加锁并查找可读写的 vhost-vdpa 节点
├── vmnet.py           网络前提、TAP、小互联网与 passt、协议计数、上传下载
├── internet.sh        在 namespace 中组建双路由网络，提供 DNS 和 HTTP 服务
├── vmtap.py           virtio 网卡与 TAP 配对、队列和中断检查、流量与过滤测试
├── usernet.py         网关地址与配置、抓包、流量判据和发行版网络准备
├── rss_expect.py      从 RSS 配置推算每帧的哈希与接收队列
├── net_peer.py        提供随机文件的 HTTP 下载并校验 TCP 上传
├── tcp_peer.py        TCP 收发、延迟读取、连接复位和确定性数据的摘要
├── udp_peer.py        回显 UDP 数据或报告发送端地址
├── udp_client.py      用多个 socket 同时向同一端口发送 UDP 请求
├── vmsock.py          等待 vsock 对端监听，检验双向连接和并发收发内容
├── vsock_peer.py      在 host 侧通过 Unix socket 或 AF_VSOCK 收发数据、控制连接
├── vport_peer.py      通过 Unix socket 收发 virtio 串口数据
├── gdb_session.py     启动 VMM 和 gdb，观察调试会话和 vCPU 线程
├── gdb_checks.py      在 gdb 内执行的调试断言
├── blk_fio.py         手动对比块设备的 fio 负载
├── net_iperf.py       手动对比网卡的 iperf3 负载
├── net_compare.py     手动对比不同联网方式的吞吐、CPU 和 exit
├── guest_fs_bench.sh  在 guest 内测量文件操作的请求数和耗时
├── TEST_DESIGN.md  用例的选择原则、判据、未决问题、剩余风险
├── offline/        不需要 /dev/kvm 的 suite，可以在任何 Linux 上跑
├── e2e/            启动虚拟机的 suite，一个里程碑一个，以里程碑 ID 命名
├── unit/           C 单元测试源码和它们共用的替身（*.h）
├── guest_run/      tools/guest_run/ 的 Python 单元测试，和它在 guest 里跑的东西：故意打内核报告的模块、mm kselftest 的子集
└── fuzz/           libFuzzer target、种子语料的生成器，以及修好后留作回归的输入（regress/）
```

每个文件自己的开头写着它做什么、怎么用。

## suite 一览

`make test-list` 列出所有 suite。每个 suite 检查什么、判据来自哪里、需要 host 上有什么，写在它自己脚本的开头；缺少条件的用例记 SKIP，并说出缺什么、怎么准备。

- `offline/` 不需要 `/dev/kvm`，`e2e/` 需要，并且多数用例还要 guest 内核和 initramfs（`tools/build_guest_kernel.sh`、`tools/build_initramfs.sh`）。
- 判据尽量来自 VMM 之外：guest 里没改过的 Linux 驱动、外部工具（iasl、gdb、e2fsprogs）、规范里的数值，或者从测试程序自己的源码数出来的次数。只有 VMM 自己的日志能说明的事才断言日志。

`linux-boot` / `smp` / `legacy-devices` / `guest-memory` / `event-loop` / `exit-stats` / `pci-bus` / `emu-net` / `emu-blk` / `pci-msi` / `gdbstub` / `system-reset` / `monitor` / `split-irqchip` / `acpi-events` / `pvpanic` 需要 guest 内核。没设 `VMLINUX=`、`BZIMAGE=` 时用 `tools/build_guest_kernel.sh` 构建在 `guest-kernel/` 里的 vmlinux 和 bzImage，那里也没有时相关用例 SKIP。Linux 模式必须带 `--initrd`，各 suite 经 `lib.sh` 的 `initrd_ready` 使用 `build/initramfs.cpio.gz`：它不存在，或者比 `tools/build_initramfs.sh`、`tools/guest/*.c` 里任何一个旧时，先调 `tools/build_initramfs.sh` 重新生成；打包失败（例如没有静态 busybox）时相关用例 SKIP。

`arch-distro` 不用 `guest-kernel/` 的内核，而是 `tools/build_arch_image.sh` 生成在 `arch-image/` 里的整套发行版（要联网、几分钟、不需要 root，`ARCH_IMAGE=` 可指向别处），没有时 SKIP；它还需要非特权 user namespace 和 dnsmasq。网络在 `unshare -rn` 里离线完成，结果不随外网和上游版本变化。设 `ARCH_DISTRO_BASELINE=1` 时额外跑 fio 和 iperf3 的固定负载基线（需要 host 装 iperf3），打印每次 I/O、每帧的 exit 数；没设时不跑也不计 SKIP，因为它多三次启动，而且给出的是供对照的数字，不是通过与否的判据。设 `ARCH_DISTRO_ONLINE=1` 时再跑真实外网的 `pacman -Syu`（需要 host 装 passt 包里的 pasta）：脚本在 pasta 建的 namespace 里把 pasta 的 tap 接口 `pst0` 和 VMM 的 `tap0` 挂进同一个 bridge，guest 的 DHCP 由 pasta 应答，拿到和 host 相同的地址，pacman 用镜像自带的 mirrorlist；结果取决于外网和软件源，所以不进默认用例，没设时不跑也不计 SKIP。

`IRQCHIP=on|split` 让所有 suite 的 Linux 模式启动都带上对应的 `--kernel-irqchip`，用来确认两种中断控制器模式下现有设备的中断都对（split-irqchip 里程碑的第一条验收）；不设时 VMM 用默认的内核态 irqchip，取其他值时每个 suite 在 source `lib.sh` 时以退出码 2 退出。`make test` 之后再查 split 模式时跑 `e2e` 这一组就够了：`offline/` 里的 suite 不启动虚拟机，这个变量改变不了它们的结果。`split-irqchip` suite 自己显式指定模式，不受它影响。`tools/guest/` 下的程序（例如 `devmem`、`pitprobe`、`evkey`、`cpuidprobe`）编进 initramfs，改了之后下一个 suite 会按 mtime 发现 initramfs 过期并重新打包。

`gdbstub` 还要求 PATH 里有 gdb，没有时 gdb 用例 SKIP。检查只用到 vmlinux 的符号表，不需要 DWARF。读 vCPU 线程的 `/proc/<pid>/task/*/syscall` 由 `gdb_session.py` 做而不是放进 gdb 脚本：Yama `ptrace_scope=1` 时只有 VMM 的祖先进程能读它，gdb 是 VMM 的兄弟进程。

shell suite 里要在 guest shell 里执行命令的用例都通过 `tests/guest_shell.py`：每条命令等提示符出现后才发送，结束命令发出后等 VMM 自己退出。不能按固定延迟发送，因为 guest 串口驱动打开 tty 时会清空 RX 缓冲区，shell 起来之前送进去的字节全部丢失，而启动耗时随内核配置、vCPU 数和 host 负载变化。提示符格式和单条命令长度的约束见脚本头注释。要在后台留一个会自己结束的进程时写成 `( cmd & )`，不要写 `cmd &`：它若恰好在 shell 等输入时结束，BusyBox 会报告这个任务并再打印一次提示符，后面的步骤就都提前了一步。需要在 guest 跑起来时观察 VMM 进程本身（线程、fd）的用例用 `--host`，它在提示符处于 host 上执行一条命令，`VMM_PID` 是 VMM 的 pid；由 host 让 VMM 退出的用例（monitor 的 `quit`）用 `--stop-host` 代替 `--stop`。结束按键必须落在没有提示符的时刻时（例如 guest 复位过程中按 Ctrl-A x），`--stop-after TEXT` 让 `--stop` 等输出里出现 TEXT 就发出，复位期间没有 shell，等提示符就错过了这个窗口。 完整发行版的串口上是 getty 而不是 shell：`--login USER` 在每次出现 `login:` 时以 USER 登录，再把提示符换成脚本认得的格式、关掉 systemd 给交互 shell 加的 OSC 3008 转义；`--reboot CMD` 用于会让 guest 重启的命令，之后的命令等下一次登录后的提示符再发，因为 `systemctl reboot` 发出后马上回到提示符，下一条命令会送进正在关闭的 shell 里丢掉。

`fuzz` 不在默认集合里：它按墙钟时间计费（默认每 target 300 秒），而 `make test`
应该是随手就能跑的。要跑就显式写出来。可用 `FUZZ_TIME=` 调整预算。

## 为什么构建在 Makefile、判定在 tests/

`make` 负责“把源码变成产物”，验收负责“判断产物对不对”。所以 Makefile 里只有
测试二进制的构建规则和一次 `./tests/run.py` 的转发，一行断言都没有。理由和当初
把验收挪出 Makefile 时一样：

- 断言需要比对输出、区分 PASS/FAIL/SKIP，写成 make recipe 会变成一堆
  `@if ... grep -q ... || exit 1`，出错时看不到实际输出是什么；
- 有些验收需要人眼判断（串口日志），这类东西不该出现在构建系统里；
- 后续 Step 的验收会越来越重，跟编译解耦之后才好单独重跑某一项。

## Python suite

写法见 `vmtest.py` 开头的例子。它和 shell suite 的区别在取证的方式：

- 命令经第二个串口（`--device isa-serial`）交给 guest 里的 `tools/guest/testagent.c` 执行，stdout、stderr、退出码各自送回。第一个串口上只有内核日志和一个没有人用的 shell，VMM 的日志在它的 stderr，三者分开，所以不需要在输出里 `echo` 标记再去找它，也不会把命令的回显当成结果。
- 命令返回非 0 就让用例失败，预期失败的命令写 `check=False`。
- 用例和 guest 交替进行：前一步的结果可以决定下一步，host 和 guest 的先后由 `wait` 某一行输出保证，不写 `sleep`。
- 失败时打印这个用例期间各台 guest、各个进程按时间排在一起的记录，从启动开始的全部记录存成文件。

新写或改动时序的 suite 先连续跑多次再算完成：`for i in $(seq 10); do tests/run.py NAME || break; done`。偶发失败去查原因，不靠加大时限消掉。

`vmtest.py` 和 `testagent` 自己由 `vmtest_test.py` 检查，不需要 KVM，改了它们先跑 `make test runner`。

## shell 断言框架

```sh
run_case "用例名" 命令 参数...   # 执行，stdout+stderr 合并进 $CUR_OUT
boot 步骤... -- "$VMM" ...       # 启动一次 guest，步骤是 guest_shell.py 的参数
check_case "用例名"              # 对上一次 boot 的输出做一个用例，可以有好几个
boot_case "用例名" 步骤...       # 一次启动只供一个用例时，上面两步合一
guest_ready || return 0          # 没有 guest 内核或 initramfs 时记 SKIP
expect_rc 0                      # 退出码
expect_has "子串"                # 必须出现（固定字符串匹配，非正则）
expect_line "整行"               # 必须有一行正好是它。用例自己 echo 的标记用它，expect_has 会匹配到命令回显
expect_not "子串"                # 必须不出现
expect_any "候选 1" "候选 2"     # 出现任意一个即可
check "说明" 命令...             # 命令成功；expect_test "说明" 是 test 的参数版本
end_case                         # 判定；失败时自动打印完整实际输出
```

失败用例的完整输出还会原样（保留 `\r` 和终端转义序列）写到 `build/test-failures/<suite>/<时间>/NN.txt`，开头是用例名和退出码，失败信息里打印路径。终端输出常被调用方过滤或截断，偶发失败重跑不一定复现，这份文件就是留下来的现场。经 `tests/run.py` 运行时，整个 suite 的日志和卡死的现场也在同一个目录里。每次失败的运行一个目录，后来的运行不覆盖它，旧的由 `tests/run.py` 清理。

`expect_not` 同样重要：`kvm-basics.sh` 里 `expect_not "SHUTDOWN"` 才能区分
“跑对了”和“跑飞了但恰好也打印了那行日志”。

`expect_not` 的子串要能唯一指认那条不该出现的日志，用日志前缀（如 `pvpanic:`）或整句，不用裸的设备名、文件名这类短词。`$CUR_OUT` 里有 VMM 打印的完整路径（例如 `loaded .../initramfs.cpio.gz`），`tests/mutate.py` 的副本目录又以 mutant 名命名，裸词会撞上路径，用例在 mutant 运行里被误判失败，掩盖它真正挡住的是哪条用例。

判不了就老实写进 `manual_guide`，不要为了凑自动化去断言一个其实证明不了什么的字符串。

## C 单元测试框架

`unit/harness.h`，只有计数和打印：

```c
T_CASE("用例名");
CHECK(cond, "说明 %d", x);
CHECK_U64(got, want, "说明");     // 失败时同时打十进制和十六进制
CHECK_PTR(got, want, "说明");
return T_SUMMARY();               // 打印 "N checks in C cases, M failed"
```

被测代码会等一件事（回复、完成、退出）时，`main` 开头再写 `T_HANG_GUARD(秒数)`：它写错了就可能永远等下去，到时间后测试在当前用例上记失败并退出。不要直接用 `alarm()`，它只会让信号杀掉进程，看不出停在哪，变异测试也不认这种没有 `FAIL` 行的失败。

单元测试用 ASan + UBSan 编译（Makefile 的 `unit_test`），而且带 `-fno-sanitize-recover=all`。最后这个开关是关键：默认 UBSan 只打一行警告然后继续跑，退出码仍是 0，等于没测。考察几个线程同时访问同一份状态的测试改用 ThreadSanitizer（Makefile 的 `thread_test`），它和 ASan 不能用在同一个程序里；发现竞争时测试打印一行 `FAIL`，和断言失败一样判定。

`unit.sh` 的判据是「退出码为 0」且「摘要里是 `0 failed`」且「输出里没有
`AddressSanitizer` / `runtime error:`」——三条缺一不可，因为断言全过但
sanitizer 报错是完全可能的。

## negative control

`make test negctl`。一套断言全绿，只说明它在当前实现上没报警，不说明它**有能力**报警。这个 suite 把被测代码换成故意写错的版本，跑同一套用例，要求每一个 mutant 都因为断言失败而让测试非零退出——**退出码为 0 才是 FAIL**。

mutant 有两类，优先用第一类：

- **接口层**：`unit/*_mutants.c` 里每个 mutant 是一份故意写错的完整对外函数，测试用 `--mutant N` 换上它。它只依赖函数签名，`src/` 内部怎么重构都不影响。
- **源码层**：`mutants/<里程碑>.py` 里每个 mutant 是一段源码文字的替换，`mutate.py` 把构建要用的文件复制到临时目录、打上替换、用 Makefile 的规则重新构建列出的单元测试再跑（以 `.py` 结尾的是 Python 单元测试，直接运行）。错误点在 static 函数或一条条件表达式里（例如 AHCI 什么时候发 MSI），换不掉整个对外函数时只能这样做。替换按文字定位而不按行号；源码改动让那段文字不再恰好出现一次时报 `STALE`，suite 失败，这时照新源码改写那一项，而不是删掉它。重构或改写被 mutant 引用的源码之后先跑 `tests/mutate.py --stale`：它只比对文字、不构建，不到一秒就列出所有过期的条目，不必等整个 negctl 跑完才发现。
- **源码层的 e2e mutant**：条目写 `suite=` 而不是 `tests=`，再用 `case=` 写明该由哪个用例抓住它（用例名在 suite 里原样出现的一部分）。`mutate.py` 在副本里构建 `build/vmm` 再跑那个 suite，点名的用例失败就停下并判为被抓住；失败的只有别的用例时报 `WRONG-CASE`，也算没抓住，因为那可能是一次与变异无关的偶发失败，或者变异顺带弄坏了别的机制，而检查这条契约的用例并没有起作用。新写的 mutant 先按它违反的契约想好该红的是哪个用例再跑，不要跑完再把红的那个填进去。用于只有让 guest 真跑起来才看得到的错误（例如整机复位漏恢复 AP 的状态）。每个最多要跑一整个 suite，negctl 里只检查它们的文字和用例名有没有过期，要跑时点名：`tests/mutate.py system-reset`。e2e suite 一次只跑一个：几个 `--smp 4` 的 guest 抢 CPU 时，用例的超时会被当成 FAIL，mutant 看起来被抓住了，结论却不可信。基线要求 suite 全部 PASS 且没有 SKIP，否则被 SKIP 的用例根本没跑，mutant 逃掉也看不出来。

```sh
build/tests/mem_test --list-mutants      # 接口层：列出 mutant 及它违反的契约
build/tests/mem_test --mutant 3          # 单独跑一个，看它红在哪条用例
tests/mutate.py --list                   # 源码层：列出 mutant、要跑的测试、违反的契约
tests/mutate.py --stale                  # 只查哪些 mutant 的文字已和源码对不上，不构建
tests/mutate.py pci-msi/ahci-no-msi-cap  # 单独跑一个；--keep 留下临时目录看补丁
tests/mutate.py --repeat 40 usernet-udp  # 每个单元测试跑 40 遍，找靠运气通过或变红的
tests/mutate.py system-reset             # 点名的 set 连 e2e mutant 一起跑，需要 /dev/kvm 和 guest 内核
tests/mutate.py monitor                  # 同上，monitor 的协议 mutant 和 vCPU 工作队列 mutant
tests/mutate.py split-irqchip            # 同上，三个芯片模型的 mutant 和主板接线、补发策略的 e2e mutant
```

`mutate.py` 先在没打补丁的副本上跑一遍同一批测试，这个基线不绿时它直接报错，因为那时每个 mutant 都会“被抓住”，结论没有意义。每个 mutant 用基线副本的硬链接副本，只重编依赖被改文件的对象文件，所以源码改得越靠近公共头文件，重编的越多。

涉及线程、定时器或真 socket 的单元测试写完后用 `--repeat` 跑一次它的 set。偶尔才变红的 mutant 报 `LUCKY`，没改过的代码偶尔变红则直接停下，两种都说明测试在猜时间：让它等那件事本身，或者让替身在那一刻动作。

**加新契约时配一个对应的 mutant**，这份清单才一直有意义。这套东西是有回报的：`mem_test` 最初漏掉了 `len-truncated-32` 这个 mutant——长度表里没有“低 32 位小、高 32 位非零”的值，任何把 `len` 截成 32 位的实现都能溜过去。是 negctl 逼出来的，不是想出来的。

它证明什么、不证明什么，见 `unit/mutants.h` 开头。

## 写新测试时的几条约定

- **oracle 不能是被测实现自己。** 期望值要来自头文件里的契约注释、spec、
  Linux 驱动源码或一份独立写出的模型。不要用当前输出生成 golden file。
- **判不了就标出来。** 语义尚未定下来的行为写成 `[CHARACTERIZATION]` 用例，
  只记录当前行为，并在 TEST_DESIGN.md 里登记成未决问题。
- **断言用的标记必须由 guest 计算生成**（`echo MARK-$((6*7))` 而不是直接断言
  命令输出），否则会被 shell 的命令回显误匹配。
- **`timeout` 直接包 VMM 会因为进程组和 SIGTTOU 卡死**，人工跑要用
  `timeout --foreground`；`run_case` 已经把 stdin 接到 `/dev/null` 规避了这一点。
