# mini-criu 里程碑

把一个正在运行的进程保存成文件，再从文件恢复，进程自己毫无察觉。要做到这一点就必须回答：一个进程的全部状态是什么，内核在哪里让用户态看见它，又怎样让用户态重新造出来。每个里程碑多覆盖一类状态。

贯穿全部里程碑的保证：能恢复的，恢复之后的行为与没有被打断过一样；遇到还不支持的状态，在保存时明确拒绝并说出是哪一个对象，不产生一份看似正常的坏存档。保存失败时原进程继续运行，不受影响。

### criu-static — 单线程、静态链接的进程

依赖: 无 · 参考: `ptrace(2)`（`PTRACE_SEIZE`、`PTRACE_GETREGSET`）、`proc_pid_maps(5)`、`proc_pid_pagemap(5)`、`rt_sigreturn(2)`、`prctl(2)`（`PR_SET_MM`）、Linux `Documentation/admin-guide/mm/pagemap.rst`

- [ ] 停住目标进程，保存寄存器（含 xsave 状态）、地址空间布局和有内容的页；没有碰过的页不写进存档
- [ ] 恢复程序先把自己从要用的地址上挪开，再按原布局建立映射、填内容，最后用 `rt_sigreturn` 一次装回全部寄存器
- [ ] 一个持续计算校验和的程序在任意时刻被保存和恢复，最终结果与没有打断时相同，重复数千次
- [ ] 正在系统调用里睡眠时保存，恢复后调用被正确地重启或返回 `EINTR`，与信号打断时的规则一致；vDSO 在不同的内核上也能用

### criu-files — 打开的文件与管道

依赖: criu-static · 参考: `proc_pid_fd(5)`、`proc_pid_fdinfo(5)`、`kcmp(2)`、`pidfd_getfd(2)`、`fcntl(2)`

- [ ] 普通文件恢复到相同的编号、偏移、标志；`dup` 出来的共用偏移，分别 `open` 的各有偏移，依据是 `kcmp` 而不是路径
- [ ] 管道、eventfd、timerfd、signalfd、epoll 恢复内容和关系，epoll 里登记的描述符仍然能唤醒
- [ ] 已删除但还打开着的文件、文件锁、`memfd` 能恢复；文件在存档之后被改过时能发现
- [ ] 动态链接的常见程序（shell、`python3`）能保存和恢复

### criu-threads — 线程、信号与定时器

依赖: criu-files · 参考: `clone(2)`（`set_tid`）、`set_robust_list(2)`、`sigaction(2)`、`setitimer(2)`、`timer_create(2)`、Linux `Documentation/userspace-api/rseq.rst`

- [ ] 所有线程以原来的 TID 恢复，TLS、信号屏蔽、备用栈、robust list、rseq 登记都在；拿着锁和等着锁时保存都能继续
- [ ] 进程级和线程级的待处理信号各归各位，实时信号的顺序和附带的数据不变
- [ ] 定时器恢复剩余时间；单调时钟在另一台机器上不会倒退，说明时间 namespace 在这里的作用
- [ ] 一组多线程程序在随机时刻被保存和恢复，由程序自己检查不变量

### criu-tree — 进程树与共享内存

依赖: criu-threads · 参考: `credentials(7)`、`shm_overview(7)`、`mmap(2)`、`userfaultfd(2)`、Linux `Documentation/admin-guide/mm/userfaultfd.rst`

- [ ] 父子关系、会话、进程组、控制终端、僵尸的退出状态都恢复，父进程随后的 `wait` 得到正确的结果
- [ ] 共享映射恢复之后仍是同一块内存，`fork` 之后尚未复制的私有页恢复后不多占内存
- [ ] 保存期间进程树还在 `fork` 时，要么全部停住，要么重试，不漏掉新进程
- [ ] 用 userfaultfd 按需恢复内存：进程先运行，访问到哪一页再填哪一页

### criu-tcp — 保持 TCP 连接

依赖: criu-files · 参考: `tcp(7)`、Linux `include/uapi/linux/tcp.h`（`TCP_REPAIR`）、CRIU 文档（只作实现参考）

- [ ] 用 repair 模式取出序号、窗口、选项和两个方向的队列，在新的 socket 上装回，对端看不到 RST，数据不多不少
- [ ] 保存到恢复之间对端发来的报文被挡住而不是被内核以 RST 回应，恢复后靠重传补上
- [ ] 监听中的 socket 和还没有 `accept` 的连接、Unix 域 socket 和其中在途的描述符能恢复，或者明确拒绝

### criu-container — 保存整个容器

依赖: criu-tree, criu-tcp · 参考: `namespaces(7)`、OCI Runtime Spec

前提: mini-docker 的 container-exec

- [ ] 用 cgroup freezer 停住容器，保存并恢复它的 namespace、mount、cgroup 设置、veth 和其中的全部进程
- [ ] 公开的数据库镜像在写入负载下保存，在另一台虚拟机上恢复，客户端的连接不断，数据检查通过
- [ ] 用脏页跟踪在运行中分几轮复制内存，最后一轮只复制剩下的部分

### criu-torture — 大量的保存与恢复

依赖: criu-container · 参考: Linux `tools/testing/selftests/mm/`

前提: mini-vmm 的 guest-runner

- [ ] 随机生成拥有各种内核对象的进程，保存、恢复后再保存一次，两份存档的内容相同
- [ ] 在内存回收、换出、大页合并与拆分、内存热插拔同时进行时保存和恢复，内容始终正确
