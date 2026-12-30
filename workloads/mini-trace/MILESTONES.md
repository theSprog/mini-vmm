# mini-trace 里程碑

回答两个问题：这个容器用了多少资源，它的请求慢在哪里。观测工具最容易出的毛病是给出看似合理的错误数字，所以每一项测量都要有一个已知答案的对照。

贯穿全部里程碑的保证：丢了事件就说丢了多少；测量本身的开销量过并写进报告；归属不清的部分单列出来，不硬分给某个容器。

### trace-events — 直接读内核的事件

依赖: 无 · 参考: `perf_event_open(2)`、Linux `Documentation/trace/events.rst`、`Documentation/trace/ftrace.rst`

- [ ] 不用现成的库，直接打开 tracepoint，按格式描述解析字段，从环形缓冲区读出，多个 CPU 的事件按时间排好
- [ ] 环形缓冲区满时报告丢失的数量；故意制造的已知数量的事件，收到的加上丢失的等于总数
- [ ] 按周期采样用户态和内核态的调用栈，自己解析符号，画出的热点与已知程序相符

### trace-bpf — 在内核里汇总

依赖: trace-events · 参考: Linux `Documentation/bpf/`、`Documentation/bpf/ringbuf.rst`、`Documentation/bpf/btf.rst`、`bpf(2)`

- [ ] 自己完成加载、重定位和挂载，同一份程序在字段位置不同的两个内核上都能用
- [ ] 直方图在内核里汇总，与逐条送到用户态的结果相同，开销明显更小
- [ ] 说明 kprobe、fentry、tracepoint 各自的稳定性和开销，工具只在必要时依赖内核内部函数

### trace-attribution — 把用量算到容器头上

依赖: trace-bpf · 参考: Linux `Documentation/admin-guide/cgroup-v2.rst`、`Documentation/accounting/psi.rst`

前提: mini-docker 的 container-cgroup

- [ ] 每个容器的 CPU、内存、块 I/O、网络用量与 cgroup 的统计对得上，差额有解释
- [ ] 软中断、回写、内核线程替容器做的工作单独列出，说明各由谁引起，哪些归不清
- [ ] 容器很短命时也不漏：只活几毫秒的容器仍然出现在报告里

### trace-latency — 一次请求慢在哪里

依赖: trace-attribution · 参考: Linux `Documentation/scheduler/`、`Documentation/block/`

- [ ] 一次请求的总时间分成运行、等 CPU、等锁、等磁盘、等网络、缺页，各部分之和等于总时间
- [ ] 人为加入已知的延迟（限 CPU、`netem`、慢磁盘、抢锁），报告指出正确的原因和大致正确的数值
- [ ] 跨线程、跨容器跟踪一次请求：沿着唤醒关系找到真正在等的那一个
- [ ] 只在出现慢请求时保留它前后的详细事件，平时的开销足够小，能一直开着

### trace-qos — 请求慢是因为被限额还是设备忙

依赖: trace-latency · 参考: Linux `Documentation/admin-guide/cgroup-v2.rst`（IO）、`Documentation/accounting/psi.rst`、`include/trace/events/block.h`、`tc(8)`

- [ ] 用相同输入分别制造出口整形、块 I/O 节流和底层服务变慢，另跑不加限制的对照。隐藏场景标签后，报告由排队位置、派发与完成时间判断是哪一段变慢，再与注入记录核对
- [ ] 按租户核对有效吞吐、持续积压期间的份额、最长无进展区间和尾延迟。对照接收端序号、应用完成记录和内核计数，区分没需求与得不到服务，不能把未使用的份额算成不公平
- [ ] 将整形规则挂在不经过的接口，报告不能仅凭规则存在就认定被节流。缺少归属或丢事件时标明证据不足，撤销限制后重放对照

### trace-host — 连同虚拟机外面一起看

依赖: trace-latency · 参考: Linux `Documentation/virt/kvm/x86/msr.rst`（steal time）、`Documentation/trace/`

- [ ] guest 与 host 的事件对到同一条时间轴，误差有上界并且量过
- [ ] 能分清一次停顿来自 guest 内部，还是 vCPU 没有得到物理 CPU，还是 VMM 处理设备太慢
