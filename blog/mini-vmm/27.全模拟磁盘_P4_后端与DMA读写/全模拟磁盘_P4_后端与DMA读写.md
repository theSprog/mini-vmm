IDENTIFY 之后，Linux 已经知道这块盘有多大、支持哪些命令，也用 SET FEATURES 定好了传输模式。接下来盘真正开始存取数据：命令 FIS 给出 LBA 和扇区数，PRDT 给出 guest 内存里的缓冲区，HBA 在两者之间搬运字节。我们要看的是：字节最后落在 host 的什么地方，guest 交来的缓冲区地址为什么要一项一项地检查，以及“写缓存”在一块虚拟盘上对应的是什么。

这一篇里的读写命令指非 NCQ 的 READ DMA / WRITE DMA 和它们的 EXT 版本。Linux 默认用 NCQ 命令读写数据，所以下面的实验大多加了 `libata.force=noncq`，让 libata 改用这几条命令。

## 一、前端与后端

### 1.1 磁盘控制器只说三个动作

网卡可以拆成两半：e1000 是前端，只和 guest 的寄存器、描述符打交道；TAP 是后端，负责把帧送进 host 的网络栈。磁盘也是这样拆的。AHCI 控制器是前端，负责寄存器、命令列表、FIS 和 DMA；`--drive` 是后端，只负责把字节读写到 host 上的一个文件。两者之间只有三个动作：

| 动作 | 函数 | 含义 |
|---|---|---|
| 读 | `blk_preadv(bd, iov, iovcnt, offset)` | 从字节偏移 `offset` 开始，读满整个 iovec |
| 写 | `blk_pwritev(bd, iov, iovcnt, offset)` | 把整个 iovec 写到 `offset` |
| 刷盘 | `blk_flush(bd)` | 之前写入的数据落到稳定存储 |

接口用字节偏移，不用扇区号。扇区大小属于前端的语义：AHCI 盘的逻辑扇区是 512 字节，后面的 NVMe 可以用 4096 字节的 LBA 格式，virtio-blk 又有自己的约定。后端只给出镜像的字节数，换算成多少个扇区、尾部不满一个扇区的字节怎么处理，由前端决定。

这样分开的好处要等到后面的里程碑才看得出来：NVMe 和 virtio-blk 都会直接用这个后端，到 io-uring 里程碑，三个前端也会一起从同步读写换成异步提交。前端一律不碰后端的 fd，`AGENTS.md` 的分层规则写的就是这一条。

### 1.2 raw 镜像

后端目前只支持 raw 格式：镜像文件的第 N 个字节就是磁盘的第 N 个字节，没有头部，也没有元数据。这样 host 侧不需要任何专用工具：

```sh
truncate -s 64M disk.img                       # 一块全零的空盘
mke2fs -q -t ext2 -d rootdir disk.img 64M      # 直接把 rootdir 做成 ext2，不需要 root
debugfs -R "dump /up out" disk.img             # 从 guest 写过的盘里取出一个文件
```

本篇的端到端验证完全靠这三条命令：数据由 VMM 一侧生产，由另一侧校验。

`blockdev_open()` 打开镜像时做三件事：

- **加锁。** 可写盘加排他锁（`flock(LOCK_EX)`），只读盘加共享锁。两个 VMM 同时写同一个镜像，各自的 guest 文件系统会互相踩坏对方的元数据，所以第二个 VMM 在启动阶段就会失败，报 `is locked by another process`。
- **取容量。** 用 `lseek(fd, 0, SEEK_END)` 取得字节数，不用 `fstat`：`--drive` 也可以指向一个块设备，而块设备的 `st_size` 是 0。空文件直接报错，并提示用 `truncate` 先建好。
- **记一行日志。** 例如 `drive d0: /path/disk.img, 67108864 bytes`。VMM 退出时 `blockdev_close()` 再记一行统计：`drive d0: read 352 ops 33931264 bytes, write 31 ops 8702976 bytes, 13 flushes, 0 errors`。

### 1.3 两个阶段

和 `--netdev` 一样，`--drive` 的生命周期也分成解析和启动两个阶段：

```text
解析阶段（创建 VM 之前）
  blockdev_parse   检查 id、file、format、readonly，只分配对象，不打开文件
  blockdev_link    把每个 --device ahci,drive=X 的引用解析成对象，
                   要求一一对应：引用不存在、两个控制器共用、没有控制器引用都报错
启动阶段（pci_bus_init 之后、设备 attach 之前）
  blockdev_open    打开镜像、加锁、取容量
  设备 attach      AHCI 按容量生成 IDENTIFY 数据
```

参数错误要在创建 VM 之前报出来，例如属性名拼错时报 `unknown property 'flie' (valid: id, file, format, readonly)`。`blockdev_open` 必须排在 attach 之前，因为前端要知道容量才能生成 IDENTIFY 数据。镜像大小不是 512 的整数倍时，attach 会打一条警告，多出来的那几个字节 guest 看不到。

## 二、一条读命令走完全程

### 2.1 命令 FIS 里的地址和长度

读写命令要说清楚三件事：从哪个扇区开始（LBA），读写几个扇区（Count），方向是什么（由命令码决定）。前两项放在 Register H2D FIS 的固定字节里（SATA 3.0 第 10.3.4 节）：

```text
字节   0     1     2     3      4      5      6      7       8       9       10      11     12     13
      27h   C=1   命令  Feature LBA7:0 15:8  23:16  Device  LBA31:24 39:32  47:40  Feat15:8 Cnt7:0 Cnt15:8
```

28 位命令（READ DMA C8h、WRITE DMA CAh）和 48 位命令（READ DMA EXT 25h、WRITE DMA EXT 35h）用同一个 FIS，区别在于哪些字节有效：

| | LBA 的高位 | Count | Count = 0 表示 | 最大地址 |
|---|---|---|---|---|
| 28 位 | LBA[27:24] 在 Device 字节的低 4 位，字节 8–10 不用 | 只用字节 12 | 256 个扇区 | 2^28 个扇区（128 GiB） |
| 48 位 | LBA[47:24] 在字节 8–10 | 字节 12–13 | 65536 个扇区 | 2^48 个扇区 |

Device 字节的 bit 6 必须为 1，表示 LBA 寻址。为 0 是 ATA-8 之前的 CHS 寻址（柱面/磁头/扇区），本实现不支持，按 ABRT 中止，并只记一次警告。

一块 64 MiB 的盘两种命令都能用，Linux 怎么选？`ata_build_rw_tf()` 的规则是：不要求 FUA、不带 CDL，并且 `lba_28_ok(block, n_block)` 成立（`block + n_block < 2^28 - 1`，且 `n_block <= 256`），就用 28 位命令，否则才用 48 位命令。所以同一块盘上两种命令都会出现，区别只在一次读写多少扇区。下面是插桩版本在 `cmd_rw` 里记下的统计，guest 以 `libata.force=noncq` 启动，盘是 64 MiB 的 ext2 镜像：

| guest 里的操作 | 命令 | 每条命令的扇区数 | 命令条数 |
|---|---|---|---|
| `dd bs=4k iflag=direct`，64 次 | READ DMA (C8h) | 8 | 64 |
| `dd bs=1M iflag=direct`，16 次 | READ DMA EXT (25h) | 1344 和 704，每次读各一条 | 32 |
| 挂载后 `cat` 一个 16 MiB 文件（页缓存预读） | READ DMA (C8h) | 主要是 256、232、24、2 | 260 |
| 写 8 MiB 文件后 `sync` | WRITE DMA EXT (35h) | 384 到 8192，最大的一条是 8192 | 6 |
| 同上，元数据和零散的数据块 | WRITE DMA (CAh) | 2 到 96，4 条是 2 | 9 |

几个数字都有出处。256 是 28 位命令的上限（`ATA_MAX_SECTORS`），所以预读按 128 KiB 一条拆开，正好落在 C8h 上。8192 个扇区（4 MiB）是块层默认的单次上限 `BLK_DEF_MAX_SECTORS_CAP`（`block/blk.h`），也就是 guest 里 `/sys/block/sda/queue/max_sectors_kb` 读到的 4096；超过 256 个扇区，就只能用 48 位命令。2 个扇区是 1 KiB，这个 ext2 文件系统的块大小就是 1 KiB，超级块、块位图这类元数据一次只写一块。

Linux 打印出来的命令也能和 FIS 对上。盘被设成只读时，Linux 打印了一条失败的写命令：

```text
ata1.00: failed command: WRITE DMA
ata1.00: cmd ca/00:02:02:00:00/00:00:00:00:00/e0 tag 21 dma 1024 out
```

斜杠分出的三段依次是：命令/Feature:Count:LBA 低三字节；48 位扩展部分的 Feature:Count:LBA 高三字节；Device。这条命令是 CAh（28 位写），Count 2，LBA 2，Device E0h（bit 6 为 1 表示 LBA 寻址，bit 7 和 bit 5 是历史上规定恒为 1 的位），一共 1024 字节。这一笔写的正是 ext2 的超级块：块大小 1 KiB 时，超级块在偏移 1024 处，也就是 LBA 2。

### 2.2 PRDT：guest 的 scatter-gather 表

命令 FIS 只给出磁盘上的位置。数据在 guest 内存里放在哪里，由命令表尾部的 PRDT（Physical Region Descriptor Table）描述。命令头 DW0 的 PRDTL 字段给出 PRDT 有几项，每项 16 字节（AHCI 第 4.2.3.3 节）：

```text
DW0  DBA    数据缓冲区的物理地址低 32 位，bit 0 保留为 0（字对齐）
DW1  DBAU   物理地址高 32 位
DW2  保留
DW3  bit 31   I：这一项传完后置 PxIS.DPS
     bit 21:0 DBC：字节数减 1，bit 0 必须为 1（字节数为偶数），一项最多 4 MiB
```

Linux 填 PRDT 的代码只有几行（`libahci.c` 的 `ahci_fill_sg`）：

```c
for_each_sg(qc->sg, sg, qc->n_elem, si) {
        dma_addr_t addr = sg_dma_address(sg);
        u32 sg_len = sg_dma_len(sg);

        ahci_sg[si].addr = cpu_to_le32(addr & 0xffffffff);
        ahci_sg[si].addr_hi = cpu_to_le32((addr >> 16) >> 16);
        ahci_sg[si].flags_size = cpu_to_le32(sg_len - 1);
}
```

它从不设置 I 位。每项多长、一共几项，由 SCSI 主机的两个上限决定：`AHCI_MAX_SG` 是 168，所以一条命令最多 168 项，命令表的大小正好是 0x80 + 168 × 16 字节（2816 字节）；`max_segment_size` 没有在 `AHCI_SHT` 里设置，取默认的 `BLK_MAX_SEGMENT_SIZE`，也就是 64 KiB。guest 里 `/sys/block/sda/queue/` 下的 `max_segments` 读到 168，`max_segment_size` 读到 65536。

168 这个上限在上面的表里就能看到。`dd bs=1M iflag=direct` 每次读 1 MiB，却变成了 1344 和 704 扇区两条命令：1344 扇区正好是 168 个 4 KiB 页。dd 的缓冲区是用户态的匿名内存，每一页在 bio 里是一个 bvec；块层决定切分点时（`block/blk-merge.c` 的 `bio_split_io_at`）每个 bvec 算一段，不看它和前一个是否物理相邻，数到 `max_segments` 的 168 就切开，剩下的 88 页成为第二条命令。建 scatterlist 时（`block/blk-mq-dma.c` 的 `__blk_rq_map_sg`）物理相邻的页再合并成一项，PRDT 照 scatterlist 一项一项填，所以第一条命令的 PRDT 常常不到 168 项。同一次实验里 16 条 1344 扇区命令的组成是：

```text
4096 ×161, 8192 ×2, 12288 ×1          （164 项）
```

另外 16 条 704 扇区的命令都是 88 个 4 KiB 项。哪几页恰好相邻随每次启动变化，项数在 154 到 168 之间浮动，命令的切分点不变。缓冲区物理上连续时，一项最长也只到 64 KiB，再长的连续区间会按 `max_segment_size` 切成 64 KiB 一段。

### 2.3 一条读命令的时间线

把命令的生命周期和数据搬运拼在一起，一条非 NCQ 读命令在 mini-vmm 里是这样走的：

```text
vCPU 线程                                           guest 内存 / host 文件
---------                                           ----------------------
guest 写 PxCI（MMIO）
  └─ KVM_EXIT_MMIO -> io_lock -> ahci_reg_write
      port_run：扫一遍 PxCI 的快照
        exec_slot：读命令头、读 CFIS              <- 命令列表、命令表（pci_dma_read）
          cmd_rw：解码 LBA/Count，查越界
            prdt_map：逐项读 PRDT、逐项映射        <- PRDT（pci_dma_read）
            disk_io -> blk_preadv -> preadv(2)     镜像文件 -> guest 缓冲区（直接写进去）
            set_prdbc：命令头 DW1 = 传输字节数      -> 命令头（pci_dma_write）
            complete_cmd：D2H FIS 写进 RFIS 区      -> FIS 接收区
                          PxTFD、PxIS.DHRS、清 PxCI 的位
                          update_irq -> INTx
  └─ 释放 io_lock，回到 KVM_RUN
guest 收到中断：读 IS、PxIS，读 PxCI 发现位已清，命令完成
```

整条命令都在 guest 写 PxCI 的那一次 MMIO exit 里执行完。对发出写操作的 vCPU 来说，它从 `KVM_RUN` 返回时，数据已经在内存里，PxCI 的位也已经清了。“同步执行”指的就是这张图：磁盘读写的时间全部算在这一次 exit 里。

## 三、PRDT 的逐项检查

### 3.1 为什么每一项都要查

guest 给 VMM 的地址都是信任边界。PRDT 是这类地址里最典型的一种：项数、每项的地址和长度全由 guest 填写，而 VMM 要按这些值往自己进程的内存里写数据。只要漏查一项，guest 就能让 VMM 往任意位置写入磁盘内容，那其实就是一次 host 进程内的任意写。

只检查第一项、或者只检查整张表的起点，都不够。下面几种 PRDT 都是 guest 能填出来的：

| PRDT | 只查起点会怎样 |
|---|---|
| 第 0 项正常，第 1 项指向 0xFFFFF000（不在任何 memslot 里） | 第 0 项通过，第 1 项的地址根本没有 host 映射 |
| 某一项从 RAM 最后 256 字节开始，长 512 字节 | 起点在 RAM 里，后半段越过 RAM 末尾，落到 host 映射之外 |
| 某一项的 DBA 是 0xFFFFFFFF_FFFFFF00，DBC 是 4 KiB | 地址加长度回绕成一个很小的数，看上去落在 RAM 里 |
| PRDT 本身放在 RAM 末尾，表头读得到，后面几项读不到 | 读 PRDT 本身就会越界 |

所以 `prdt_map()` 的规则是：PRDT 先分批读进来，每一项再单独换算地址和长度，然后调用 `pci_dma_map()` 检查。`pci_dma_map()` 先看 Bus Master 位，再调用 `gpa_to_hva()` 检查整段范围：长度为 0、地址回绕、不在任何 memslot 里、跨出所在 slot，这四种情况都会被拒绝。在单元测试里，“只检查起始地址”这个错误版本会被 ASan 当场抓住，因为它往测试用的假 RAM 之外写了数据。

### 3.2 `prdt_map()`

```c
for (i = 0; i < prdtl && left; i += nb) {
    nb = prdtl - i < BATCH ? prdtl - i : BATCH;
    if (pci_dma_read(&s->pci, ctba + AHCI_CT_PRDT + (uint64_t)i * AHCI_PRD_SIZE,
                     prd, (size_t)nb * AHCI_PRD_SIZE) != VMM_OK) {
        vmm_warn("... PRDT entries %u..%u at gpa=0x%llx unreadable", ...);
        goto fail;                                   /* -> PRDT_HOST_BUS */
    }
    for (k = 0; k < nb && left; k++) {
        dba = addr64(prd[k][0] & ~1u, prd[k][1]);
        bytes = (uint64_t)((prd[k][3] & AHCI_PRD_DBC_MASK) | 1u) + 1;
        if (bytes > left)
            bytes = left;
        if (pci_dma_map(&s->pci, dba, bytes, &hva) != VMM_OK) {
            vmm_warn("... PRD %u dba=0x%llx dbc=0x%x (%llu bytes used) is not guest RAM", ...);
            goto fail;                               /* -> PRDT_HOST_BUS */
        }
        if (prd[k][3] & (1u << 31))
            *dps = true;
        iov[n].iov_base = hva;
        iov[n].iov_len = bytes;
        n++;
        left -= bytes;
    }
}
if (left)
    return PRDT_OVERFLOW;                            /* PRDT 不够装下这条命令的数据 */
```

几个细节：

- **一次读 32 项。** PRDTL 最大是 65535，不能一次全部读进栈上的数组；每项单独调用一次 `pci_dma_read` 又太慢，所以 32 项一批。
- **只映射用得到的部分。** `left` 是这条命令还剩多少字节没有着落。最后一项多出来的长度会被截掉，`bytes > left` 时只映射 `left` 字节；之后的 PRD 项既不读，也不检查。PRDT 比命令的传输长度长时（AHCI 第 6.1.6 节称为 underflow），传输按命令的扇区数在设备一侧结束，后面的项根本不会被用到。
- **先查完再动数据。** 所有项都映射成功之后，才进入 `disk_io`。任何一项失败，整条命令一个字节都不会读写，单元测试 `case_prdt` 检查的就是这一点：第 1 项坏了，第 0 项指向的那段数据也不能写进镜像。
- **出错日志写清楚是哪一项。** 日志里有端口号、slot、PRD 序号、DBA、DBC 和实际要用的字节数，看日志就能知道是哪一项出了问题，不必再加打印去猜。

### 3.3 两类失败：HBFS 和 OFS

PRDT 出错不是设备报的错，而是 HBA 在搬运数据时自己发现的。AHCI 把这类错误分成两种：

| 情况 | 本实现的处理 | AHCI 的规定 | Linux 的反应 |
|---|---|---|---|
| PRD 指向的地址不可访问，或 PRDT 本身读不到 | PxIS.HBFS，PxSERR.ERR.E，端口停下 | 第 6.1.1 节：指向不存在的物理内存属于 master/target abort，置 HBFS | `PORT_IRQ_HBUS_ERR` 在 `PORT_IRQ_FREEZE` 里，`ahci_error_intr` 记成 `AC_ERR_HOST_BUS` 并要求复位端口 |
| PRDT 的总长度装不下这条命令要传的数据 | PxIS.OFS，端口停下 | 第 6.1.5 节：溢出，要走致命错误的恢复流程 | `DEF_PORT_IRQ` 不含 `PORT_IRQ_OVERFLOW`，这次不产生中断，Linux 要等到命令超时才进 EH |

两种情况下，命令都留在 PxCI 里，端口都要等驱动把 ST 清掉、重新启动后才能恢复。Linux 自己生成的 PRDT 总是恰好覆盖传输长度，也不会指向 RAM 以外，所以正常运行时这两条路径都走不到，验证它们靠单元测试。

### 3.4 规定值，以及 Linux 不看的字段

PRD 里有两个“规定值”位：DBA 的 bit 0 必须为 0（字对齐），DBC 的 bit 0 必须为 1（字节数是偶数）。规范没有说填错了要报错，本实现的处理是强制改成规定值：地址的 bit 0 清掉，长度的 bit 0 置 1。单元测试里，一项 DBA 为奇数、DBC 为 510（即 511 字节）的 PRD，数据会落在 DBA & ~1 处，长度按 512 字节算。Linux 填的 `sg_len - 1` 本来就是奇数，地址也按扇区大小对齐（`ata_scsi_dev_config` 里的 `blk_queue_update_dma_alignment(q, sdev->sector_size - 1)`），所以这两条规则在 Linux 上从不生效，加上它们只是为了让 guest 填错时的结果是确定的。

另有两个字段，Linux 根本不读：

- **PRDBC**（命令头 DW1）：HBA 在清 PxCI 之前写入实际传输的字节数（AHCI 第 5.4.1 节），本实现在 `set_prdbc` 里写。`libahci.c` 只在准备命令时把它清零（`ahci_fill_cmd_slot`），之后不再读它。
- **I 位与 PxIS.DPS**：`DEF_PORT_IRQ` 打开了 `PORT_IRQ_SG_DONE`（就是 DPS），但 `ahci_fill_sg` 从不设置 I 位，所以 DPS 永远不会被置位。

这两个字段照样按规范实现，并且有单元测试覆盖，因为别的 guest（比如以后自己写的驱动，或者 SeaBIOS 里的 AHCI 代码）可能会用到它们。

### 3.5 映射，而不是拷贝

e1000 发送时，要把各个描述符指向的数据先拷进 VMM 的一个缓冲区，拼成一整帧再交给 TAP：TAP 一次 `write` 就要送出一个完整的帧，而 TSO 还需要在拷贝的过程中改写包头。磁盘没有这两个限制，所以 `prdt_map` 直接把每个 PRD 换算成 host 虚拟地址，组成一个 iovec 交给 `preadv`/`pwritev`。读命令执行时，host 内核把镜像文件的内容直接写进 guest 的缓冲区，中间没有 VMM 自己的拷贝。

iovec 的项数有上限：`preadv` 一次最多接受 `IOV_MAX`（1024）段，而 PRDT 最多有 65535 项。所以 `disk_io` 每次最多交给后端 `BLK_MAX_IOV`（1024）段，下一批从这一批结束的字节偏移接着读写。单元测试用一张 1100 项的 PRDT 分别做一次读和一次写，检查数据的顺序是否正确；“不分批”的错误版本会被后端的段数检查拒绝。

后端 `xfer()` 还要处理另一种“不完整”：`preadv`/`pwritev` 可能只传输了一部分（被信号打断，或者碰到文件系统的单次上限），剩下的部分要接着传，而传输时 iovec 也要在原地往前推进。读到文件末尾（返回 0）说明镜像在运行中被别人截短了，这时报 EIO。要在 guest 里看到读错误，可以用“运行中截短镜像”来制造一个。

## 四、出错时报什么

### 4.1 三种错误位

`cmd_rw` 在数据通路的不同位置检查错误，报的错误位来自 ATA8-ACS 的表 113（读）和表 131（写）：

| 位置 | 情况 | Status / Error |
|---|---|---|
| 解码之后 | LBA 或 LBA + Count 超出容量 | DRDY+ERR / IDNF（ID Not Found） |
| 解码之后 | CHS 寻址（Device bit 6 为 0） | DRDY+ERR / ABRT |
| 解码之后 | 只读盘上的写命令 | DRDY+ERR / ABRT |
| PRDT | 每一项的地址和长度，以及总长度 | HBFS 或 OFS，不是设备错误 |
| 后端 | 读失败 | DRDY+ERR / UNC（Uncorrectable） |
| 后端 | 写失败或刷盘失败 | DRDY+ERR / ABRT |

越界检查写成 `lba >= sectors || count > sectors - lba`，而不是 `lba + count > sectors`：后一种写法里，guest 可以填一个接近 2^48 的 LBA，让加法的结果绕回一个小数。单元测试里有一个错误版本，越界检查不算 LBA（`count > sectors`），它会被“越界报 IDNF”这条检查抓住。后端 `check_range()` 对字节偏移再查一遍，防的是前端换算出错。

ATA 规定出错时还要报告第一个出错扇区的 LBA，本实现没有报：后端一次读写整段数据，不知道失败发生在哪一个扇区。D2H FIS 的 LBA 字段因此是 0。

### 4.2 一个实验：把只读盘挂成可写

ATA 盘没有“写保护”位，IDENTIFY 里没有地方告诉驱动“这块盘不能写”。所以 `--drive ...,readonly=on` 的盘在 guest 眼里和普通盘一模一样，只有真正写下去的时候才会失败。在 guest 里把这样一块盘挂成可写：

```sh
mount -t ext2 /dev/sda /mnt
```

ext2 挂载时要更新超级块里的挂载时间，第一笔写就失败了。VMM 一侧只有一行警告：

```text
[WARN] ahci: port 0: write to read-only drive d0 aborted
```

guest 一侧，libata 先连续四次重试 NCQ 写，然后关掉 NCQ，改用普通的 WRITE DMA 重试：

```text
ata1.00: failed command: WRITE FPDMA QUEUED
ata1.00: cmd 61/02:48:02:00:00/00:00:00:00:00/40 tag 9 ncq dma 1024 out
         res 41/04:48:02:00:00/00:00:00:00:00/40 Emask 0x401 (device error) <F>
ata1.00: status: { DRDY ERR }
ata1.00: error: { ABRT }
...（同样的失败又出现三次）
ata1.00: NCQ disabled due to excessive errors
ata1.00: failed command: WRITE DMA
ata1.00: cmd ca/00:02:02:00:00/00:00:00:00:00/e0 tag 21 dma 1024 out
         res 41/04:00:00:00:00/00:00:00:00:00/00 Emask 0x1 (device error)
...
I/O error, dev sda, sector 2 op 0x1:(WRITE) flags 0x800 phys_seg 1 prio class 2
EXT4-fs (sda): I/O error while writing superblock
mount: mounting /dev/sda on /mnt failed: I/O error
```

`res 41/04` 就是 Status 41h（DRDY+ERR）和 Error 04h（ABRT），和上表一致。改用 WRITE DMA 之后，失败的写正是写超级块的那条命令：LBA 2、Count 2。VMM 退出时的统计是 `write 0 ops 0 bytes, 0 flushes, 0 errors`：所有写命令都在设备模型里被拒绝了，没有一笔到达后端，后端的错误计数也就是 0。

“NCQ disabled due to excessive errors” 是 libata 的错误处理策略：NCQ 命令短时间内反复出错，它会认为这块盘的 NCQ 不可靠，改用非 NCQ 命令。这里只要看到，同一个写保护错误经过两种命令报上来，结果是一样的。

## 五、写缓存与 FLUSH

### 5.1 盘的写缓存就是 host 的页缓存

真实的盘有一块易失的写缓存：写命令的数据进了缓存，命令就算完成；断电时缓存里的数据会丢，所以文件系统在需要持久化的时刻（日志提交、`fsync`、卸载）会发 FLUSH CACHE，让盘把缓存写到介质上。

mini-vmm 的后端用普通的 `pwritev` 写镜像文件，数据先进 host 内核的页缓存，`fdatasync` 才把它写到 host 的磁盘上。两者的对应关系很直接：

| 真实的盘 | mini-vmm |
|---|---|
| 写命令完成：数据在盘的写缓存里 | `pwritev` 返回：数据在 host 页缓存里 |
| FLUSH CACHE：缓存落到介质 | `fdatasync(fd)` |
| 关掉写缓存：每个写命令都要等数据落到介质 | 每次 `pwritev` 之后接一次 `fdatasync` |
| 断电丢失缓存里的数据 | host 崩溃丢失页缓存里的数据；VMM 进程自己崩溃不丢，数据已经在内核里 |

所以 IDENTIFY 报告“写缓存开启”（字 85 bit 5）是如实的。如果报告“没有写缓存”，Linux 就不会发 FLUSH，而 VMM 又不会每笔都 `fdatasync`，那么 host 一旦崩溃，guest 以为已经持久化的数据就会丢失。

刷盘用的是 `fdatasync` 而不是 `fsync`：只需要数据，以及找回数据所需的元数据落盘，镜像文件的 mtime 这类属性不需要。

### 5.2 Linux 什么时候发 FLUSH

同一次 noncq 运行里，依次做了这几件事，VMM 记下的 flush 事件如下：

| guest 里的操作 | 盘收到的命令 | 后端 `fdatasync` 次数 |
|---|---|---|
| 挂载 ext2（写超级块） | 1 条 WRITE DMA，1 条 FLUSH CACHE (E7h) | 1 |
| 写 8 MiB 文件，`sync` | 20 条写，1 条 FLUSH CACHE (E7h) | 1 |
| `echo 'write through' > /sys/class/scsi_disk/0:0:0:0/cache_type` | SET FEATURES 82h（关写缓存），随后 SET FEATURES 03h | 1（关闭之前先刷一次） |
| 再写 256 KiB，`sync` | 9 条 WRITE DMA，没有 FLUSH | 9（每条写之后一次） |
| `umount` | 1 条 WRITE DMA | 1 |
| 关机 | 没有 SYNCHRONIZE CACHE | 0 |

合计 13 次，和 VMM 退出时那行统计里的 `13 flushes` 对得上。还有几处值得说明：

- **FLUSH 用的是 E7h，不是 EAh。** libata 只在盘的容量达到 2^28 个扇区时才用 FLUSH CACHE EXT，64 MiB 的盘用 28 位的 FLUSH CACHE。两条命令在本实现里走同一个分支。
- **写 cache_type 会变成 ATA 命令。** sd 驱动对 SCSI 盘发 MODE SELECT，改的是 caching 页的 WCE 位。libata 在 `ata_mselect_caching()` 里把它翻译成 SET FEATURES 82h，之后 revalidate 设备时又发了一次 SET FEATURES 03h。dmesg 随即报告 `Write cache: disabled`。
- **关掉写缓存之前要先刷。** ATA8-ACS 第 7.48.4 节规定，关闭写缓存之前，缓存里的数据要先写到介质上，所以 `cmd_set_features` 处理 82h 时，先调用一次 `blk_flush`。
- **write through 之后 Linux 不再发 FLUSH。** 块层知道这块盘没有易失缓存，就把 flush 请求直接丢掉了；关机时 sd 只在 `sdkp->WCE` 为真时才发 SYNCHRONIZE CACHE。这时数据的持久性完全靠设备在每条写之后自己刷盘，`cmd_rw` 里那两行正是为此写的：

```c
/* 写缓存关着时，写命令要等数据落到持久介质才算完成 */
if (rc == VMM_OK && write && !s->wcache)
    rc = blk_flush(s->blk);
```

单元测试里，“关写缓存后写不落盘”的错误版本会让 `case_features` 失败：测试检查的是关掉写缓存之后每条写对应的后端 flush 次数。

### 5.3 代价

镜像放在 ext4 上（WSL2 的虚拟磁盘），guest 里用 `dd bs=4k count=1000 oflag=direct` 写 1000 个 4 KiB 块：

| 写缓存 | 耗时 | 每次写 |
|---|---|---|
| 开（默认） | 0.126 s | 126 µs |
| 关（write through） | 5.39 s | 5.4 ms |

慢了大约 43 倍，多出来的时间全花在每次写之后那一次 `fdatasync` 上。如果镜像放在 tmpfs 上，两种设置几乎一样快（0.119 s 和 0.134 s），因为 tmpfs 的 `fdatasync` 什么也不做。所以在 tmpfs 上测出来的 flush 开销是没有意义的。

## 六、同步执行的代价

同步执行有一个直接的后果：读写镜像的系统调用，跑在 guest 写 PxCI 的那个 vCPU 线程上，并且持着 io_lock。在这段时间里：

- 发出命令的 vCPU 不能执行 guest 代码；
- 其他 vCPU 只要访问任何一个设备（串口、e1000、另一个 AHCI 控制器），都要在 io_lock 上等待；
- I/O 线程上的回调（串口输入、e1000 收包）也要等待，因为它们同样先拿 io_lock。

按命令计算的开销（`libata.force=noncq`，镜像在 host 页缓存里）：

| 负载 | 结果 | 每条命令 |
|---|---|---|
| `dd bs=4k iflag=direct`，4096 次 | 0.47 s，33.9 MB/s | 约 115 µs，约 6 次 MMIO exit |
| `dd bs=1M iflag=direct`，64 次 | 15.4 ms，4.0 GB/s | 约 240 µs |

6 次 MMIO exit 是这几次：写 PxCI，中断处理时读 IS、读 PxIS、写 PxIS、读 PxCI、写 IS。4 KiB 的命令里，数据本身的拷贝几乎不花时间，115 µs 基本都是 exit 和中断往返的开销；1 MiB 的命令里，这部分开销被摊薄了。小块 I/O 慢、大块 I/O 快，原因就是每条命令都要付这笔固定开销。

这条慢路径是故意保留的。`AGENTS.md` 的“先慢路径，后快路径”要求先有同步实现，io-uring 里程碑再把读写交给 io_uring 异步完成。到那时，这里的数字就是对照组。

## 七、验证

### 7.1 单元测试

`tests/unit/ahci_test.c` 链接真实的 `src/devices/pci/ahci.c` 和 `src/block/blockdev.c`。guest 内存是一块 1 MiB 的假 RAM，盘是测试临时创建的稀疏镜像，镜像内容另外用 `pread` 核对，不经过被测代码。和本篇相关的用例：

| 用例 | 检查什么 |
|---|---|
| `case_rw` | LBA48 与 LBA28 的字节位置，包括 LBA[27:24] 来自 Device 字节的低 4 位（测试用 9 GiB 的盘，让这 4 位真正有值）；Count 为 0 时分别是 256 和 65536 个扇区；1100 项的 PRDT 分批读写，数据按顺序拼接；PRDBC |
| `case_rw_errors` | 越界报 IDNF，并且镜像最后一个扇区没被写；最后一个扇区本身可以写；LBA 的 bit 32 来自字节 9；CHS 寻址中止；只读盘上写中止、读照常 |
| `case_prdt` | 第 1 项指向 0xFFFFF000 或跨出 RAM 末尾，都报 HBFS，并且第 0 项的数据也没写进镜像；PRDT 本身读不到报 HBFS；PRDT 太短报 OFS，不报 TFES，端口停下；DBA、DBC 的规定值；I 位置 DPS |
| `case_features` | FLUSH CACHE 和 FLUSH CACHE EXT 到达后端；关写缓存前先刷，之后每条写都刷；重新打开写缓存后不再逐笔刷 |

每条检查是不是真的有用，用一组错误版本来证明：只检查 PRD 的起始地址（ASan 报越界写，测试中止）、不按 `BLK_MAX_IOV` 分批、忽略 LBA28 的高 4 位、28 位 Count 0 不当 256、48 位 Count 0 不当 65536、读写不写 PRDBC、关写缓存后写不落盘、DBC bit 0 不置 1、DBA bit 0 不清、不置 DPS、溢出当成主机总线错误、越界检查不计 LBA。每一个都至少让一条检查失败。

### 7.2 端到端

`tests/e2e/emu-blk.py` 里有三组用例和本篇有关，它们的判据都是 sha256，并且数据的生产者和校验者分别在 VMM 的两侧：

- **读写（NCQ 打开，默认）。** 两个控制器各接一块盘。d0 是 host 用 `mke2fs -d` 做的 ext2 镜像，里面有一个 4 MiB 的随机文件：guest 用 `dd iflag=direct` 读整块盘，又只读挂载后读这个文件，两个 sha256 都和 host 算的一致，运行之后镜像不变。d1 是空盘：guest 在上面 `mkfs.ext2`，写一个 8 MiB 的随机文件后卸载；host 用 `debugfs` 取出这个文件，sha256 和 guest 报告的一致，`e2fsck -fn` 没有发现错误。后端统计显示 d1 有写、有 flush，两块盘都是 0 错误。
- **读写（`libata.force=noncq`）。** 盘是 64 MiB 的随机数据：guest 直读的第 1 MiB 和 host 一致；guest 用 `oflag=direct conv=fsync` 在偏移 8 MiB 处写入 2 MiB，host 从镜像里读出的这一段和 guest 写的一致；MMIO trace 里没有一次 PxSACT 写，证明这组用例走的确实是本篇的非 NCQ 命令。
- **从盘启动。** 用 initramfs 的内容加一个标记文件做成 ext2 镜像，以 `root=/dev/sda rdinit=/nonexistent` 启动：内核找不到 initramfs 里的 init，转去挂载 root=，日志里有 `VFS: Mounted root (ext2 filesystem) on device 8:0.`，shell 读到了只在这块盘上才有的标记文件。

中间任何一处 LBA、PRD、方向或分批出了错，两边的 sha256 都对不上。只实现了 HBA 外观、所有 ATA 命令都中止的那个版本（第 2 步的提交）上，这几组用例里凡是要读写数据或从盘启动的检查全部失败，只有“运行后镜像不变”这一条照样通过，因为盘根本没被访问。

## 八、限制

- **同步 I/O。** 磁盘读写在 vCPU 线程上执行，并且持着 io_lock，期间其他设备都要等待。这留给 io-uring 里程碑解决。
- **没有绕开 host 页缓存。** 镜像没有用 `O_DIRECT` 打开，guest 的页缓存和 host 的页缓存会各存一份同样的数据；写缓存的语义正是建立在 host 页缓存之上的。改成 `O_DIRECT` 要求缓冲区和偏移都按 host 的块大小对齐，而 guest 的 PRD 只保证 2 字节对齐。
- **只有 raw 格式。** 没有 qcow2 这类格式，所以也没有快照、写时复制和稀疏分配表；镜像文件本身可以是稀疏文件，那是 host 文件系统提供的功能。
- **出错时不报告 LBA。
- **只读盘对 guest 不可见。** ATA 没有写保护位，guest 要等写失败才知道（第 4.2 节）。
- **DMA 写入不进 KVM 的脏页日志。** VMM 通过 host 虚拟地址直接写 guest 内存，KVM 的脏页跟踪只记录 guest 自己的写。动态迁移之前，dirty-log 里程碑要把设备 DMA 写过的页也算进去。
- **一个控制器只接一块盘，盘在端口 0。** 多块盘要用多个控制器。

## 附录 A：参考

**规范**

- `ref/serial-ata-ahci-spec-rev1-3-1.pdf`：第 4.2.2 节（命令头、PRDTL、PRDBC）、第 4.2.3.3 节（PRD 的 DBA、DBC、I 位）、第 5.4.1 节（PRDBC 的更新规则）、第 6.1.1 节（系统内存错误与 HBFS）、第 6.1.5 节（溢出）、第 6.1.6 节（underflow）
- `ref/SerialATA_Revision_3_0_Gold.pdf`：第 10.3.4 节（Register H2D FIS）
- `ref/ATA8-ACS_d1699r4a.pdf`：第 7.24、7.25、7.61、7.62 节（READ/WRITE DMA 和它们的 EXT 版本）、第 7.14、7.15 节（FLUSH CACHE 和 FLUSH CACHE EXT）、第 7.48.4 节（关闭写缓存）、表 113 和表 131（读写命令的错误位）

**Linux（guest）**

- `drivers/ata/libahci.c`：`ahci_fill_sg`、`ahci_fill_cmd_slot`、`ahci_error_intr`
- `drivers/ata/ahci.h`：`AHCI_MAX_SG`、`AHCI_SHT`、`DEF_PORT_IRQ`、`PORT_IRQ_FREEZE`
- `drivers/ata/libata-core.c`：`ata_build_rw_tf`、`lba_28_ok`、`lba_48_ok`；`drivers/ata/libata-scsi.c`：`ata_mselect_caching`、`ata_scsi_dev_config`
- `drivers/scsi/hosts.c`：`max_segment_size` 的默认值；`include/linux/blkdev.h`：`BLK_MAX_SEGMENT_SIZE`；`block/blk.h`：`BLK_DEF_MAX_SECTORS_CAP`
- `drivers/scsi/sd.c`：关机时只在 `sdkp->WCE` 为真时发 SYNCHRONIZE CACHE

**mini-vmm**

- `include/block/blockdev.h`、`src/block/blockdev.c`：`blockdev_open`、`check_range`、`xfer`、`blk_preadv`、`blk_pwritev`、`blk_flush`
- `src/devices/pci/ahci.c`：`prdt_map`、`prdt_fail`、`set_prdbc`、`disk_io`、`cmd_rw`、`cmd_set_features`、`exec_ata` 里的 FLUSH 分支
- `src/pci/pci.c`：`pci_dma_map`；`src/mem.c`：`gpa_to_hva`
- `tests/unit/ahci_test.c`：`case_rw`、`case_rw_errors`、`case_prdt`、`case_features`；`tests/unit/blockdev_test.c`
- `tests/e2e/emu-blk.py`

## 附录 B：延伸阅读

- `block/blk-merge.c`：块层怎样把 bio 切成符合 `max_segments`、`max_segment_size`、`max_sectors` 的请求（`bio_split_io_at`），`block/blk-mq-dma.c` 的 `__blk_rq_map_sg` 建 scatterlist 时合并物理相邻的段。1 MiB 的读被切成 1344 和 704 扇区两条命令，就发生在这里。
- `block/blk-flush.c`：一个带 `REQ_PREFLUSH`/`REQ_FUA` 的写请求怎样被拆成 flush、写、flush 几步，以及没有易失缓存的盘为什么直接跳过 flush。
- QEMU 的 `hw/ide/ahci.c` 与 `block/` 子系统：同样的 AHCI 命令，在 QEMU 里经过协程化的块层异步完成。和本篇的实现对照，可以看出“同步执行”到底省掉了什么、付出了什么。
