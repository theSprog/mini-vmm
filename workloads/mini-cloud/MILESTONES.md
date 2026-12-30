# mini-cloud 里程碑

把容器安排到多台虚拟机上。它的看点是资源不够的时候：放在哪里、超卖多少、内存不足时牺牲谁、CPU 怎样分才能让延迟敏感的服务不受批处理的影响。这些问题的答案一半在平台里，一半在内核的回收和调度里。

贯穿全部里程碑的保证：实际状态总会回到声明的状态，除非资源真的不够，这时能说出缺什么；一个容器再怎么用资源，别的容器得到的不少于承诺给它们的。

### cloud-agent — 每台机器上的代理

依赖: 无 · 参考: Linux `Documentation/admin-guide/cgroup-v2.rst`

前提: mini-docker 的 container-images、mini-switch 的 switch-vxlan

- [ ] 代理按声明的列表保持容器运行：缺的启动，多的删掉，崩溃的按退避时间重启
- [ ] 代理重启或升级时容器不受影响，重新接管已经在运行的容器
- [ ] 存活与就绪检查决定重启和接收流量，检查本身卡住也算失败

### cloud-schedule — 决定放在哪台机器

依赖: cloud-agent · 参考: Borg 论文（Verma 等，*Large-scale cluster management at Google with Borg*）

- [ ] 控制节点按每台机器的剩余资源放置容器，状态保存在多副本的日志里，控制节点断电重启后继续
- [ ] 一台机器失联后，它的容器在别处重新启动；它再回来时多余的那一份被停掉，带卷的容器不会同时有两份在写
- [ ] 滚动更新期间服务不中断，新版本起不来时自动停住并退回

### cloud-pressure — 内存超卖

依赖: cloud-schedule · 参考: Linux `Documentation/accounting/psi.rst`、`Documentation/admin-guide/cgroup-v2.rst`（`memory.reclaim`、`memory.low`）、`Documentation/admin-guide/mm/`

- [ ] 承诺的总内存大于实际内存，用 `memory.low` 保护重要的容器，用 `memory.reclaim` 主动回收空闲的容器，依据 PSI 调整力度
- [ ] 内存真的不够时由平台按优先级选择谁退出，并在内核的 OOM 之前完成；与只靠内核 OOM 的结果对比
- [ ] 与 mini-vmm 的 virtio-mem 或气球配合：机器缺内存时先向 VMM 要，空闲时还回去，期间容器不受影响

### cloud-sched-ext — 自己的 CPU 调度器

依赖: cloud-agent · 参考: Linux `Documentation/scheduler/sched-ext.rst`

- [ ] 用 sched_ext 写一个认识容器的调度器，服务类容器的唤醒延迟不随批处理负载增加而明显变差，与默认调度器对比分布
- [ ] 限额和权重仍然成立；调度器出错或卡住时内核自动换回默认调度器，业务不停
- [ ] 按测量把一对经常通信的容器放在相近的 CPU 上，并说明收益从哪里来

### cloud-qos — 一个租户跑满网络和磁盘时，另一个还剩多少服务

依赖: cloud-agent · 参考: Linux `Documentation/admin-guide/cgroup-v2.rst`（IO）、`tc-htb(8)`、`tc-fq_codel(8)`

前提: mini-switch 的 switch-qos、mini-storage 的 volume-qos、mini-trace 的 trace-qos。两组容器能分别共享同一出口和同一块盘。

- [ ] 一个租户持续发起小请求，另一个批量传输并写盘。先测独占能力，预先声明可满足的前台尾延迟目标、后台最低进度、测量窗口与容差；保留无竞争和有竞争但无保护两组对照
- [ ] 保持负载不变，分别只控网络、只控磁盘、同时控制两处。用端到端完成记录判定是否满足两项承诺，按实际积压的位置解释单层策略何时失效；故意超过总容量时必须报告无法兑现
- [ ] 交换租户身份并重建容器，策略跟随租户而非旧设备号或进程号。删除后核对 qdisc、分类器和 cgroup 均已回收，重放无保护基线

### cloud-migrate — 把运行中的容器搬走

依赖: cloud-schedule · 参考: CRIU 文档（只作实现参考）

前提: mini-criu 的 criu-container、mini-storage 的 volume-replica

- [ ] 容器带着打开的 TCP 连接和卷搬到另一台机器，对端只感到一次停顿
- [ ] 先在运行中复制内存，最后才停下来复制剩余部分，停顿时间与只停机复制相比明显缩短
- [ ] 搬到一半时任意一方断电，容器最终恰好在一处运行，数据没有丢

### cloud-chaos — 各部分同时出错

依赖: cloud-pressure, cloud-sched-ext, cloud-migrate · 参考: Linux `Documentation/fault-injection/fault-injection.rst`

前提: mini-vmm 的 guest-runner

- [ ] 在持续的业务流量下随机断电、分区、拔内存、让磁盘报错、换内核，业务自己检查数据的正确性
- [ ] 停止注入之后，系统在有限时间内回到声明的状态；删掉全部容器之后，每台机器的 mount、cgroup、网卡、内存都回到开始时的样子
