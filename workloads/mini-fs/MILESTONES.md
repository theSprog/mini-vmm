# mini-fs 里程碑

一个文件在每条路径上各有样子：进程打开的 fd、页缓存里的字节、块设备上的块、用户态进程回答的请求、远端机器导出的目录、对象存储里的对象、分布在多个目标的条带。这个项目沿同一次覆盖写追过这些路径：本地块设备上的文件系统、FUSE 用户态文件系统、NFS 远端文件服务、对象存储上的文件，以及跨多个目标的条带布局。每条路径各自声明自己保证什么，判据都落在可独立核对的字节和落盘状态上。

## 本地块设备上的文件系统

同一个文件有三种样子：进程打开的文件、页缓存里的数据、磁盘上的块。自己写一个注册到 Linux VFS 的块设备文件系统，追踪一次写入怎样在三者间传播。磁盘格式由项目定义，`mkfs`、内核模块和离线检查器分别负责创建、使用和核对。

前提: 在可丢弃的 Linux guest 内加载与运行内核匹配的模块，只格式化专用测试盘。离线检查用卸载后的镜像副本，避免把内存中尚未写回的变化误判为损坏。

这一组的判据：从根目录能找到的每段数据都属于正确的 inode，分配器不能把仍在使用的块交给另一个文件。测试在文件各个偏移写入可区分文件和代次的内容，既核对读到的字节，也独立核对磁盘布局。

### fs-format — 不挂载也能读懂一块盘

依赖: 无 · 参考: Linux `Documentation/filesystems/vfs.rst`、`include/linux/fs.h`、`mkfs(8)`

- [ ] 明确超级块、空闲位图、inode、目录项和 extent 的磁盘表示、字节序与范围。格式化两种容量的镜像，离线工具只从盘上信息出发，能按路径读出预置文件
- [ ] 检查器从目录树重建引用和占用，与位图对账，能分别指出重复分配、越过盘尾、悬空目录项和无主块所在的位置

### fs-mount — 从路径走到磁盘上的字节

依赖: fs-format · 参考: Linux `Documentation/filesystems/mount_api.rst`、`Documentation/filesystems/vfs.rst`、`Documentation/filesystems/iomap/operations.rst`

- [ ] 模块只读挂载，沿 `super_block`、dentry、inode、`file_operations` 找到文件；列目录、跨 extent 读、读空洞和读到 EOF 与离线工具一致
- [ ] 对同一范围做冷读和热读，区分 VFS 路径查找、folio 命中、预读和实际块请求。卸载再挂载仍读到相同数据；不支持的格式在挂载时明确拒绝

### fs-namespace — 名字消失了，文件何时消失

依赖: fs-mount · 参考: Linux `Documentation/filesystems/directory-locking.rst`、`Documentation/filesystems/locking.rst`、`link(2)`、`unlink(2)`、`rename(2)`

- [ ] 创建目录、硬链接、跨目录改名和原子替换。已有打开者仍指向原文件，重新查找得到新文件；与 ext4 对照返回值、内容和链接数
- [ ] 删掉最后一个名字后，打开者仍能读取；最后一个引用释放后空间才可复用。并发反向移动目录不会形成环或死锁，正常卸载后检查器通过

### fs-writeback — 写进页缓存和写到盘上

依赖: fs-namespace · 参考: Linux `Documentation/filesystems/iomap/operations.rst`、`include/linux/iomap.h`、`fsync(2)`、`truncate(2)`

- [ ] 经 `address_space_operations` 和 iomap 完成缓冲写、脏 folio 回写与 extent 分配。跨块局部覆盖保留两侧字节，缩短后再扩长的范围读零，复用的块不暴露旧内容
- [ ] 人为挡住底层写完成，区分 `write` 返回、回写开始和 `fsync` 返回；注入回写错误后，相关文件描述符上的同步调用能报告错误
- [ ] 盘满时核对短写长度、文件大小和已分配块，释放空间后能继续写。正常卸载后逐字节核对并检查空闲空间

### fs-mmap — 映射、缓冲读写与直接 I/O 共享同一文件

依赖: fs-writeback · 参考: `mmap(2)`、`msync(2)`、`open(2)`、`statx(2)`、Linux `Documentation/filesystems/iomap/operations.rst`

- [ ] 用进程间同步规定访问次序，`MAP_SHARED` 写与普通读写彼此可见；截短后访问完全超出 EOF 的映射页收到 `SIGBUS`，重新扩展不会读到已释放的数据
- [ ] 在满足对齐要求的范围上交替执行缓冲写、直接读、直接写和映射读，核对结果并从 trace 证明直接 I/O 确实走了直接路径。截短与在途 I/O 相遇时，块不能过早复用

### fs-journal — 掉电时元数据更新到哪一步

依赖: fs-writeback · 参考: Linux `Documentation/filesystems/journalling.rst`、`Documentation/block/writeback_cache_control.rst`、`Documentation/admin-guide/device-mapper/log-writes.rst`、`fsync(2)`

前提: 可记录块写和持久化边界并重放到独立镜像的测试盘。只杀掉 VMM 会留下 host 页缓存，不能单独证明介质掉电后的行为。

- [ ] 给分配、改名和回收定义元数据事务，记录日志提交、写回原位与回收的顺序。在各边界截断写入历史，恢复后一次改名只能是完整的旧布局或新布局，重复恢复结果相同
- [ ] 对比只写、同步文件、再同步父目录三种历史。新建文件及其父目录都同步成功后，恢复必须能按原名读回已同步内容；元数据日志不被当成任意覆盖写的数据原子性保证
- [ ] 恢复后运行离线检查器，回收崩溃时仍打开的无名文件。故意漏掉一次分配记录的测试副本必须被检查器识别

### fs-freeze — 给一个仍在使用的卷拍快照

依赖: fs-mmap, fs-journal · 参考: `fsfreeze(8)`、Linux `Documentation/filesystems/locking.rst`、`Documentation/admin-guide/device-mapper/snapshot.rst`、xfstests

- [ ] 持续写入时冻结文件系统，已开始的修改排空，新的修改等到解冻才继续。冻结期间取得的块快照可独立挂载，内容与冻结点的记录相符
- [ ] 用 xfstests 中适用于已声明能力的用例对照 ext4；记录用例清单和跳过条件。加入分配失败与慢盘后仍能解冻、卸载和重新挂载，检查器通过

## FUSE：用户态文件系统

用户态文件系统，最终用来按需加载容器镜像：容器先启动，读到哪个文件再去取哪个。FUSE 协议的服务端已经有了（`src/fs/fuse_server.c`，它不知道请求从哪里来），这里要做的是另一个来源：打开 `/dev/fuse`、挂载、收发请求。

贯穿这一组的保证：服务进程死掉或卡住时，访问它的进程得到错误，而不是永远睡在内核里；任何时候都能卸载。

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

## NFS：远端文件服务

一台 Linux 上的文件，另一台机器凭什么认为自己拿到的是同一个文件、最新的内容和可靠的写入结果？先用 Linux 的 client 和 nfsd 建立对照，再用自研程序每次替换其中一端。用 NFSv3 拆开文件操作与 RPC，用 Linux NFSv4.1 观察打开状态、锁和恢复，两种协议的保证分开验证。

前提: 两台互通的 Linux guest，支持对应版本的 NFS client 和 nfsd，安装 nfs-utils。使用隔离的实验网和专用导出文件系统，限定客户端地址与测试身份。数据由另一端直接访问导出目录核对，不能只读发起端还热着的页缓存。

### nfs-baseline — 一个系统调用对应几个 RPC

依赖: 无 · 参考: `nfs(5)`、`exports(5)`、`nfsstat(8)`、RFC 1813（NFSv3）、Linux `fs/nfs/`、`fs/nfsd/`、`net/sunrpc/`

- [ ] Linux 经 TCP 挂载 Linux 导出目录，分别执行路径查找、读目录、顺序读、覆盖写和同步。从抓包与两端计数把一次访问分成客户端缓存、RPC、服务端 VFS 操作
- [ ] 同一序列分别在冷、热缓存下运行，核对哪些调用不再上网、哪些 RPC 合并了多次应用访问。更改挂载缓存参数后用请求记录验证解释

### nfs-rpc — 自己向 Linux nfsd 读一个文件

依赖: nfs-baseline · 参考: RFC 4506（XDR）、RFC 5531（ONC RPC、Record Marking）、RFC 1833（rpcbind）、RFC 1813（MOUNT、NFSv3）

- [ ] 自研用户态客户端取得导出根句柄，用 LOOKUP、GETATTR、READDIR 和 READ 遍历多页目录并分段读回文件，结果与 Linux 挂载点相同
- [ ] 把一个 RPC 记录分多次交付，或一次交付多个记录；并发请求按 XID 匹配回复而非按到达顺序。断线时未收到回复的操作保留结果未知的区别

### nfs-handles — Linux 客户端挂载自己的服务端

依赖: nfs-rpc · 参考: RFC 1813（File Handles、Weak Cache Consistency、目录操作）、Linux `Documentation/filesystems/nfs/exporting.rst`、`nfs(5)`

- [ ] 在明确指定版本、端口和 `nolock` 的条件下，Linux 挂载自研 NFSv3 服务。服务端把请求交给专用目录，文件句柄只在所属导出内解释；支持的操作和拒绝的操作可区分
- [ ] 文件改名后旧句柄仍指向原对象；对象回收、同名重建或 inode 号复用后，过期句柄返回 `NFS3ERR_STALE`，不能读到替代文件。重启后仍存在的对象保持句柄有效
- [ ] 客户端经挂载点创建、链接、改名和删除文件，独立核对服务端目录项与链接数。丢掉已执行操作的回复，区分重复请求缓存命中与客户端重新发起的新操作

### nfs-commit — 服务端收到了，还是已经持久化了

依赖: nfs-handles · 参考: RFC 1813（WRITE、COMMIT、write verifier）、`fsync(2)`、Linux `fs/nfs/write.c`、`fs/nfsd/vfs.c`

- [ ] 自研服务端实现 READ、WRITE 与 COMMIT。分别记录请求的稳定性、实际返回的稳定性和底层同步完成；返回稳定成功的范围在丢弃易失状态后仍可读回
- [ ] 让 Linux 客户端写入，服务端在返回 UNSTABLE 后、COMMIT 前丢失易失数据并更换 verifier。抓包确认重传与重新提交，`fsync` 成功后从服务端核对内容
- [ ] 注入底层同步错误，服务端不能回报稳定成功；客户端得到可观察的写回错误。对照 Linux nfsd 的同步导出，区分协议允许的选择与实现差异

### nfs-cache — 第二个客户端何时看见修改

依赖: nfs-baseline · 参考: RFC 1813（Cache Consistency）、`nfs(5)`（Data and metadata coherence）、Linux `fs/nfs/dir.c`、`fs/nfs/inode.c`

前提: 两个独立客户端挂载同一导出，避免同一内核共享缓存掩盖差异。

- [ ] 客户端甲预热文件和不存在的名字，乙覆盖、创建或替换后关闭。比较甲持有旧 fd、重新打开、重新查找三种结果，按句柄区分旧对象与旧缓存
- [ ] 改变属性缓存、目录查找缓存和 close-to-open 设置，记录重新验证 RPC 及其前后可见的版本。用明确的关闭、打开与 RPC 事件排序，不能把固定等待时间当作一致性保证

### nfs-state — 断线与重启时谁还持有锁

依赖: nfs-cache · 参考: RFC 8881（NFSv4.1 Sessions、OPEN、LOCK、State Recovery）、`fcntl_locking(2)`、Linux `Documentation/filesystems/nfs/client-identifier.rst`、`Documentation/filesystems/nfs/nfs41-server.rst`

前提: 两个身份不同的 Linux NFSv4.1 客户端和支持状态恢复的 Linux nfsd，服务端恢复记录能跨重启保存。

- [ ] 两个客户端竞争同一字节范围的排他锁，同时访问不重叠范围。将应用的成功、冲突和解锁与 OPEN、LOCK、stateid 及会话序号对应起来
- [ ] 分别中断传输和重启服务端，观察连接恢复、grace 与 reclaim。原持有者成功重领锁时竞争者仍被排斥，释放后才能取得锁；失去状态时单列客户端收到的错误

## 对象服务

对象存储按 key 交付一串字节，不提供文件名、目录或改名。对象服务能单独启动，文件客户端也能直接接现成的 S3 兼容服务；两条线在同一份对象操作测试上相遇，学习文件语义不必先写完对象服务。所有实验只使用专用目录和测试 bucket。

### object-local — 一个 key 对应哪个完整版本

依赖: 无 · 参考: `openat(2)`、`rename(2)`、`fsync(2)`、`getdents(2)`、Amazon S3 User Guide（Object key naming guidelines）

- [ ] 在 Linux 本地文件系统上按 bucket 和 key 存取、删除和按前缀分页列举对象。`a`、`a/b`、`a//b` 可以同时存在，不能把 key 当成目录路径解释
- [ ] 并发替换同一 key，单次读取只返回完整旧版或完整新版。记录临时文件、发布和目录同步的边界，发布前中止不改变可见版本，已确认持久化的对象在恢复后仍可读

### object-http — 隔着网络按范围取数据

依赖: object-local · 参考: RFC 9110（Methods、Range Requests、Conditional Requests）、`sendfile(2)`、`epoll(7)`

- [ ] 独立服务进程提供 PUT、GET、HEAD、DELETE 和前缀列表。用外部 HTTP 客户端核对空对象、首尾范围、越界范围与条件读取的状态及内容
- [ ] 对端中途断开或读得很慢时，未完成上传不会发布，单连接占用有上界，其他连接仍能前进。对比缓冲复制与 `sendfile` 的系统调用和 CPU 开销

### object-multipart — 多个上传者如何发布一个大对象

依赖: object-http · 参考: Amazon S3 API Reference（CreateMultipartUpload、UploadPart、CompleteMultipartUpload、AbortMultipartUpload）

- [ ] 两次上传同一个 key，各自乱序并行提交分段、重传其中一段。按各自完成清单组装，发布前读者仍看见旧版，发布后逐字节核对顺序与长度
- [ ] 缺段或清单与已传内容不符时拒绝发布。中止、重启和清理过期上传不会删除另一次上传或已经发布的对象，临时占用能对账

### object-s3 — 换一家对象服务，文件客户端还依赖什么

依赖: 无 · 参考: Amazon S3 API Reference（PutObject、GetObject、HeadObject、DeleteObject、ListObjectsV2）、Amazon S3 User Guide（Data consistency model）

前提: 一个可在实验网独立运行的 S3 兼容服务和标准 SDK。

- [ ] 定义文件客户端需要的最小对象操作集，先用 SDK 对现成服务运行同一份字节模型测试。覆盖范围读、替换、分页、对象不存在与暂时不可达，不能把网络错误解释成空洞
- [ ] 用 SDK 上传同一内容的单段和多段版本，分别读取并独立校验，不能假定 ETag 就是文件摘要。对照条件请求成功与版本不匹配时的结果

### object-compare — 同一份操作记录交给两个后端

依赖: object-multipart, object-s3 · 参考: RFC 9110（Conditional Requests）、Amazon S3 API Reference（GetObject、ListObjectsV2、CompleteMultipartUpload）

- [ ] 通过两个适配器重放同一份操作记录，核对完整内容、范围读和不变集合的分页遍历结果。分别记录分页令牌、条件操作和错误码的差异，不把操作语义相近当作协议兼容
- [ ] 在同一段上传中途断开连接，分别确认两个后端的发布状态与清理结果。只有共同支持的保证才作为文件客户端的前提

## 对象上的文件

Linux 应用要改文件中间的几个字节、给文件换名、让已经打开的 fd 继续有效，对象服务本身做不到这些。这里用 FUSE 提供文件接口，用现成的事务数据库保存目录、inode 和文件偏移映射，让对象服务只管数据。JuiceFS 是对照对象，盘上格式和服务协议以各自声明的契约为准。

### juicefs-meta — 改名为什么不用搬数据

依赖: object-s3 · 参考: `link(2)`、`rename(2)`、`unlink(2)`、SQLite 文档（Transactions、Atomic Commit）；实现参考 JuiceFS Community Edition `pkg/meta/`

- [ ] 单客户端先用现成事务数据库维护目录项、inode、链接数和不可变对象引用。硬链接、跨目录改名和覆盖目标只更新元数据，对象服务记录中没有数据复制
- [ ] 两个调用者竞争创建同名文件，排他创建只成功一次。提交前后分别停止进程，重开数据库看到完整旧状态或完整新状态，目录树和引用数可独立重建

### juicefs-mount — 用 Linux 程序访问对象上的文件

依赖: juicefs-meta · 参考: Linux `include/uapi/linux/fuse.h`、`Documentation/filesystems/fuse/fuse.rst`、`Documentation/filesystems/fuse/fuse-io.rst`、`fsync(2)`

前提: Linux guest 有 `/dev/fuse`；可用 libfuse 或符合 FUSE 协议的请求层。先关闭数据缓存，避免缓存命中掩盖后端行为。

- [ ] 从顺序创建、整文件写和范围读起步，用普通 Linux 程序经挂载点访问，卸载重挂后内容一致。按 inode、文件偏移和对象 key 串起一次系统调用、FUSE 请求和对象访问
- [ ] 文件打开后被改名或删除，旧 fd 仍读原内容，同名新文件有独立身份。区分内核查找引用、打开句柄和目录链接的释放时机
- [ ] 对象写失败或元数据提交失败时同步不能虚报成功。同步成功后另起客户端、丢弃本地缓存仍能读回同一版本

### juicefs-slice — 覆盖文件中间的几个字节

依赖: juicefs-mount · 参考: `pread(2)`、`truncate(2)`、`fallocate(2)`；实现参考 JuiceFS Community Edition `pkg/chunk/`、`pkg/meta/`

- [ ] 把文件偏移映射到不可变对象的片段，后写覆盖先写。跨分块写、稀疏写、截短再扩长与内存字节模型逐步一致；小覆盖写从对象请求记录证明没有重传整个大文件
- [ ] 合并碎片时并发写入，旧映射的合并结果不能覆盖较新的提交。记录合并前后的范围读次数、读放大和额外写入量

### juicefs-cache — 页缓存和本地对象缓存各省了什么

依赖: juicefs-slice · 参考: Linux `Documentation/filesystems/fuse/fuse-io.rst`、`Documentation/filesystems/fuse/fuse-caches.rst`、`mmap(2)`、`msync(2)`

- [ ] 分别预热内核页缓存、本地对象缓存和两者都冷的路径，对同一读序列统计应用字节、FUSE 请求、远端字节。顺序读和随机读对照预取命中与浪费
- [ ] 在支持共享映射的缓存模式下交替执行映射写、普通读和同步。延迟上传时能看见回写积压及背压；上传失败传到同步调用，缓存淘汰不能丢失尚未提交的数据

### juicefs-coherence — 两台机器何时切换到新版本

依赖: juicefs-cache · 参考: Linux `include/uapi/linux/fuse.h`（失效通知）、`open(2)`、`rename(2)`；实现参考 JuiceFS 文档（缓存与一致性）

前提: 两台独立 Linux 客户端访问同一个对象服务和支持并发事务的共享元数据服务。使用服务端事务协调更新，不能靠把单机数据库文件放到共享目录来代替。

- [ ] 明确单写者、关闭后重新打开可见的约定。甲同步并成功关闭，乙随后重新打开必须读到新版本，即使乙预热过数据、属性或负目录项；已打开 fd 的行为另测
- [ ] 让旧预取在失效通知之后返回，不能把旧内容重新装入新版本。两个写者竞争时，拒绝冲突或按声明顺序提交，不能静默丢掉已确认的更新

### juicefs-recovery — 对象已上传，元数据还没提交

依赖: juicefs-coherence · 参考: `fsync(2)`、`fsyncdir`（libfuse `fuse_lowlevel_ops`）、Amazon S3 API Reference（GetObject、DeleteObject）

- [ ] 在上传完成、发布映射、提交回复、旧版本回收的边界分别断网或停止客户端。以独立读者检查：已发布映射不指向缺失对象，回复丢失后能按提交身份查明结果
- [ ] 让回收与上传、合并、打开后删除并发，仍在使用的版本不会被删。待引用释放且回收完成，逐项对账可达对象、在途对象和遗留空间
- [ ] 对自研挂载与真实 JuiceFS 运行共同支持的文件操作序列，用 ext4 核对确定的单机语义；缓存可见性按各自契约判定。保留失败操作序列、提交版本和对象请求记录

## 跨多个目标的条带

一台文件服务器的网卡已经跑满，再加一台，能不能让同一个文件同时用上两条数据路径？元数据服务只告诉客户端文件的身份和布局，客户端按布局直接访问多个数据服务。用 Linux 上的普通文件、socket 和 FUSE 实现这条路径，借鉴 Lustre 的条带和 pNFS 的布局思想；实验协议只承诺自己定义的语义，互操作实验另用标准实现。

前提: 至少两个独立的数据服务，各有专用本地文件系统。起步可在同一个 guest 中使用独立进程和网络命名空间；测跨机吞吐时交代共享的物理网卡、CPU 和底层盘，多个进程不等于多份带宽。

这一组的判据：每个逻辑字节有唯一的布局解释，分段完成顺序不改变文件内容，某一段失败不能把整次操作报成成功。先限定单写者和固定布局，把并行 I/O 与副本容错分开。

### pfs-layout — 一个文件分到哪些盘上

依赖: 无 · 参考: Lustre Operations Manual（File Striping、File Layouts）、`pread(2)`、`pwrite(2)`

- [ ] 给定条带单元、目标顺序和起始目标，按逻辑范围拆出目标、目标内偏移和长度。覆盖空文件、恰好落在边界、跨一轮条带和文件尾短段
- [ ] 用逐字节轮转的独立模型核对分段结果。把各目标文件交给离线工具，仅凭布局和逻辑长度还原原文件；改变条带宽度后还原内容相同

### pfs-direct — 元数据服务不转发文件内容

依赖: pfs-layout · 参考: RFC 8881（Parallel NFS、Layouts）、`socket(7)`、`readv(2)`、`writev(2)`

- [ ] 元数据服务负责名字、文件标识、长度与布局版本，客户端从两个数据服务读写同一文件。分别统计三个端点的请求和字节，文件数据不经过元数据服务
- [ ] 改名后按原标识仍能定位数据；删除再同名创建得到新标识。旧请求不能修改新文件，各目标本地文件和客户端读回结果都与布局模型一致

### pfs-parallel — 让多个目标同时工作

依赖: pfs-direct · 参考: `epoll(7)`、`io_uring(7)`、`preadv(2)`、`tc-netem(8)`

- [ ] 串行与有界并发两种方式重放相同请求。挡住一个目标的回复，另一个目标仍能完成，跨目标读按逻辑偏移拼装，短读、乱序或重试都不重复交付字节
- [ ] 对每个目标设置在途上限，慢目标不能占光其他目标的额度。改变条带大小、并发深度和访问步长，按各目标队列与完成时间解释热点和尾延迟，不能仅凭总吞吐推断并行度

### pfs-mount — 用一个 Linux 文件驱动多条路径

依赖: pfs-parallel · 参考: Linux `Documentation/filesystems/fuse/fuse-io.rst`、`include/uapi/linux/fuse.h`、`fsync(2)`、fio 文档（Verify）

前提: guest 可挂载 FUSE，使用直接 I/O 模式隔离客户端页缓存的影响。

- [ ] 在挂载点用 fio 和普通程序跨条带读写，核对应用偏移、FUSE 请求及目标子请求之间的拆分关系。独立客户端重开后逐段校验
- [ ] 挡住一个目标的同步完成，文件 `fsync` 不能提前成功；所有相关数据及文件长度持久化后才能确认。任一目标同步失败，应用可见错误并能定位到目标和逻辑范围

### pfs-writers — 多个客户端写同一个文件

依赖: pfs-mount · 参考: RFC 8881（Layout Recall、Fencing）、`pwrite(2)`、`truncate(2)`

前提: 两个客户端使用独立挂载和连接。选定显式范围授权，冲突时等待或拒绝，不假定 Linux 本地文件锁能协调两个内核。

- [ ] 不相交范围能同时有在途写；重叠范围同一时刻只授权一个写者。交错执行的记录能还原每个范围的最终内容，两个客户端重新打开看到相同长度与字节
- [ ] 在写请求尚未到达目标时撤回布局并截短文件。所有涉及的目标拒绝旧代次后才交出新授权，迟到的写不能让截掉的数据复活；目标不可达时不能声称撤回成功

### pfs-scale — 加一台服务器到底快在哪里

依赖: pfs-writers · 参考: IOR 与 mdtest 文档、`iostat(1)`、`ss(8)`、Lustre Operations Manual（Monitoring and Statistics）

- [ ] 固定总数据量和持久性要求，对照单目标、多目标、每客户端独立文件与共享大文件。核对每个客户端的校验结果和每个目标的实际数据量，分别报告最慢客户端和总体完成时间
- [ ] 对比大量小文件与大文件流式访问。分别限制元数据服务、某条链路或某个目标盘，用 RPC 排队、链路流量和块 I/O 计数辨认瓶颈；解除限制后再次核对归因
