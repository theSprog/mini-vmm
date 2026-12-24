/* src/scsi/target.c — SCSI target 与命令的公共部分，见 include/scsi/target.h */
#include <string.h>

#include "iov.h"
#include "scsi/disk.h"
#include "scsi/target.h"

uint64_t scsi_get_be(const uint8_t *p, unsigned bytes)
{
    uint64_t v = 0;

    while (bytes--)
        v = v << 8 | *p++;
    return v;
}

void scsi_put_be(uint8_t *p, unsigned bytes, uint64_t v)
{
    while (bytes--) {
        p[bytes] = (uint8_t)v;
        v >>= 8;
    }
}

/* ------------------------------------------------------------------ */
/* 命令的结果                                                          */
/* ------------------------------------------------------------------ */

void scsi_build_sense(uint8_t sense[SCSI_SENSE_LEN], uint32_t why)
{
    memset(sense, 0, SCSI_SENSE_LEN);
    sense[0]  = 0x70;                       /* 当前命令的错误，fixed format */
    sense[2]  = (uint8_t)(why >> 16);
    sense[7]  = SCSI_SENSE_LEN - 8;         /* 后面还有多少字节 */
    sense[12] = (uint8_t)(why >> 8);
    sense[13] = (uint8_t)why;
}

void scsi_check(struct scsi_req *r, uint32_t why)
{
    r->status = SCSI_CHECK_CONDITION;
    scsi_build_sense(r->sense, why);
}

void scsi_bad_field(struct scsi_req *r, unsigned byte)
{
    scsi_check(r, SCSI_BAD_CDB_FIELD);
    r->sense[15] = 0xc0;                    /* SKSV、C/D：后两个字节指向 CDB */
    scsi_put_be(&r->sense[16], 2, byte);
}

bool scsi_need(struct scsi_req *r, bool out, uint64_t bytes)
{
    r->overrun = bytes > (out ? r->out_len : r->in_len);
    return !r->overrun;
}

void scsi_reply(struct scsi_req *r, const void *data, size_t len, size_t alloc)
{
    if (scsi_need(r, false, alloc))
        r->done = iov_write(r->in, r->n_in, 0, data, len < alloc ? len : alloc);
}

/* ------------------------------------------------------------------ */
/* logical unit 的清单                                                 */
/* ------------------------------------------------------------------ */

bool scsi_target_add(struct scsi_target *t, unsigned lun, struct scsi_disk *disk)
{
    unsigned i = t->nr;

    if (scsi_target_find(t, lun) || t->nr == SCSI_TARGET_UNITS)
        return false;
    for (; i > 0 && t->units[i - 1].lun > lun; i--)
        t->units[i] = t->units[i - 1];
    t->units[i].lun  = (uint16_t)lun;
    t->units[i].disk = disk;
    t->nr++;
    return true;
}

struct scsi_disk *scsi_target_find(const struct scsi_target *t, unsigned lun)
{
    unsigned i;

    for (i = 0; i < t->nr; i++)
        if (t->units[i].lun == lun)
            return t->units[i].disk;
    return NULL;
}

void scsi_target_attention(struct scsi_target *t, uint32_t ua)
{
    unsigned i;

    for (i = 0; i < t->nr; i++)
        t->units[i].disk->ua = ua;
}

/* 8 字节一个编号。小于 256 的用 peripheral device addressing（第一个字节是 0），更大的用
 * flat space addressing（最高两位是 01b），发起端用同样的写法来寻址 */
static void report_luns(struct scsi_target *t, struct scsi_req *r)
{
    uint8_t buf[8 + 8 * SCSI_TARGET_UNITS] = { 0 };
    const uint8_t select = r->cdb[2];
    unsigned i, nr = select == 1 ? 0 : t->nr;       /* 01h 只要 well known logical unit */

    if (select > 2) {
        scsi_bad_field(r, 2);
        return;
    }
    scsi_put_be(buf, 4, 8 * nr);
    for (i = 0; i < nr; i++) {
        const uint16_t lun = t->units[i].lun;

        scsi_put_be(&buf[8 + 8 * i], 2, lun < 256 ? lun : 0x4000u | lun);
    }
    scsi_reply(r, buf, 8 + 8 * nr, scsi_get_be(&r->cdb[6], 4));
}

/* ------------------------------------------------------------------ */
/* 执行                                                                */
/* ------------------------------------------------------------------ */

static void no_such_unit(struct scsi_req *r)
{
    /* qualifier 011b、type 1Fh：这个编号上不可能有设备。其余是 SPC-4、标准长度 */
    static const uint8_t absent[36] = { 0x7f, 0, 6, 2, 36 - 5 };
    uint8_t sense[SCSI_SENSE_LEN];

    switch (r->cdb[0]) {
    case SCSI_INQUIRY:
        if (r->cdb[1] & 1)
            scsi_bad_field(r, 1);
        else
            scsi_reply(r, absent, sizeof(absent), scsi_get_be(&r->cdb[3], 2));
        break;
    case SCSI_REQUEST_SENSE:
        scsi_build_sense(sense, SCSI_LUN_NOT_SUPPORTED);
        scsi_reply(r, sense, sizeof(sense), r->cdb[4]);
        break;
    default:
        scsi_check(r, SCSI_LUN_NOT_SUPPORTED);
    }
}

/* 操作码的高 3 位决定 CDB 的长度。3、6、7 组是变长或厂商自定的，没有实现其中的命令，长
 * 度无所谓 */
static unsigned cdb_length(uint8_t opcode)
{
    static const uint8_t len[8] = { 6, 10, 10, 0, 16, 12, 0, 0 };

    return len[opcode >> 5];
}

void scsi_target_execute(struct scsi_target *t, unsigned lun, struct scsi_req *r)
{
    struct scsi_disk *disk = scsi_target_find(t, lun);

    r->out_len = iov_len(r->out, r->n_out);
    r->in_len  = iov_len(r->in, r->n_in);
    r->status  = SCSI_GOOD;
    r->done    = 0;
    r->overrun = r->slow = false;
    if (r->cdb_len < 1 || r->cdb_len < cdb_length(r->cdb[0]))
        scsi_bad_field(r, r->cdb_len);
    else if (r->cdb[0] == SCSI_REPORT_LUNS)
        report_luns(t, r);
    else if (disk)
        scsi_disk_execute(disk, r);
    else
        no_such_unit(r);
}
