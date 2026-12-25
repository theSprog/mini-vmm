# mini-fuse 里程碑

用户态文件系统，最终用来按需加载容器镜像：容器先启动，读到哪个文件再去取哪个。FUSE 协议的服务端已经有了（`src/fs/fuse_server.c`，它不知道请求从哪里来），这里要做的是另一个来源：打开 `/dev/fuse`、挂载、收发请求。

贯穿全部里程碑的保证：服务进程死掉或卡住时，访问它的进程得到错误，而不是永远睡在内核里；任何时候都能卸载。

### fuse-mount — 从 /dev/fuse 提供服务

依赖: 无 · 参考: `fuse(4)`、`linux/fuse.h`、Linux `Documentation/filesystems/fuse/fuse.rst`

- [ ] 自己打开 `/dev/fuse`、挂载、完成 `INIT` 协商，把一个目录原样提供出来；普通用户经 `fusermount3` 也能挂载
- [ ] 多个线程用 `FUSE_DEV_IOC_CLONE` 各自收请求，一个慢请求不挡住别的请求
- [ ] 等待中的请求能被信号打断（`INTERRUPT`），服务进程被杀之后所有等待者返回错误，挂载点能卸掉
- [ ] 同一套文件系统测试在直接访问的目录和 FUSE 挂载上运行，结果一致

### fuse-cache — 元数据与数据的缓存

依赖: fuse-mount · 参考: Linux `Documentation/filesystems/fuse/fuse-io.rst`、`Documentation/filesystems/fuse/fuse-caches.rst`

- [ ] 直接 I/O、直写缓存、回写缓存三种模式都支持，各有一个用例展示它在什么时候能看到旧数据
- [ ] 底层文件被别人修改后，用失效通知让内核丢掉缓存；说明通知与正在进行的请求之间的死锁，并避开它
- [ ] 回写模式下写错误能在 `fsync` 或 `close` 时报告给应用
- [ ] `mmap` 的共享写与普通读写看到同样的内容

### fuse-lazy-image — 按需加载的容器镜像

依赖: fuse-cache · 参考: OCI Image Spec、Linux `Documentation/filesystems/overlayfs.rst`

前提: mini-docker 的 container-images

- [ ] 镜像转换成带索引的格式，容器在镜像内容还没有下载时就能启动，读到的每一块都经过摘要校验
- [ ] 取过的块留在本地，第二次启动不访问网络；后台把其余内容补齐，补齐过程不拖慢前台读
- [ ] 作为 overlayfs 的只读层使用，网络中断时已经取到的部分照常工作，没有取到的部分报错而不是卡死
- [ ] 比较完整下载与按需加载从开始到服务就绪的时间和传输量

### fuse-passthrough — 让内核直接读写底层文件

依赖: fuse-lazy-image · 参考: Linux `Documentation/filesystems/fuse/fuse-passthrough.rst`

- [ ] 已经完整落到本地的文件在打开时登记底层文件，之后的读写不再经过用户态；用 tracepoint 证明没有请求到达服务进程
- [ ] 登记的权限要求和生命周期正确，服务进程死后不泄漏文件引用
- [ ] 比较普通 FUSE、passthrough 和直接访问的吞吐与 CPU 时间

### fuse-uring — 用 io_uring 收发请求

依赖: fuse-cache · 参考: Linux `Documentation/filesystems/fuse/fuse-io-uring.rst`

- [ ] 每个 CPU 一个队列，请求和回答都经 io_uring 传递，内核不支持时回到读写 `/dev/fuse`
- [ ] 同一套测试在两种传递方式下都通过，比较小请求的时延和上下文切换次数

### fuse-torture — 服务端出错时的内核

依赖: fuse-passthrough, fuse-uring · 参考: Linux `fs/fuse/`、xfstests

前提: mini-vmm 的 guest-runner

- [ ] 服务端随机延迟、返回错误、返回自相矛盾的属性和越界的长度、中途死掉，内核既不崩溃也不卡死
- [ ] xfstests 里适用于 FUSE 的部分通过，跳过和失败的条目逐条有原因
- [ ] 内存紧张、服务进程自己也需要内存时没有回写死锁
