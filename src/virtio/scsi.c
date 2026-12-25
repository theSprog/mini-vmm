/* src/virtio/scsi.c — virtio SCSI 控制器，见 include/virtio/scsi.h */
#include <endian.h>
#include <stdlib.h>
#include <string.h>
#include <linux/virtio_ids.h>

#include "vmm.h"
#include "iov.h"
#include "scsi/disk.h"
#include "virtio/scsi.h"

/* chain 里 cdb 之前、sense 之前的部分 */
#define REQ_HDR   offsetof(struct virtio_scsi_cmd_req, cdb)
#define RESP_HDR  offsetof(struct virtio_scsi_cmd_resp, sense)

_Static_assert(offsetof(struct virtio_scsi, vd) == 0, "vd is cast back to struct virtio_scsi");
_Static_assert(REQ_HDR == 19 && RESP_HDR == 12, "command layout");
_Static_assert(sizeof(struct virtio_scsi_ctrl_tmf_req) == 24, "TMF layout");
_Static_assert(sizeof(struct virtio_scsi_ctrl_an_req) == 16, "AN layout");
_Static_assert(sizeof(struct virtio_scsi_config) == 36, "config layout");

/* ------------------------------------------------------------------ */
/* 地址                                                                */
/* ------------------------------------------------------------------ */

/* 地址是 01、target、两个字节的 LUN、四个 0。target 不存在时返回 NULL；LUN 的写法不认识
 * 时 *lun 是 SCSI_LUN_INVALID */
static struct scsi_target *find_target(const struct virtio_scsi *s, const uint8_t addr[8],
                                       unsigned *lun)
{
    const unsigned v = (unsigned)addr[2] << 8 | addr[3];

    if (v >> 14 == 1)                   /* flat space addressing，14 位 */
        *lun = v & 0x3fff;
    else                                /* peripheral device addressing，bus 0，8 位 */
        *lun = v < 256 ? v : SCSI_LUN_INVALID;
    if (scsi_get_be(&addr[4], 4))       /* 更深的层级 */
        *lun = SCSI_LUN_INVALID;
    return addr[0] == 1 ? s->targets[addr[1]] : NULL;
}

/* ------------------------------------------------------------------ */
/* 请求队列                                                            */
/* ------------------------------------------------------------------ */

/* 从 off 开始的 len 字节填 0 */
static void iov_zero(const struct iovec *iov, int n, size_t off, size_t len)
{
    static const uint8_t zero[256];
    size_t part;

    for (; len > 0; off += part, len -= part) {
        part = len < sizeof(zero) ? len : sizeof(zero);
        if (iov_write(iov, n, off, zero, part) < part)
            return;
    }
}

/* 执行一条命令，返回 response。r 的数据区已经填好 */
static uint8_t run_command(struct virtio_scsi *s, const uint8_t addr[8], struct scsi_req *r)
{
    unsigned lun;
    struct scsi_target *t = find_target(s, addr, &lun);

    if (!t)
        return VIRTIO_SCSI_S_BAD_TARGET;
    /* 同时带两个方向的数据要先协商 VIRTIO_SCSI_F_INOUT，这里不提供 */
    if (r->n_out && r->n_in) {
        virtio_guest_warn(&s->vd, "command 0x%02x has data in both directions", r->cdb[0]);
        return VIRTIO_SCSI_S_FAILURE;
    }
    scsi_target_execute(t, lun, r);
    if (r->overrun) {
        virtio_guest_warn(&s->vd, "command 0x%02x needs more data than its buffers "
                          "(%zu out, %zu in)", r->cdb[0], r->out_len, r->in_len);
        return VIRTIO_SCSI_S_OVERRUN;
    }
    if (r->status != SCSI_GOOD)
        vmm_dbg("%s: target %u lun %u command 0x%02x: sense %x/%02x/%02x", s->vd.name, addr[1],
                lun, r->cdb[0], r->sense[2], r->sense[12], r->sense[13]);
    return VIRTIO_SCSI_S_OK;
}

static int handle_command(void *server, const struct iovec *in, int n_in,
                          const struct iovec *out, int n_out, bool *slow)
{
    struct virtio_scsi *s = server;
    const size_t cdb_size = le32toh(s->cfg.cdb_size), sense_size = le32toh(s->cfg.sense_size);
    const size_t req_len = REQ_HDR + cdb_size, resp_len = RESP_HDR + sense_size;
    struct virtio_scsi_cmd_req req;
    struct virtio_scsi_cmd_resp resp = { 0 };
    struct scsi_req r = { .cdb_len = cdb_size < SCSI_CDB_MAX ? (unsigned)cdb_size : SCSI_CDB_MAX };
    size_t total;

    if (iov_len(in, n_in) < req_len || iov_len(out, n_out) < resp_len)
        return -1;
    iov_read(in, n_in, 0, &req, REQ_HDR);
    iov_read(in, n_in, REQ_HDR, r.cdb, r.cdb_len);
    r.out   = s->data;
    r.n_out = iov_slice(s->data, in, n_in, req_len, SIZE_MAX);
    r.in    = s->data + r.n_out;
    r.n_in  = iov_slice(s->data + r.n_out, out, n_out, resp_len, SIZE_MAX);
    total   = iov_len(r.out, r.n_out) + iov_len(r.in, r.n_in);

    resp.response = run_command(s, req.lun, &r);
    resp.resid    = htole32((uint32_t)(total - r.done));
    iov_zero(out, n_out, RESP_HDR, sense_size);
    if (resp.response == VIRTIO_SCSI_S_OK && r.status == SCSI_CHECK_CONDITION) {
        const size_t len = sense_size < SCSI_SENSE_LEN ? sense_size : SCSI_SENSE_LEN;

        resp.sense_len = htole32((uint32_t)len);
        iov_write(out, n_out, RESP_HDR, r.sense, len);
    }
    if (resp.response == VIRTIO_SCSI_S_OK)
        resp.status = r.status;
    iov_write(out, n_out, 0, &resp, RESP_HDR);
    *slow = r.slow;
    return (int)(resp_len + (r.n_in ? r.done : 0));
}

/* ------------------------------------------------------------------ */
/* 控制队列                                                            */
/* ------------------------------------------------------------------ */

/* 完成此刻已经在请求队列里的命令。一批至少取一条，所以 Queue Size 批足够 */
static void drain_requests(struct virtio_scsi *s)
{
    unsigned qi, i;

    for (qi = VIRTIO_SCSI_REQQ; qi < s->vd.nr_queues; qi++) {
        for (i = 0; i < VIRTIO_SCSI_QUEUE_SIZE && virtio_queue_live(&s->vd, qi); i++)
            if (!virtio_msgq_run(&s->req, &s->vd, qi))
                break;
        if (vq_broken(&s->vd.queues[qi].vq))
            virtio_data_error(&s->vd, "request queue is broken");
    }
    virtio_settle(&s->vd);
}

/* 返回 response。请求队列已经处理过，没有还在执行的命令，所以中止之类的不用再做什么 */
static uint8_t task_management(struct virtio_scsi *s, const struct virtio_scsi_ctrl_tmf_req *q)
{
    const uint32_t subtype = le32toh(q->subtype);
    unsigned lun;
    struct scsi_target *t = find_target(s, q->lun, &lun);
    struct scsi_disk *disk = t ? scsi_target_find(t, lun) : NULL;

    if (!t)
        return VIRTIO_SCSI_S_BAD_TARGET;
    if (!disk && subtype != VIRTIO_SCSI_T_TMF_I_T_NEXUS_RESET)
        return VIRTIO_SCSI_S_INCORRECT_LUN;
    vmm_info("%s: task management function %u for target %u lun %u", s->vd.name, subtype,
             q->lun[1], lun);
    switch (subtype) {
    case VIRTIO_SCSI_T_TMF_LOGICAL_UNIT_RESET:
        disk->ua = SCSI_UA_LUN_RESET;
        return VIRTIO_SCSI_S_OK;
    case VIRTIO_SCSI_T_TMF_I_T_NEXUS_RESET:     /* 不看 LUN，针对整个 target */
        scsi_target_attention(t, SCSI_UA_NEXUS_LOSS);
        return VIRTIO_SCSI_S_OK;
    case VIRTIO_SCSI_T_TMF_ABORT_TASK:
    case VIRTIO_SCSI_T_TMF_ABORT_TASK_SET:
    case VIRTIO_SCSI_T_TMF_CLEAR_TASK_SET:
    /* 查询：完成（OK）的意思是那条命令已经不在了，SUCCEEDED 才是还在 */
    case VIRTIO_SCSI_T_TMF_QUERY_TASK:
    case VIRTIO_SCSI_T_TMF_QUERY_TASK_SET:
        return VIRTIO_SCSI_S_OK;
    default:                                    /* CLEAR ACA：INQUIRY 说了不支持 ACA */
        return VIRTIO_SCSI_S_FUNCTION_REJECTED;
    }
}

/* 每种请求的 response 都是可写部分的最后一个字节，前面的是 0 */
static int handle_control(void *server, const struct iovec *in, int n_in,
                          const struct iovec *out, int n_out, bool *slow)
{
    struct virtio_scsi *s = server;
    const size_t in_len = iov_len(in, n_in), out_len = iov_len(out, n_out);
    struct virtio_scsi_ctrl_tmf_req tmf = { 0 };
    size_t resp_len = sizeof(struct virtio_scsi_ctrl_tmf_resp);
    uint8_t response;
    uint32_t type;

    if (in_len < sizeof(tmf.type) || out_len < resp_len)
        return -1;
    iov_read(in, n_in, 0, &tmf, sizeof(tmf));
    type = le32toh(tmf.type);
    switch (type) {
    case VIRTIO_SCSI_T_TMF:
        if (in_len < sizeof(tmf))
            return -1;
        drain_requests(s);
        *slow = true;
        response = task_management(s, &tmf);
        break;
    case VIRTIO_SCSI_T_AN_QUERY:
    case VIRTIO_SCSI_T_AN_SUBSCRIBE:            /* 磁盘没有这类事件，event_actual 是 0 */
        resp_len = sizeof(struct virtio_scsi_ctrl_an_resp);
        if (in_len < sizeof(struct virtio_scsi_ctrl_an_req) || out_len < resp_len)
            return -1;
        response = VIRTIO_SCSI_S_OK;
        break;
    default:
        virtio_guest_warn(&s->vd, "control request type %u is not supported", type);
        resp_len = out_len;
        response = VIRTIO_SCSI_S_FAILURE;
    }
    iov_zero(out, n_out, 0, resp_len - 1);
    iov_write(out, n_out, resp_len - 1, &response, 1);
    return (int)resp_len;
}

/* ------------------------------------------------------------------ */
/* 设备                                                                */
/* ------------------------------------------------------------------ */

static bool scsi_handle_queue(struct virtio_dev *vd, unsigned qi)
{
    struct virtio_scsi *s = (struct virtio_scsi *)vd;

    if (qi == VIRTIO_SCSI_EVENTQ)
        return false;
    return virtio_msgq_run(qi == VIRTIO_SCSI_CTRLQ ? &s->ctrl : &s->req, vd, qi);
}

/* 可写的只有相邻的 sense_size 和 cdb_size */
static void scsi_config_write(struct virtio_dev *vd, unsigned off, unsigned len, const void *buf)
{
    struct virtio_scsi *s = (struct virtio_scsi *)vd;
    const unsigned lo = offsetof(struct virtio_scsi_config, sense_size);
    const unsigned hi = offsetof(struct virtio_scsi_config, max_channel);

    if (off < lo || off + len > hi) {
        virtio_guest_warn(vd, "write of %u bytes to read-only configuration at %u", len, off);
        return;
    }
    /* 命令按这两个长度切分 chain，执行到一半时不能变 */
    virtio_pause(vd);
    memcpy((uint8_t *)&s->cfg + off, buf, len);
    virtio_resume(vd);
}

/* 控制器复位等于总线复位，每个 logical unit 都受影响 */
static void scsi_reset(struct virtio_dev *vd)
{
    struct virtio_scsi *s = (struct virtio_scsi *)vd;
    unsigned i;

    s->cfg.sense_size = htole32(VIRTIO_SCSI_SENSE_DEFAULT_SIZE);
    s->cfg.cdb_size   = htole32(VIRTIO_SCSI_CDB_DEFAULT_SIZE);
    for (i = 0; i < VIRTIO_SCSI_TARGETS; i++)
        if (s->targets[i])
            scsi_target_attention(s->targets[i], SCSI_UA_RESET);
}

static const struct virtio_dev_ops scsi_ops = {
    .handle_queue = scsi_handle_queue,
    .reset        = scsi_reset,
    .config_write = scsi_config_write,
};

void virtio_scsi_init(struct virtio_scsi *s, const char *name, unsigned nr_queues,
                      unsigned max_target)
{
    struct virtio_dev *vd = &s->vd;
    struct virtio_scsi_config *c = &s->cfg;

    s->ctrl.handle    = handle_control;
    s->ctrl.server    = s;
    s->ctrl.min_shape = "a control request needs all its fields and room for the response";
    s->req.handle     = handle_command;
    s->req.server     = s;
    s->req.min_shape  = "a command needs 19 + cdb_size bytes and room for 12 + sense_size";

    vd->name       = name;
    vd->device_id  = VIRTIO_ID_SCSI;
    vd->ops        = &scsi_ops;
    vd->nr_queues  = VIRTIO_SCSI_REQQ + nr_queues;
    vd->queue_size = VIRTIO_SCSI_QUEUE_SIZE;
    vd->config     = c;
    vd->config_len = sizeof(*c);
    /* 1.4 的 5.6.6.1：请求队列里的命令没有次序约束 */
    vd->unordered_queues = ~0u << VIRTIO_SCSI_REQQ;
    virtio_group_all(vd);

    c->num_queues      = htole32(nr_queues);
    c->seg_max         = htole32(VIRTIO_SCSI_SEG_MAX);
    c->max_sectors     = htole32(0xffff);
    c->cmd_per_lun     = htole32(128);
    c->event_info_size = htole32(sizeof(struct virtio_scsi_event));
    c->max_target      = htole16(max_target);
    c->max_lun         = htole32(SCSI_MAX_LUN);
    scsi_reset(vd);
}

unsigned virtio_scsi_max_target(const struct virtio_scsi *s)
{
    return le16toh(s->cfg.max_target);
}

int virtio_scsi_plug(struct virtio_scsi *s, unsigned target, unsigned lun,
                     struct scsi_disk *disk)
{
    struct scsi_target **t = &s->targets[target];

    if (!*t)
        *t = calloc(1, sizeof(**t));
    if (!*t)
        return VMM_ERR_NOMEM;
    return scsi_target_add(*t, lun, disk) ? VMM_OK : VMM_ERR_INVAL;
}
