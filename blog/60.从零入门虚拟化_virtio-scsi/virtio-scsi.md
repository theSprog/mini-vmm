# 从零入门虚拟化：virtio-scsi

## 一、已经有 virtio-blk，为什么还要 SCSI？

### 1. 一块盘占一个设备

virtio-blk 很直接：一个设备就是一块磁盘，请求里写着“从哪个扇区开始，读还是写”。它的限制也来自这里：

- 每块盘占一个 PCI function，有自己的 BAR、自己的队列和中断。要给 Guest 接几百块盘，PCI 总线先不够用。
- 请求的种类由 VirtIO 规范逐个定义。磁盘世界里已有的能力，每一项都要等规范加一个新的请求类型和 feature。
- Guest 只能知道配置空间里有的信息。磁盘是谁生产的、序列号的正式写法、写保护，要么没有，要么另加字段。

真实服务器早就有同样的问题，答案是在磁盘和主机之间放一个控制器，磁盘挂在控制器后面，主机用一套固定的命令和每块盘对话。这套命令就是 SCSI。virtio-scsi 模拟的是那个控制器：

![一个控制器、两个 target、四个 logical unit](./assets/images/topology.svg)

| | virtio-blk | virtio-scsi |
|---|---|---|
| 一个 virtio 设备是 | 一块磁盘 | 一个控制器，后面可以有很多磁盘 |
| 请求的内容由谁定义 | VirtIO 规范 | SCSI 标准，VirtIO 只管运送 |
| Guest 里的驱动 | `virtio_blk` 一个 | `virtio_scsi` 管运送，`sd` 管磁盘 |
| Guest 里的名字 | `/dev/vda` | `/dev/sda` |

第三行是理解这个设备的关键。`sd` 驱动不知道 virtio 的存在，它对着 SATA 盘、U 盘、光纤后面的存储阵列说的是同一种话。所以 virtio-scsi 是协议里面再套一个协议，实现时也应该分成两半。

### 2. SCSI 是一种语言，不是一种线

SCSI 最初是一种并口电缆，电缆早已淘汰，留下来的是它的命令。标准因此分成两部分：命令怎样写，命令怎样送。后者叫 transport，USB、光纤、以太网（iSCSI）、SAS 都是 SCSI 的 transport，virtqueue 也是一种。

名词先讲清楚：

| 名词 | 含义 |
|---|---|
| initiator | 发命令的一方，这里是 Guest |
| target | 接收命令的一方，控制器后面的一个“地址” |
| logical unit | target 里面真正执行命令的东西，这里是一块磁盘 |
| LUN | logical unit number，logical unit 在 target 里的编号 |

磁盘要用 target 加 LUN 两级来找。真实的存储阵列是一个 target，里面划分出很多 logical unit。

## 二、一条 SCSI 命令是什么样的？

### 1. 问和答

一条命令由三样东西组成：

| 部分 | 内容 |
|---|---|
| CDB | 命令描述块，6、10、12 或 16 个字节，第一个字节是操作码 |
| 数据 | 从 Guest 到磁盘（Data-Out），或者从磁盘到 Guest（Data-In） |
| status | 一个字节：0 是 GOOD，2 是 CHECK CONDITION |

SCSI 的整数全是大端，而 VirtIO 1.x 的整数全是小端。一条 chain 里两种都有，边界正好是两个协议的边界。

在 Guest 里直接发一条试试。`scsicmd` 是本项目放进 initramfs 的小工具，参数是要收多少字节，以及 CDB 的每个字节：

```text
# scsicmd /dev/sda 36  12 0 0 0 24 0
status 0 sense 0/00/00 len 36
0000  00 00 06 12 1f 00 00 02 4d 49 4e 49 2d 56 4d 4d  ........MINI-VMM
0010  56 49 52 54 55 41 4c 20 44 49 53 4b 20 20 20 20  VIRTUAL DISK
0020  31 2e 30 20                                      1.0
```

`12` 是 INQUIRY，“你是谁”。第一个字节 `00` 表示磁盘，`06` 是它声称遵守的标准版本，后面是厂商、型号和固件版本。`24` 是 allocation length：我准备了 36 个字节的地方。

### 2. allocation length：先问一句有多长

回答比 allocation length 长时，设备只给前面一段，**不算错误**，但是回答里写着的长度字段仍然是完整的长度。Guest 于是可以分两次问：先用很小的长度取得开头，看到完整长度，再用正好的长度重新问。

Linux 读磁盘的附加信息时就是这样，下面是用 tracepoint 记下的 CDB：

```text
12 01 83 00 04 00      取第 83 页，只要 4 个字节，里面有这一页的长度
12 01 83 00 12 00      再取一次，这次要完整的 0x12 个字节
```

如果设备按截断后的长度去填长度字段，第二次询问就会一样短，信息就悄悄丢了。

### 3. 失败时发生了什么：sense

status 只有一个字节，说不清原因。CHECK CONDITION 的意思是“出事了，详情见 sense”。sense 里最重要的是三个数字：

| 字段 | 作用 | 例子 |
|---|---|---|
| sense key | 大类，决定 Guest 怎么处理 | 3 介质错误，5 请求不合法，6 unit attention，7 写保护 |
| ASC / ASCQ | 细分的原因 | `11/00` 读不出来，`20/00` 不认识的操作码，`21/00` 地址越界 |

```text
# scsicmd /dev/sda 0  42 0 0 0 0 0 0 0 0 0
status 2 sense 5/20/00 len 0
```

`42` 是 UNMAP，本实现没有做，回答是“请求不合法，不认识的操作码”。这不是故障，而是 SCSI 里探测能力的正常手段：试一下，看回答。`sd` 驱动初始化时就会碰到几次这样的回答，然后换一种办法。

大类比细节重要。同样是读失败，3 会让 Linux 报告 `critical medium error` 并把错误交给应用；5 说明是请求的错，重试没有意义；6 则表示应该重试。

## 三、Guest 怎样找到磁盘？

### 1. 逐个敲门

控制器的配置空间里只有上限（最大的 target 号、最大的 LUN），没有清单。Guest 要一个个去问。给一个控制器挂两块盘（target 0 的 LUN 0 和 LUN 300），把 Guest 启动时的命令按顺序记下来：

| 发给 | 命令 | 目的 |
|---|---|---|
| target 0，LUN 0 | INQUIRY，然后是几页附加信息 | 这里有没有东西，是什么 |
| target 0，LUN 0 | REPORT LUNS | 这个 target 里还有谁 |
| target 0，LUN 300 | INQUIRY，附加信息 | 清单里的下一个 |
| target 1 到 255，LUN 0 | 每个一条 INQUIRY | 都不存在 |

对不存在的 target，控制器在 VirtIO 这一层回答 `BAD_TARGET`，命令根本没有送到任何磁盘。

那么 target 存在、但是没有 LUN 0 呢？REPORT LUNS 是发给 LUN 0 的，它不能因此失败，否则后面的 LUN 永远找不到。SCSI 为此规定：发给不存在的 LUN 时，INQUIRY 返回一个特殊的设备类型 `7f`，意思是“这个编号上没有东西”；REPORT LUNS 照常返回清单；其余命令以 `5/25/00` 失败。

### 2. 为什么 300 变成了 16684？

上面的 LUN 300 在 Guest 里的地址是：

```text
sd 0:0:0:16684: [sdb] ...
```

LUN 在命令里是 8 个字节的结构，本来是为多级寻址设计的，每级 2 字节，每级的最高两位说明这一级是哪种写法：

| 最高两位 | 名字 | 能表示 |
|---|---|---|
| 00 | peripheral device addressing | 0 到 255 |
| 01 | flat space addressing | 0 到 16383 |

300 只能用第二种，写出来是 `0x4000 | 300`，也就是 `0x412c`，十进制正是 16684。Linux 把这两个字节当作一个整体来编号，不去掉写法的标记，发命令时原样放回去。这不是错误，两边只要对写法的理解一致就行。同一个 LUN 0 也可以写成 `0x4000`，设备两种都要认。

### 3. 认识一块盘

`sd` 驱动接手之后，还要问清楚怎么用它：

| 命令 | 问什么 | 本实现的回答 |
|---|---|---|
| TEST UNIT READY | 现在能用吗 | 第一次失败，因为磁盘刚上电，第二次成功 |
| READ CAPACITY(16) | 有多大 | **最后一块的地址**，不是块数 |
| MODE SENSE，第 3F 页 | 写保护了吗 | 看镜像是不是只读 |
| MODE SENSE，第 08 页 | 有没有写缓存 | 有 |

READ CAPACITY 的回答是经典的差一错误来源：1000 块的盘要回答 999。答成 1000，Guest 会以为多出一块，在最后一块上读写失败。

## 四、VirtIO 这一半做什么？

### 1. 三种队列

| 队列 | 内容 |
|---|---|
| 0，控制队列 | task management：中止命令、复位磁盘 |
| 1，事件队列 | 设备主动报告磁盘的增减。Guest 预先放好空 buffer，有事才还 |
| 2 起，请求队列 | 命令。默认每个 vCPU 一个 |

事件队列上的 buffer 一直不还，看上去像是卡住了，其实是没有事情发生。本实现的磁盘在启动时就定了，不会增减。

### 2. 一条命令的 chain

| 方向 | 内容 | 字节 |
|---|---|---|
| 设备可读 | LUN 地址、命令编号、优先级 | 19 |
| 设备可读 | CDB | `cdb_size`，默认 32 |
| 设备可读 | Data-Out | 写命令的数据 |
| 设备可写 | sense 长度、residual、status、response | 12 |
| 设备可写 | sense | `sense_size`，默认 96 |
| 设备可写 | Data-In | 读命令的数据 |

`cdb_size` 和 `sense_size` 在配置空间里，由 Guest 写。设备通常只提供信息，而这里 Guest 的一次写会改变之后每条 chain 的布局：同样的字节，偏移 51 处可能是 CDB 的一部分，也可能是数据。因此这两个值不能当作常数，复位时还要恢复成默认值。

### 3. 两层结果

注意 `response` 和 `status` 是两个字段：

- `response` 是 VirtIO 的：命令有没有送到。target 不存在、buffer 比 CDB 要求的短，都在这里报告。
- `status` 是 SCSI 的：磁盘执行的结果。只有 `response` 是 OK 时才有意义。

磁盘读失败时，`response` 是 OK，因为运送工作没有出错。如果把两层混在一起，用 `response` 报告磁盘错误，Guest 会认为是控制器的问题，去重试、复位控制器，而不是把坏块报告给应用。

`residual` 是没有传输的字节数。INQUIRY 准备了 4096 字节却只收到 36，就要靠它算出来。

## 五、写完成了，数据在哪里？

### 1. 写缓存是协议的一部分

MODE SENSE 第 08 页里有一位 WCE，表示写缓存打开：WRITE 命令完成时，数据可能还在易失的缓存里。对本实现来说，缓存就是 Host 的页缓存，Host 断电时会丢。所以必须如实报告 WCE，Guest 看到它，才会在需要持久化的时候多做一步。

那一步有两种做法：

| 做法 | 保证什么 |
|---|---|
| SYNCHRONIZE CACHE | 之前完成的所有写都落盘 |
| WRITE 带 FUA 位 | 只有这一次写落盘后才完成 |

### 2. 和 virtio-blk 并排看

文件系统提交一次日志，要求是：日志内容先落盘，然后写一个提交标记，标记也要落盘。在 Guest 里对两块盘各做一次 `dd ... conv=fsync`，用 `block_rq_issue` 和 `scsi_dispatch_cmd_start` 两个 tracepoint 记录最后几步：

| 步骤 | virtio-blk | virtio-scsi |
|---|---|---|
| 日志内容 | 写 | WRITE(10) |
| 内容落盘 | flush | SYNCHRONIZE CACHE(10) |
| 提交标记 | 写 | WRITE(10)，CDB 是 `2a 08 ...`，`08` 就是 FUA |
| 标记落盘 | flush | 不需要 |

virtio-blk 没有 FUA，内核用“写加上一次 flush”代替，多一个来回。SCSI 从一开始就有这一位。对应的开关在 `/sys/block/<盘>/queue/fua` 里看得到，一个是 0，一个是 1。

要注意省下的是什么：Host 上 FUA 写仍然是写加上 `fdatasync`，落盘的工作没有减少，减少的是 Guest 和 Host 之间的一次往返。

带 FUA 的读也有意义：返回的内容必须已经在介质上。缓存里有还没落盘的新数据时，要先落盘再读，否则 Guest 看到了内容，断电后它却消失了。

## 六、设备也有记忆

### 1. unit attention：我刚才失忆了

磁盘复位之后，之前的一些约定就没有了。Guest 未必知道发生过复位，比如复位是另一台主机发起的。SCSI 的办法是让磁盘记住这件事，等下一条命令来时**故意失败**一次：

```text
# scsicmd /dev/sda reset
reset done
# scsicmd /dev/sda 0  0 0 0 0 0 0
status 2 sense 6/29/03 len 0
# scsicmd /dev/sda 0  0 0 0 0 0 0
status 0 sense 0/00/00 len 0
```

两条命令一模一样，第一条失败，第二条成功。sense key 6 是 unit attention，`29/03` 说明是复位造成的。那条命令没有执行，重发即可。启动时内核日志里的 `Power-on or device reset occurred` 就是它，是正常现象。

INQUIRY 和 REPORT LUNS 是例外，任何时候都照常执行，而且不清除记录。否则扫描程序会把“刚刚复位过”这件重要的事情消耗掉，真正使用磁盘的驱动反而不知道。

### 2. 中止一条已经完成的命令

控制队列上的 task management 让 Guest 可以说“编号为 X 的命令不要了”。成功的含义很强：**从现在起，设备不会再碰那条命令的 buffer。** Guest 随后就会把这块内存挪作他用。

本实现的命令是同步执行的，没有执行到一半的命令，似乎直接回答成功就行。漏洞在于队列是独立的：

| 顺序 | Guest | 设备 |
|---|---|---|
| 1 | 把写命令 X 放进请求队列 | 还没有看到 |
| 2 | 把“中止 X”放进控制队列 | |
| 3 | | 先处理控制队列，回答“成功” |
| 4 | 收回 X 的 buffer，写入别的内容 | |
| 5 | | 处理请求队列，把那块内存的新内容写进磁盘 |

磁盘就这样被写坏了。所以回答之前，要先把此刻已经在各个请求队列里的命令全部完成。复位也一样，顺序还不能反：先复位再完成旧命令，本该交给之后命令的 unit attention，就会被复位之前的命令拿走。

等待也不能没有尽头。Guest 可以一直往队列里放新命令，但是队列里同时最多只有 Queue Size 条，处理这么多批之后，在“中止”之前放进来的一定都完成了。

## 七、代码怎样分层？

### 1. 磁盘这一半不知道 virtio

```text
include/scsi/scsi.h     一条命令：CDB、两个方向的数据区、status、sense
src/scsi/target.c       按 LUN 找磁盘，REPORT LUNS，不存在的 LUN
src/scsi/disk.c         每条命令的语义，后端是 struct blockdev
src/virtio/scsi.c       chain、地址、response、task management
```

两半之间只有一个结构：

```c
struct scsi_req {
    uint8_t             cdb[SCSI_CDB_MAX];   /* transport 填 */
    unsigned            cdb_len;
    const struct iovec *out, *in;
    int                 n_out, n_in;

    uint8_t  status;                         /* 执行之后填 */
    uint8_t  sense[SCSI_SENSE_LEN];
    size_t   done;
    bool     overrun;
    ...
};
```

U 盘用的 Bulk-Only Transport 送的也是 CDB，收的也是 status，换一个 transport 时下面三层都不用动。磁盘后端又和 AHCI、virtio-blk 共用，所以同一个镜像可以用三种方式接给 Guest。

`overrun` 说明了边界应该划在哪里。命令要 8 KiB，Guest 只给了 4 KiB 的 buffer，SCSI 这一层能发现，但是怎样报告因 transport 而异：virtio 有专门的 `response`，USB 有自己的错误流程。所以 SCSI 层只置一个标志，不替 transport 做决定。

### 2. CDB 要先复制

CDB 在 Guest 内存里，Guest 的另一个 vCPU 可以随时改它。如果先检查地址没有越界，再从同一处读一遍地址去执行，两次读到的可能不同，检查就白做了。先复制一份，之后检查和执行都只看副本，这类问题就不存在。

数据区不用复制，它的内容改了只影响数据本身，不影响访问的范围。

### 3. 不支持的就明说

SCSI 的命令有几百条，本实现只有十几条。没有实现的一律回答 `5/20/00`，Guest 会换一种办法。危险的是另一种情况：操作码认识，某个选项不支持，却当作没看见。例如 SYNCHRONIZE CACHE 有一位 IMMED，意思是“先回答，再慢慢落盘”。忽略它，数据是安全的，但是 Guest 以为命令会立刻返回，实际却等了一次落盘，它没有办法知道设备没有照做。所以统一回答 `5/24/00`，请求里的某个字段不合法，并在 sense 里指出是 CDB 的第几个字节。

## 八、反直觉的地方

- **磁盘坏了，运送是成功的。** `response` 和 `status` 描述的是两层，坏块出现在 `status` 里。
- **一条健康的磁盘，第一条命令就该失败。** 上电之后的 unit attention 是必须的，不是故障。
- **长度字段可以比给出的数据长。** 截断的回答里仍然写着完整的长度，这正是 Guest 需要的。
- **一条 chain 里有两种字节序。** 外层小端，CDB、sense 和参数全是大端。
- **没有正在执行的命令，也不能立刻回答“已中止”。** 还没取出来的命令同样算数。
- **Linux 几乎不会主动中止命令。** `virtio_scsi` 驱动在命令超时时只是重新计时，因为虚拟磁盘慢往往是 Host 忙，中止并不能让它变快。所以 task management 写错了，平时根本看不出来。

## 九、为什么验证是充分的？

两半分开写，也就可以分开验证：

| 判据 | 覆盖什么 |
|---|---|
| SCSI 层的单元测试 | 没有 virtqueue，直接给 CDB。期望值照着标准的表格手工写成字节，不引用实现里的常量，否则常量写错时两边会一起错 |
| 落盘的先后 | `fdatasync` 换成替身，在它被调用的时刻去看镜像里已经有什么。只数次数，分不清“写完再落盘”和“落盘再写” |
| virtio 层的单元测试 | chain 的任意切分，地址的每种写法，改过的 `cdb_size` 和 `sense_size` |
| 中止的顺序 | 先放 160 条命令到两个队列里，不通知设备，再发复位。要求这些命令全部成功，而且没有一条看到 unit attention |
| 没改过的 Linux | 扫描出的地址、大小、序列号、只读属性与命令行一致；写入由 Host 直接核对镜像；镜像中途截短时内核报告 Medium Error，之后照常使用 |

倒数第二行正是 Linux 不会走到的路径，只靠启动一个系统来验证，永远发现不了那里的错误。把“先完成再回答”去掉、把两步对调、只处理一批、只处理一个队列，这四种改法各自都会让这条用例失败。

## 十、自己动手

准备两块盘并启动：

```sh
truncate -s 64M a.img; mke2fs -q -t ext4 a.img
truncate -s 64M b.img
./build/vmm --mode linux --smp 2 --mem 512M \
    --device virtio-scsi-pci,id=s0 \
    --drive id=d0,file=a.img --device scsi-hd,drive=d0,bus=s0.0 \
    --drive id=d1,file=b.img --device scsi-hd,drive=d1,bus=s0.0,lun=300 \
    --append 'trace_event=scsi:scsi_dispatch_cmd_start' \
    --initrd build/initramfs.cpio.gz guest-kernel/vmlinux
```

Guest 里，先看启动时的扫描，再看一次提交：

```sh
mount -t tracefs t /sys/kernel/tracing; cd /sys/kernel/tracing
grep -o ' id=.*lun=[0-9]*\|raw=.*' trace | head -40
ls /sys/bus/scsi/devices; cat /sys/block/sda/queue/fua

D=/dev/$(ls /sys/bus/scsi/devices/0:0:0:0/block)
mkdir -p /m; mount -t ext4 $D /m; sync; echo > trace
dd if=/dev/zero of=/m/f bs=4k count=1 conv=fsync; grep -o 'raw=.*' trace
```

然后和磁盘直接对话：

```sh
scsicmd $D 36 12 0 0 0 24 0          # 你是谁
scsicmd $D 32 9e 10 0 0 0 0 0 0 0 0 0 0 0 20 0 0    # 最后一块的地址
scsicmd $D 0 42 0 0 0 0 0 0 0 0 0    # 不支持的命令
scsicmd $D reset; scsicmd $D 0 0 0 0 0 0 0; scsicmd $D 0 0 0 0 0 0 0
```

再做一个对照：把 `scsi-hd` 换成 `virtio-blk-pci`（去掉控制器和 `bus=`），`trace_event` 换成 `block:block_rq_issue`，重复那次 `dd`，数一数 `FF`（flush）出现了几次。

运行测试：

```sh
make test unit virtio-scsi
tests/mutate.py virtio-scsi
```

## 十一、参考资料

- OASIS Virtual I/O Device (VIRTIO) Version 1.4，SCSI Host Device：队列、配置空间、请求格式、task management 的要求
- T10 SAM-5：target 与 logical unit 的模型、LUN 的写法、unit attention；SPC-4：INQUIRY、REPORT LUNS、MODE SENSE、sense 格式；SBC-3：READ CAPACITY、READ、WRITE、SYNCHRONIZE CACHE
- Seagate SCSI Commands Reference Manual（`ref/` 目录）：上面几份标准中磁盘命令的逐字段说明
- Linux `include/uapi/linux/virtio_scsi.h`、`drivers/scsi/virtio_scsi.c`、`drivers/scsi/scsi_scan.c`、`drivers/scsi/sd.c`
