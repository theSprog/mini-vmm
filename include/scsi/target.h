/* include/scsi/target.h — 一个 SCSI target：若干个按 LUN 编号的 logical unit
 *
 * 每个 logical unit 是一块磁盘（scsi/disk.h）。target 自己回答的只有和“有哪些 logical
 * unit”有关的事：
 *
 *   - REPORT LUNS 列出全部编号，发给哪个 LUN 都一样，包括不存在的。发起端因此只要能找
 *     到 target，就不必逐个试探。
 *   - 发给不存在的 LUN 的 INQUIRY 返回“这里不支持设备”（qualifier 011b），而不是错误；
 *     REQUEST SENSE 正常完成，数据里说 LOGICAL UNIT NOT SUPPORTED；其余命令以同样的
 *     sense 失败。
 *
 * 不需要 LUN 0 存在：发起端扫描时对 LUN 0 发 INQUIRY，得到上面的回答后仍然会发 REPORT
 * LUNS。
 */
#ifndef VMM_SCSI_TARGET_H
#define VMM_SCSI_TARGET_H

#include "scsi/scsi.h"

struct scsi_disk;

/* 编号是 14 位（SAM 的 flat space addressing），个数的上限只是数组的大小 */
#define SCSI_MAX_LUN        16383
#define SCSI_TARGET_UNITS   64
#define SCSI_LUN_INVALID    0xffffffffu     /* 编号的写法不认识，按不存在处理 */

struct scsi_target {
    struct { uint16_t lun; struct scsi_disk *disk; } units[SCSI_TARGET_UNITS]; /* 按 lun 升序 */
    unsigned nr;
};

/* 编号已被占用或者满了时返回 false */
bool scsi_target_add(struct scsi_target *t, unsigned lun, struct scsi_disk *disk);
struct scsi_disk *scsi_target_find(const struct scsi_target *t, unsigned lun);

/* 执行一条命令，总是有结果 */
void scsi_target_execute(struct scsi_target *t, unsigned lun, struct scsi_req *r);

/* 整个 target 复位，或者发起端与它的联系断过：每个 logical unit 都要让发起端知道。
 * ua 是 SCSI_UA_* */
void scsi_target_attention(struct scsi_target *t, uint32_t ua);

#endif /* VMM_SCSI_TARGET_H */
