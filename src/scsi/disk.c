/* src/scsi/disk.c — SCSI 磁盘的命令，见 include/scsi/disk.h */
#include <string.h>

#include "vmm.h"
#include "iov.h"
#include "block/blockdev.h"
#include "scsi/disk.h"

#define VENDOR    "MINI-VMM"            /* 8 字节，不足补空格 */
#define PRODUCT   "VIRTUAL DISK    "    /* 16 字节 */
#define REVISION  "1.0 "                /* 4 字节 */

/* 页代码 */
#define VPD_SUPPORTED   0x00
#define VPD_SERIAL      0x80
#define VPD_IDENT       0x83
#define VPD_BLOCK_CHAR  0xb1
#define MODE_CACHING    0x08
#define MODE_CONTROL    0x0a
#define MODE_ALL        0x3f

/* ------------------------------------------------------------------ */
/* 设备信息                                                            */
/* ------------------------------------------------------------------ */

/* 填好一页的正文，返回它的长度；没有这一页时返回 -1 */
static int vpd_page(const struct scsi_disk *d, uint8_t page, uint8_t *body)
{
    const char *id = d->blk->id;
    const size_t len = strlen(id);

    switch (page) {
    case VPD_SUPPORTED:
        memcpy(body, (uint8_t[]){ VPD_SUPPORTED, VPD_SERIAL, VPD_IDENT, VPD_BLOCK_CHAR }, 4);
        return 4;
    case VPD_SERIAL:
        memcpy(body, id, len);
        return (int)len;
    case VPD_IDENT:
        /* 一个 designator：ASCII、属于这个 logical unit、以厂商名开头（T10 vendor ID） */
        memcpy(body, (uint8_t[]){ 0x02, 0x01, 0, (uint8_t)(8 + len) }, 4);
        memcpy(body + 4, VENDOR, 8);
        memcpy(body + 12, id, len);
        return (int)(12 + len);
    case VPD_BLOCK_CHAR:
        scsi_put_be(body, 2, 1);        /* 没有转速，不是旋转介质 */
        return 0x3c;
    default:
        return -1;
    }
}

static void do_inquiry(struct scsi_disk *d, struct scsi_req *r)
{
    const size_t alloc = scsi_get_be(&r->cdb[3], 2);
    const uint8_t page = r->cdb[2];
    uint8_t buf[4 + 0x3c] = { 0 };
    int len;

    _Static_assert(4 + 12 + BACKEND_ID_MAX <= sizeof(buf), "the longest page fits");
    if (r->cdb[1] & 1) {
        len = vpd_page(d, page, buf + 4);
        if (len < 0) {
            scsi_bad_field(r, 2);
            return;
        }
        buf[1] = page;
        scsi_put_be(&buf[2], 2, (unsigned)len);
        scsi_reply(r, buf, 4 + (size_t)len, alloc);
        return;
    }
    if (page) {
        scsi_bad_field(r, 2);
        return;
    }
    buf[2] = 6;                         /* 符合 SPC-4 */
    buf[3] = 0x10 | 2;                  /* LUN 按 SAM 的格式编号；数据格式 2 */
    buf[4] = 36 - 5;
    buf[7] = 0x02;                      /* 可以同时接受多条命令 */
    memcpy(&buf[8], VENDOR PRODUCT REVISION, 28);
    scsi_reply(r, buf, 36, alloc);
}

static void do_read_capacity_10(struct scsi_disk *d, struct scsi_req *r)
{
    const uint64_t last = d->blocks - 1;
    uint8_t buf[8];

    if (scsi_get_be(&r->cdb[2], 4) || (r->cdb[8] & 1)) {
        scsi_bad_field(r, 2);
        return;
    }
    /* 32 位放不下时返回全 1，发起端改用 READ CAPACITY(16) */
    scsi_put_be(buf, 4, last < UINT32_MAX ? last : UINT32_MAX);
    scsi_put_be(&buf[4], 4, SCSI_BLOCK_SIZE);
    scsi_reply(r, buf, sizeof(buf), sizeof(buf));
}

static void do_service_action_in(struct scsi_disk *d, struct scsi_req *r)
{
    uint8_t buf[32] = { 0 };

    if ((r->cdb[1] & 0x1f) != 0x10) {
        scsi_bad_field(r, 1);
        return;
    }
    scsi_put_be(buf, 8, d->blocks - 1);
    scsi_put_be(&buf[8], 4, SCSI_BLOCK_SIZE);
    scsi_reply(r, buf, sizeof(buf), scsi_get_be(&r->cdb[10], 4));
}

static void do_request_sense(struct scsi_disk *d, struct scsi_req *r)
{
    uint8_t sense[SCSI_SENSE_LEN];

    if (r->cdb[1] & 1) {                /* 要 descriptor format，不支持 */
        scsi_bad_field(r, 1);
        return;
    }
    scsi_build_sense(sense, d->ua ? d->ua : SCSI_NO_SENSE);
    scsi_reply(r, sense, sizeof(sense), r->cdb[4]);
    if (!r->overrun)
        d->ua = 0;
}

/* ------------------------------------------------------------------ */
/* MODE SENSE                                                          */
/* ------------------------------------------------------------------ */

/* 把选中的页写进 p，返回字节数。values 为 false 时参数全 0（问的是哪些位可以改） */
static size_t mode_pages(uint8_t code, bool values, uint8_t *p)
{
    size_t n = 0;

    if (code == MODE_CACHING || code == MODE_ALL) {
        p[n]     = MODE_CACHING;
        p[n + 1] = 0x12;
        p[n + 2] = values ? 0x04 : 0;   /* WCE：写完成不等于落盘 */
        n += 2 + 0x12;
    }
    if (code == MODE_CONTROL || code == MODE_ALL) {
        p[n]     = MODE_CONTROL;        /* 全 0：sense 用 fixed format，命令可以重排 */
        p[n + 1] = 0x0a;
        n += 2 + 0x0a;
    }
    return n;
}

static void do_mode_sense(struct scsi_disk *d, struct scsi_req *r)
{
    const bool ten = r->cdb[0] == SCSI_MODE_SENSE_10;
    const unsigned control = r->cdb[2] >> 6;        /* 当前值、可改的位、默认值、保存的值 */
    const size_t hdr = ten ? 8 : 4;
    uint8_t buf[8 + 20 + 12] = { 0 };
    size_t n;

    /* 没有子页：00h 只要页本身，FFh 连同子页，结果一样 */
    if (r->cdb[3] != 0 && r->cdb[3] != 0xff) {
        scsi_bad_field(r, 3);
        return;
    }
    n = mode_pages(r->cdb[2] & 0x3f, control != 1, buf + hdr);
    if (n == 0) {
        scsi_bad_field(r, 2);
        return;
    }
    if (control == 3) {
        scsi_check(r, SCSI_SAVING_UNSUPPORTED);
        return;
    }
    /* 长度不含长度字段自己。没有 block descriptor，它的长度是 0 */
    scsi_put_be(buf, ten ? 2 : 1, hdr + n - (ten ? 2 : 1));
    buf[ten ? 3 : 2] = (uint8_t)(0x10 | (d->blk->read_only ? 0x80 : 0));    /* DPOFUA、WP */
    scsi_reply(r, buf, hdr + n, ten ? scsi_get_be(&r->cdb[7], 2) : r->cdb[4]);
}

/* ------------------------------------------------------------------ */
/* 读写                                                                */
/* ------------------------------------------------------------------ */

/* (10) 和 (16) 只差 LBA 和长度字段的位置 */
static void get_range(const struct scsi_req *r, uint64_t *lba, uint64_t *nr)
{
    const bool sixteen = r->cdb[0] >> 5 == 4;

    *lba = scsi_get_be(&r->cdb[2], sixteen ? 8 : 4);
    *nr  = sixteen ? scsi_get_be(&r->cdb[10], 4) : scsi_get_be(&r->cdb[7], 2);
}

static bool in_range(const struct scsi_disk *d, struct scsi_req *r, uint64_t lba, uint64_t nr)
{
    if (lba <= d->blocks && nr <= d->blocks - lba)
        return true;
    scsi_check(r, SCSI_LBA_OUT_OF_RANGE);
    return false;
}

static bool flush(struct scsi_disk *d, struct scsi_req *r)
{
    r->slow = true;
    if (blk_flush(d->blk) == VMM_OK)
        return true;
    scsi_check(r, SCSI_WRITE_ERROR);
    return false;
}

static void do_rw(struct scsi_disk *d, struct scsi_req *r, bool write)
{
    const bool fua = r->cdb[1] & 0x08;
    struct iovec iov[BLK_MAX_IOV];
    uint64_t lba, nr;
    size_t len;
    int n;

    get_range(r, &lba, &nr);
    if (r->cdb[1] >> 5) {               /* 要保护信息，介质没有这种格式 */
        scsi_bad_field(r, 1);
        return;
    }
    if (write && d->blk->read_only) {
        scsi_check(r, SCSI_WRITE_PROTECTED);
        return;
    }
    if (!in_range(d, r, lba, nr) || !scsi_need(r, write, nr * SCSI_BLOCK_SIZE))
        return;
    len = (size_t)(nr * SCSI_BLOCK_SIZE);
    /* 带 FUA 的读要求返回的内容已经在介质上 */
    if (fua && !write && !flush(d, r))
        return;
    n = iov_slice(iov, write ? r->out : r->in, write ? r->n_out : r->n_in, 0, len);
    if ((write ? blk_pwritev : blk_preadv)(d->blk, iov, n, lba * SCSI_BLOCK_SIZE) != VMM_OK) {
        scsi_check(r, write ? SCSI_WRITE_ERROR : SCSI_READ_ERROR);
        return;
    }
    if (fua && write && !flush(d, r))
        return;
    r->done = len;
}

/* 后端只能整个落盘，范围只用来检查 */
static void do_sync(struct scsi_disk *d, struct scsi_req *r)
{
    uint64_t lba, nr;

    get_range(r, &lba, &nr);
    if (r->cdb[1] & 0x02)               /* IMMED：先回答再落盘，不支持 */
        scsi_bad_field(r, 1);
    else if (in_range(d, r, lba, nr))
        flush(d, r);
}

/* ------------------------------------------------------------------ */

int scsi_disk_init(struct scsi_disk *d, struct blockdev *blk)
{
    d->blk    = blk;
    d->blocks = blk->size / SCSI_BLOCK_SIZE;
    d->ua     = SCSI_UA_RESET;
    if (d->blocks == 0) {
        vmm_err("scsi: drive %s: %llu bytes is less than one block of %u", blk->id,
                (unsigned long long)blk->size, SCSI_BLOCK_SIZE);
        return VMM_ERR_INVAL;
    }
    if (blk->size % SCSI_BLOCK_SIZE)
        vmm_warn("scsi: drive %s: size %llu is not a multiple of %u, the last %llu bytes are not addressable",
                 blk->id, (unsigned long long)blk->size, SCSI_BLOCK_SIZE,
                 (unsigned long long)(blk->size % SCSI_BLOCK_SIZE));
    return VMM_OK;
}

void scsi_disk_execute(struct scsi_disk *d, struct scsi_req *r)
{
    const uint8_t op = r->cdb[0];

    if (d->ua && op != SCSI_INQUIRY && op != SCSI_REQUEST_SENSE) {
        scsi_check(r, d->ua);
        d->ua = 0;
        return;
    }
    switch (op) {
    case SCSI_TEST_UNIT_READY:                                         break;
    case SCSI_REQUEST_SENSE:        do_request_sense(d, r);            break;
    case SCSI_INQUIRY:              do_inquiry(d, r);                  break;
    case SCSI_MODE_SENSE_6:
    case SCSI_MODE_SENSE_10:        do_mode_sense(d, r);               break;
    case SCSI_READ_CAPACITY_10:     do_read_capacity_10(d, r);         break;
    case SCSI_SERVICE_ACTION_IN_16: do_service_action_in(d, r);        break;
    case SCSI_READ_10:
    case SCSI_READ_16:              do_rw(d, r, false);                break;
    case SCSI_WRITE_10:
    case SCSI_WRITE_16:             do_rw(d, r, true);                 break;
    case SCSI_SYNCHRONIZE_CACHE_10:
    case SCSI_SYNCHRONIZE_CACHE_16: do_sync(d, r);                     break;
    default:                        scsi_check(r, SCSI_BAD_OPCODE);
    }
}
