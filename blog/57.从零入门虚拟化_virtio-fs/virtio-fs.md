# 从零入门虚拟化：virtio-fs

## 一、为什么不直接给 Guest 一块磁盘？

### 1. 磁盘不能共享

想让 Guest 用 Host 上的一个目录，最先想到的是把目录做成磁盘镜像挂给它。这行不通，因为磁盘只提供“读写第 N 个扇区”，目录、文件名、权限全是文件系统解释出来的，而解释扇区的是 Guest 内核。Host 如果同时挂载这份镜像，两个内核会各自缓存、各自修改同一批元数据，互相不知道对方做了什么，文件系统很快就坏了。

要让两边同时使用同一批文件，就只能有一方解释扇区。文件系统留在 Host，Guest 发来的请求提高一层，从“读第 N 个扇区”变成“打开这个文件”“把它改名”。

| | virtio-blk | virtio-fs |
|---|---|---|
| 请求的单位 | 扇区 | 文件操作 |
| 文件系统在哪 | Guest | Host |
| Host 能否同时使用这些文件 | 不能 | 能 |
| 适合 | 系统盘、数据库 | 共享源码目录、容器镜像、构建产物 |

### 2. 请求的格式：直接用 FUSE

文件操作有几十种，每种都要规定参数和错误码。virtio 规范没有重新发明这套格式，而是用了 Linux 已有的 FUSE 协议。

FUSE 本来的用途是在用户态写文件系统。内核把 VFS 操作编码成消息，经 `/dev/fuse` 交给一个用户态进程，进程回答之后内核再把结果交给应用。virtio-fs 只换掉了中间的搬运工具：

| | 普通 FUSE | virtio-fs |
|---|---|---|
| 客户端 | 内核的 FUSE 模块 | Guest 内核的 FUSE 模块，同一份代码 |
| 传输 | `/dev/fuse` | virtqueue |
| 服务端 | 同一台机器上的进程 | Host 上的进程 |

所以 virtio-fs 这个设备本身非常薄。规范里属于它自己的内容只有队列怎么分、配置空间有两个字段，其余都是 FUSE。

### 3. 名字和边界

| 名字 | 是什么 |
|---|---|
| FUSE | 文件操作的消息格式，以及内核里的客户端 |
| virtio-fs | 用 virtqueue 传 FUSE 消息的 virtio 设备 |
| virtiofs | Guest 里挂载时写的文件系统类型，`mount -t virtiofs` |
| virtiofsd | Host 上的服务端程序，把 FUSE 请求变成对一个目录的系统调用 |
| vhost-user | VMM 把 virtqueue 交给另一个进程处理时用的协议，和文件系统无关 |

最后一行值得多说一句。virtio-fs 规范没有规定服务端在哪里。它可以是独立的进程，也可以写在 VMM 里。放在独立进程里的理由是隔离：服务端要处理 Guest 任意填写的文件名和参数，还要按 Guest 的要求切换用户身份，把它关进自己的 namespace 比让它和 VMM 共用权限更安全。

## 二、一个请求的一生

### 1. 队列

| 编号 | 名字 | 放什么 |
|---|---|---|
| 0 | hiprio | `FUSE_FORGET`、`FUSE_BATCH_FORGET`、`FUSE_INTERRUPT` |
| 1 起 | request | 其他全部请求 |

为什么要单独分出 hiprio？

服务端为每个被 Guest 查过的文件保留一份状态，通常是一个打开的 fd。Guest 内核丢掉缓存里的 inode 时，用 `FORGET` 告诉服务端可以释放了。`INTERRUPT` 用来取消一个正在处理的请求。假如它们和普通请求排在同一个队列里，队列被慢请求占满时，取消请求的消息自己也排不进去。

规范还定义了一个通知队列，用 feature 位 `VIRTIO_FS_F_NOTIFICATION` 开启。它有个容易忽略的后果：开启之后它占用 1 号，request 队列从 2 号开始。所以在两边都支持之前不能提供这个 feature，否则两边对编号的理解会错开一位。

### 2. 配置空间

```c
struct virtio_fs_config {
    __u8   tag[36];
    __le32 num_request_queues;
};
```

`tag` 是挂载时用的名字。磁盘设备在 Guest 里会得到 `/dev/vda` 这样的名字，文件系统设备没有设备文件，Guest 凭 tag 找它：

```sh
mount -t virtiofs <tag> /mnt
```

它是定长字段，不足 36 字节用 0 补齐，正好 36 字节时没有结尾的 0。把它当 C 字符串处理的代码，遇到 36 字节的 tag 会读过界。

`num_request_queues` 不包含 hiprio，因此设备的队列总数比它多 1。

### 3. 请求的内存布局

一次读文件的请求由四段组成，前两段设备只读，后两段设备可写：

| 段 | 内容 |
|---|---|
| `fuse_in_header` | 操作码、请求编号、目标 inode、调用者的 uid / gid / pid |
| `fuse_read_in` | 文件句柄、偏移、长度 |
| `fuse_out_header` | 错误码、总长度 |
| 数据 | 读到的内容，直接落在 Guest 页缓存的页里 |

FUSE 里的 in 和 out 是对服务端说的：in 是送进去的参数，out 是送出来的结果。virtio 描述符里的“设备可写”恰好对应 out，两套词的方向相同但说法不同，读代码时容易绕晕。

header 里的 uid 是 Guest 说了算的。服务端没有办法验证，只能相信它，所以“Guest 里哪个用户能读哪个文件”由 Guest 内核自己检查，服务端防的是整个 Guest 越出共享目录。

### 4. Queue Size 决定一次能读多大

FUSE 一个请求最多传 1 MiB，也就是 256 个 4 KiB 页，每页占一个描述符，再加几个 header。Linux 驱动按 Queue Size 减去 header 的数量来限制每个请求的页数。环只有 128 项时，1 MiB 的读会被拆成好几个请求。所以这个设备的环取 1024，不受它限制。

## 三、本 VMM 的实现

### 1. 命令行

```sh
virtiofsd --socket-path=/tmp/fs.sock --shared-dir=/path/to/dir &
vmm --mem-backend memfd --device virtio-fs-pci,vhost-user=/tmp/fs.sock,tag=share ...
```

也有 `virtio-fs-mmio`。`--mem-backend memfd` 是必须的，因为 virtiofsd 要把 Guest 的内存映射进自己的进程，才能读到队列和数据。

### 2. 为什么代码这么少

设备需要的几件事都已经有人做了：

| 事情 | 由谁做 |
|---|---|
| Guest 看到的 PCI / MMIO 设备、feature 协商 | virtio transport |
| 把内存、环的地址、kick 和中断的 eventfd 交给 virtiofsd | vhost-user front end（`src/vhost/user.c`） |
| 理解 FUSE 请求 | virtiofsd |

`src/vhost/user_fs.c` 只剩两件事：说明这是什么设备，以及填配置空间。数据路径不经过 VMM：Guest 的通知由 KVM 直接写进 virtiofsd 等着的 eventfd，virtiofsd 完成后写另一个 eventfd，KVM 直接注入中断。

### 3. 有专用队列时，默认队列数怎么算

磁盘的每个队列都一样，“每个 vCPU 一个”就是合理的默认值。virtio-fs 不能照搬：单 vCPU 的 VM 会得到一个队列，而那是 hiprio，一个普通请求都发不出去。

所以设备类型要声明自己有几个专用队列。这个数从后端支持的总数里先扣掉，剩下的再和 vCPU 数比较，最后加回去：

```text
request 队列数 = min(vCPU 数, 后端队列数 - 专用队列数)
队列总数       = 专用队列数 + request 队列数
```

后端的队列只够专用队列时，启动直接报错。virtiofsd 当前的实现固定只有 1 个 request 队列，所以无论多少 vCPU，结果都是 2 个队列。

### 4. tag 由谁给

virtiofsd 也有 `--tag` 选项，加上之后会经 vhost-user 的配置空间消息提供 tag。这里没有使用它：不加 `--tag` 的 virtiofsd 不支持这条消息，而且同一个目录可以给几台 VM 用，在每台里叫什么是 VM 的配置。`num_request_queues` 也必须由 VMM 填，因为只有它知道最后用了几个队列。

## 四、两份页缓存

### 1. 问题从哪里来

![同一个文件在 Guest 和 Host 各有一份页缓存](./assets/images/caches.svg)

Guest 读文件时，数据先进入 Guest 的页缓存，再次读同一段可以直接从那里拿。于是同一个文件在 Guest 和 Host 的内存里各有一份，任何一边修改之后，另一边什么时候看到就成了问题。

两个方向并不对称：

- **Guest 写，Host 看。** Guest 的 `write` 默认是写穿的，每次都变成 `FUSE_WRITE`，返回时数据已经在 Host 的页缓存里，Host 上的进程立刻看到。经映射写入的页要等回写，`msync` 返回后可见。
- **Host 写，Guest 看。** 没有人通知 Guest。Guest 只有在自己向 Host 核对时才会发现。

### 2. Guest 什么时候核对

由 virtiofsd 的 `--cache` 决定：

| 策略 | 目录项和属性可以缓存多久 | 文件内容 |
|---|---|---|
| `never` | 不缓存 | 不缓存，每次读都发请求 |
| `auto`（默认） | 1 秒 | 缓存，每次打开文件时丢掉旧的，打开期间发现 mtime 或大小变了也丢掉 |
| `metadata` | 实际上一直有效 | 不缓存 |
| `always` | 实际上一直有效 | 缓存，重新打开也继续用 |

`auto` 的保证可以分成两条。内容：重新打开文件，读到的一定是 Host 上现在的内容，因为打开时旧缓存已经丢掉。目录项和属性：`ls`、`stat` 最多落后 1 秒，到期后重新向 Host 核对；核对时如果发现 mtime 变了，文件内容的缓存也一并作废。

### 3. 映射不会自己更新

访问已经映射好的页面不进入内核，也就不会触发任何核对。Guest 里一个进程映射了文件之后只读映射，Host 怎么改它都看不到，过多久都一样。

但是只要 Guest 里有任何进程对这个文件做一次 `stat` 或重新打开，内核就会发现 mtime 变了，作废缓存页，同时把它们从所有映射里摘掉。原来那个进程下一次访问时缺页，重新向 Host 要，于是看到了新内容。

`--cache never` 看起来能解决这个问题，实际上走到了另一头：没有页缓存，就没有东西可以映射，`mmap(MAP_SHARED)` 直接返回 `ENODEV`。

想让两边看到的真正是同一份内存，需要让 Guest 直接映射 Host 的页缓存，规范里叫 DAX 窗口。它要求服务端能让 VMM 在运行中把文件的一段映射进 Guest 的物理地址空间，本实现没有提供；驱动发现没有这个窗口时自动用普通的读写请求。

## 五、用户身份

### 1. 不需要 root

virtiofsd 要能以 Guest 指定的 uid 创建文件，听起来必须用 root 运行。它的办法是 user namespace：在自己的 namespace 里当 root，再把 namespace 里的 uid 映射到 Host 上的 uid。

| 启动方式 | Guest 里的 root | Guest 里的其他用户 |
|---|---|---|
| 普通用户，不加参数 | 能读写，文件属主是运行 virtiofsd 的用户 | 不能成为文件的属主，`chown` 返回 `EINVAL` |
| `--uid-map :0:$(id -u):1:` | 对应运行 virtiofsd 的用户，Guest 看到的属主是 0 | 同上 |
| 再加 `--uid-map :1:100000:65535:` | 同上 | uid N 对应 Host 上的 100000 + N - 1 |

gid 有对应的 `--gid-map`。最后一种要占用 `/etc/subuid`、`/etc/subgid` 里分给当前用户的一段 uid，由 `newuidmap`、`newgidmap` 完成映射。

Guest 的 root 不能越过 Host 的规则。例如在共享目录里 `mknod` 一个字符设备会失败，因为 user namespace 里的 root 没有这个权限。

## 六、最反直觉的地方

### 1. 服务端死了，重启命令也会卡住

virtiofsd 被杀时，VMM 发现 socket 断开，把设备置为 `DEVICE_NEEDS_RESET` 并通知 Guest。但是 Linux 的 virtiofs 驱动不处理这个状态，已经发出和之后发出的请求都永远等不到回复，访问挂载点的进程卡住不动。

没有碰挂载点的程序不受影响，但有一个操作会间接碰到它：`sync`。它要等每个文件系统写完，而 virtiofs 的同步也是一个请求。`reboot` 默认先 `sync`，于是重启命令自己也卡住了，要用 `reboot -n -f` 跳过。

### 2. Guest 重启不需要服务端配合

virtiofsd 里保存着 Guest 打开的文件和查过的 inode，Guest 突然复位时没有机会逐个释放。重启后的 Guest 从 `FUSE_INIT` 开始，而规范规定新的 `FUSE_INIT` 结束旧的会话，服务端收到它就清掉全部旧状态。所以 VMM 只需要在复位时停下队列、等在途请求做完，重新协商后再交出去。

### 3. 进程活着，只服务一次

virtiofsd 在 VMM 断开后自己退出，因为会话状态随着这台 VM 一起结束了。重新启动 VMM 之前要先重新启动它。

## 七、为什么现有验证足够

### 1. 判据

virtiofsd 是独立的实现，Guest 用的是 Linux 自己的驱动，所以队列编号或配置空间错了，挂载或第一个请求就会失败。在这个基础上：

| 要证明的事 | 判据 |
|---|---|
| 两侧一致 | 同一条命令在两侧各执行一次，列出每个文件的类型和权限、大小、硬链接数、链接目标、内容摘要，逐行相同。每一类改动另外核对一个具体结果，因为两边都没变时也相同 |
| 双向 | 先在 Guest 改、再在 Host 改，每次都比较 |
| mmap | Guest 经映射写入，Host 读到；Guest 先映射并读出旧内容，Host 改写之后，同一个映射里出现新内容 |
| 队列编号 | 丢弃 Guest 的 inode 缓存之后 hiprio 队列有中断，驱动只往那里放 `FORGET` |
| 不经过 VMM | VMM 自己发出的 MSI-X 消息数是 0 |
| 重启 | 带着在途的写 `reboot -f`，重新挂载后两侧仍一致 |
| 崩溃 | `kill -9` 之后报错里有 socket 和 pid，磁盘照常写入，VM 能重启 |

单元测试核对 e2e 里看不出来的部分：不同 vCPU 数和后端队列数下的队列总数、36 字节的 tag、后端只有一个队列时拒绝启动。

### 2. 自己动手

```sh
mkdir -p /tmp/share && echo hello > /tmp/share/a
/usr/lib/virtiofsd --socket-path=/tmp/fs.sock --shared-dir=/tmp/share \
    --uid-map ":0:$(id -u):1:" --gid-map ":0:$(id -g):1:" --log-level debug &

./build/vmm --mode linux --smp 2 --mem 512M --mem-backend memfd \
    --device virtio-fs-pci,vhost-user=/tmp/fs.sock,tag=share \
    --initrd build/initramfs.cpio.gz <vmlinux>
```

Guest 里：

```sh
mkdir /mnt && mount -t virtiofs share /mnt
cat /sys/fs/virtiofs/*/tag
grep virtio /proc/interrupts      # hiprio 和 requests.0 各一行
```

然后观察：

- virtiofsd 的日志：`ls`、`cat`、`mv` 各变成哪些 FUSE 请求。连续 `cat` 同一个文件两次，第二次没有 `Lookup`（目录项还没过期），但仍有 `Open` 和 `Read`。换成 `--cache always` 再试，第二次连 `Read` 也没有了；
- Guest 里执行 `mapfile wait /mnt/a world 10 nostat &`，再在 Host 上执行 `printf world | dd of=/tmp/share/a conv=notrunc`：10 秒后打印 `stale hello`。去掉 `nostat` 再试，1 秒左右就看到 `world`；
- 重启 virtiofsd 时加上 `--cache never`，同一条 `mapfile` 命令报 `No such device`；
- Guest 里 `echo 2 > /proc/sys/vm/drop_caches`，看 hiprio 的中断数增长。

## 参考资料

- OASIS VirtIO Specification：File System Device 一章（Virtqueues、Device configuration layout、High Priority Queue、DAX Window、Security Considerations）
- `include/uapi/linux/virtio_fs.h`、`include/uapi/linux/fuse.h`
- Linux `fs/fuse/virtio_fs.c`：`virtio_fs_setup_vqs`、`virtio_fs_send_req`、`virtio_fs_get_tree`；`fs/fuse/inode.c`：`fuse_change_attributes_i`、`fuse_sync_fs`；`fs/fuse/file.c`：`fuse_file_mmap`
- virtiofsd 的 README：`--cache`、`--uid-map`、`--allow-mmap`、Running as non-privileged user
- `user_namespaces(7)`、`subuid(5)`、`newuidmap(1)`
