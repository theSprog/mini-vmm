# mini-docker 里程碑

单机容器运行时。目标是把“容器”拆开看清楚：它不是一个内核对象，而是一个普通进程加上若干组互相独立的内核机制，每个里程碑加上一组，并能说出少了它会怎样。

贯穿全部里程碑的保证：容器结束之后，它的进程、mount、cgroup、网卡、临时文件一个都不剩；运行时在任何一步失败或被 `SIGKILL`，再执行一次清理也能回到这个状态。标了“对照 runc”的里程碑，同一个用例在 runc 上的结果也要相同，不同时要能用规范说明谁对。

镜像层和容器的可写层放在 guest 自己的 ext4 或 xfs 上，因为共享目录不支持 overlayfs 需要的 xattr 和设备节点。

## 隔离与启动

### container-process — 在新的 namespace 里启动一个进程

依赖: 无 · 参考: `clone(2)`（`clone3`）、`pidfd_open(2)`、`namespaces(7)`、`pid_namespaces(7)`、`uts_namespaces(7)`、`ipc_namespaces(7)`、OCI Runtime Spec（`create` / `start` / `kill` / `delete` 的语义）

- [ ] 一次 `clone3` 同时创建 PID、mount、UTS、IPC、cgroup namespace；容器里 PID 是 1，改主机名、建 SysV 共享内存在外面都看不见
- [ ] `CLONE_PIDFD` 拿到的 pidfd 用于等待和发信号；PID 被别的进程复用之后，对旧容器的 `kill` 不会打到新进程
- [ ] 子进程在父进程完成准备（cgroup、网络、id 映射）之前不执行用户程序，父进程中途死掉时子进程随之退出，不留下半成品
- [ ] `create`、`start`、`state`、`kill`、`delete` 五个命令按 OCI 的状态机工作，非法的状态迁移被拒绝；对照 runc

### container-init — 容器里的 1 号进程

依赖: container-process · 参考: `pid_namespaces(7)`、`signal(7)`、`prctl(2)`（`PR_SET_CHILD_SUBREAPER`）、`wait(2)`

内核对 PID namespace 的 1 号进程有特殊规定：没有注册处理函数的信号会被忽略，孤儿进程归它收养。普通程序直接当 1 号，就会出现停不下来的容器和越积越多的僵尸。

- [ ] 自带的 init 转发信号给主进程，回收所有孤儿；连续产生一万个孤儿之后没有一个僵尸
- [ ] 主进程退出时容器以同样的退出码或信号结束，剩下的进程先收到 `SIGTERM`，超时后被 `SIGKILL`
- [ ] 用实验说明不带 init 时的两种故障：`SIGTERM` 无效，僵尸不被回收
- [ ] 能按依赖关系启动和停止一个容器里的多个服务，服务崩溃后按策略重启，退出顺序与启动顺序相反

### container-rootfs — 换掉根文件系统

依赖: container-process · 参考: `mount_namespaces(7)`、`pivot_root(2)`、`mount(2)`、`open_tree(2)`、`move_mount(2)`、`mount_setattr(2)`、Linux `Documentation/filesystems/sharedsubtree.rst`

- [ ] 用 `pivot_root` 切换根并卸掉旧根，容器里没有任何途径再看到 host 的文件；说明 `chroot` 为什么做不到，并给出逃出 `chroot` 的程序
- [ ] mount 的传播类型正确：容器里的挂载不会出现在外面，指定为从属的卷能看到外面后来的挂载
- [ ] `/proc`、`/sys`、`/dev`、`/dev/pts`、`/dev/shm` 按 OCI 的默认配置准备，`/proc` 里危险的路径被遮住或只读
- [ ] bind 卷支持只读和递归只读；容器镜像里的符号链接不能把挂载点引到根目录之外（`openat2` 的 `RESOLVE_IN_ROOT`）；对照 runc

### container-layers — 镜像的层

依赖: container-rootfs · 参考: Linux `Documentation/filesystems/overlayfs.rst`、OCI Image Spec（Layer Filesystem Changeset）

- [ ] 多个只读层加一个可写层组成根目录，几个容器共享同一份只读层，彼此的修改互不可见
- [ ] 把可写层导出成一层：删除的文件变成 whiteout，被替换的目录变成 opaque；导出再导入之后目录树逐项相同（内容、权限、属主、xattr、硬链接、时间）
- [ ] 展示写时复制的边界：只读打开的文件描述符在 copy-up 之后看到的仍是旧文件，改名目录需要 `redirect_dir`
- [ ] 随机文件操作同时作用于 overlayfs 和普通目录，两边的结果始终一致；已知的不一致逐条对应到文档说明的语义

## 限制与权限

### container-cgroup — 限制用量

依赖: container-process · 参考: Linux `Documentation/admin-guide/cgroup-v2.rst`、`Documentation/accounting/psi.rst`、`clone(2)`（`CLONE_INTO_CGROUP`）

- [ ] 用 `CLONE_INTO_CGROUP` 让进程从出生起就在自己的 cgroup 里，没有不受限的窗口
- [ ] `cpu.max`、`cpu.weight`、`memory.max`、`memory.high`、`pids.max`、`io.max` 各有一个用例证明限制生效，fork 炸弹和内存炸弹只影响自己这一个容器
- [ ] 区分容器内存超限被杀和自己退出：依据 `memory.events`，而不是猜退出码；`memory.oom.group` 让整个容器一起结束
- [ ] 用 PSI 的触发器在容器因缺内存而停顿时得到通知
- [ ] 容器里能委派出自己的子 cgroup；删除时用 `cgroup.kill`，之后目录能立刻删掉；对照 runc

### container-privileges — 去掉不需要的权限

依赖: container-rootfs · 参考: `capabilities(7)`、`seccomp(2)`、`seccomp_unotify(2)`、Linux `Documentation/userspace-api/seccomp_filter.rst`、`Documentation/userspace-api/landlock.rst`、`prctl(2)`（`PR_SET_NO_NEW_PRIVS`）

- [ ] 五个 capability 集合都按配置设置，执行带文件 capability 或 setuid 的程序也不能拿回去掉的权限
- [ ] 按 OCI 的 seccomp 配置生成 BPF 过滤器并安装；参数过滤、`ERRNO` 和 `KILL` 动作正确，32 位系统调用入口不能绕过
- [ ] 用 seccomp 的用户通知代替容器完成一次特权操作（例如 `mknod` 一个允许的设备），并处理好参数在检查之后被改掉的竞态
- [ ] 用 Landlock 让没有特权的进程自己再收紧一层
- [ ] 给出一张表：去掉每一项保护之后，哪一个具体的攻击程序会成功

### container-rootless — 普通用户运行容器

依赖: container-layers, container-cgroup, container-privileges · 参考: `user_namespaces(7)`、`newuidmap(1)`、Linux `Documentation/filesystems/idmappings.rst`

- [ ] 普通用户不经过任何 setuid 的运行时启动容器，容器里是 root，外面看到的是一段从属 uid
- [ ] 同一份镜像层用 idmapped mount 给 uid 段不同的容器使用，不复制也不改属主
- [ ] 说明并演示 user namespace 里的 root 能做什么、不能做什么，每一项对应到内核里检查的是哪一个 namespace 的 capability

## 使用

### container-net — 一台机器上的容器网络

依赖: container-process · 参考: `network_namespaces(7)`、`veth(4)`、`rtnetlink(7)`、`netlink(7)`、nftables wiki

- [ ] 自己写 netlink 报文建立 veth、网桥、地址和路由，不调用 `ip` 命令；内核返回的扩展错误能原样报告出来
- [ ] 容器之间互通，容器经 NAT 访问外面，host 端口映射到容器端口
- [ ] 容器异常退出和 host 上的清理同时发生时，不留下网卡、地址和 nftables 规则

### container-exec — 进入、暂停和日志

依赖: container-init, container-cgroup, container-rootfs · 参考: `setns(2)`、`pty(7)`、`ioctl_tty(2)`、Linux `Documentation/admin-guide/cgroup-v2.rst`（`cgroup.freeze`）

- [ ] `exec` 用一个 pidfd 一次加入所有 namespace，并套上和主进程相同的 cgroup、权限和过滤器，新进程在容器的 PID namespace 里
- [ ] 交互终端：伪终端在容器自己的 devpts 里分配，窗口大小、作业控制和 `Ctrl-C` 正确；客户端断开之后容器继续运行，还能重新接上
- [ ] 用 cgroup freezer 暂停和恢复，暂停期间的 `SIGKILL` 仍然有效
- [ ] 标准输出写成日志文件，读日志的一方变慢或消失时容器不会卡死，也不丢已经写出的内容；对照 runc

### container-images — 运行公开的镜像

依赖: container-layers, container-exec, container-net · 参考: OCI Image Spec、OCI Distribution Spec

- [ ] 从 registry 拉取公开镜像，按内容摘要存放和校验，层已存在时不重复下载；内容与摘要不符时拒绝使用
- [ ] 解包时防住恶意的层：绝对路径、`..`、指向外面的符号链接和硬链接、设备节点
- [ ] 下载或解包中途断电，重新执行能继续，仓库里不会出现不完整却被当成完整的层
- [ ] 一个公开的数据库镜像和一个 web 服务器镜像不加修改就能运行

### container-torture — 大量并发的创建与销毁

依赖: container-rootless, container-images · 参考: Linux `tools/testing/selftests/`（`cgroup`、`clone3`、`pidfd`、`filesystems`）

前提: mini-vmm 的 guest-runner

- [ ] 数千个容器并发创建、执行、暂停、杀死、删除，随机杀掉运行时自己；结束后进程、mount、cgroup、网卡、临时文件和内核内存都回到开始时的水平
- [ ] 用故障注入让每一个系统调用依次失败一次，每次失败都有正确的报错并清理干净
- [ ] 同一套测试在 KASAN 和 lockdep 内核上运行，并在运行中插拔内存、收放气球；内核报告算失败
