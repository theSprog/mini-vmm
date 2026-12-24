/* include/scsi/disk.h — SCSI 磁盘（direct-access block device），后端是 struct blockdev
 *
 * 实现的命令：TEST UNIT READY、REQUEST SENSE、INQUIRY、MODE SENSE(6/10)、READ
 * CAPACITY(10/16)、READ/WRITE(10/16)、SYNCHRONIZE CACHE(10/16)。其余的回 INVALID COMMAND
 * OPERATION CODE，发起端据此得知不支持。逻辑块是 512 字节。
 *
 * 写缓存总是开着（Caching mode page 的 WCE 为 1）：WRITE 完成时数据可能还在 host 的页缓
 * 存里，要保证落盘由发起端发 SYNCHRONIZE CACHE，或者给 WRITE 带 FUA 位。没有 MODE
 * SELECT，因为没有可以改的参数，MODE SENSE 对“哪些位可以改”回答全 0。SPC 要求有 MODE
 * SENSE 就要有 MODE SELECT，这一条没有满足。
 *
 * unit attention：设备上电或复位之后，发起端以为还有效的状态已经没了。设备记下这件事，
 * 让发起端的下一条命令以 UNIT ATTENTION 失败并清掉记录，那条命令没有执行，重发即可。
 * INQUIRY 和 REPORT LUNS 照常执行、不清记录；REQUEST SENSE 把它当数据返回并清掉。
 */
#ifndef VMM_SCSI_DISK_H
#define VMM_SCSI_DISK_H

#include "scsi/scsi.h"

struct blockdev;

#define SCSI_BLOCK_SIZE  512u

struct scsi_disk {
    struct blockdev *blk;
    uint64_t         blocks;
    uint32_t         ua;            /* 待报告的 SCSI_UA_*，0 表示没有 */
};

/* blk 已打开。不满一个逻辑块的镜像返回 VMM_ERR_INVAL，已打印原因 */
int  scsi_disk_init(struct scsi_disk *d, struct blockdev *blk);

/* r 的输入检查过，cdb 是完整的。由 scsi_target_execute 调用 */
void scsi_disk_execute(struct scsi_disk *d, struct scsi_req *r);

#endif /* VMM_SCSI_DISK_H */
