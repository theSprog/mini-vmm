/* include/scsi/scsi.h — 一条 SCSI 命令，以及执行命令的各部分共用的约定
 *
 * SCSI 的模型是：发起端把一个 CDB（命令描述块，6/10/12/16 字节，第一个字节是操作码）和
 * 一块数据区交给某个 target 的某个 logical unit，得到一个字节的 status。status 是
 * CHECK CONDITION 时，另有一段 sense 数据说明原因：sense key 是大类，ASC/ASCQ 是细分。
 *
 * CDB、status、sense 的格式和怎样送到设备无关，后者叫 transport（virtio-scsi 的
 * virtqueue、U 盘的 Bulk-Only Transport 等）。这里只有前一半：transport 填好
 * struct scsi_req 的输入部分，调 scsi_target_execute（scsi/target.h），再按自己的格式把
 * 结果送回去。
 *
 * 执行是同步的，返回时命令已经完成，所以没有命令队列，也没有要中止的命令；task
 * attribute（SIMPLE、ORDERED）要求的顺序因此总是满足。
 *
 * CDB 和各种数据里的整数都是大端。参考：T10 的 SAM-5（模型）、SPC-4（所有设备都有的命
 * 令）、SBC-3（磁盘的命令）；ref/ 里的 Seagate SCSI Commands Reference Manual 按同样的
 * 格式列出了每个字段。
 */
#ifndef VMM_SCSI_SCSI_H
#define VMM_SCSI_SCSI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

#define SCSI_CDB_MAX    16
#define SCSI_SENSE_LEN  18      /* fixed format，没有附加字节 */

#define SCSI_GOOD             0x00
#define SCSI_CHECK_CONDITION  0x02

/* sense key、ASC、ASCQ 各占一个字节 */
#define SCSI_NO_SENSE            0x000000
#define SCSI_WRITE_ERROR         0x030c00   /* MEDIUM ERROR */
#define SCSI_READ_ERROR          0x031100
#define SCSI_BAD_OPCODE          0x052000   /* ILLEGAL REQUEST */
#define SCSI_LBA_OUT_OF_RANGE    0x052100
#define SCSI_BAD_CDB_FIELD       0x052400
#define SCSI_LUN_NOT_SUPPORTED   0x052500
#define SCSI_SAVING_UNSUPPORTED  0x053900
#define SCSI_UA_RESET            0x062900   /* UNIT ATTENTION：上电或复位 */
#define SCSI_UA_LUN_RESET        0x062903
#define SCSI_UA_NEXUS_LOSS       0x062907
#define SCSI_WRITE_PROTECTED     0x072700   /* DATA PROTECT */

enum scsi_opcode {
    SCSI_TEST_UNIT_READY     = 0x00,
    SCSI_REQUEST_SENSE       = 0x03,
    SCSI_INQUIRY             = 0x12,
    SCSI_MODE_SENSE_6        = 0x1a,
    SCSI_READ_CAPACITY_10    = 0x25,
    SCSI_READ_10             = 0x28,
    SCSI_WRITE_10            = 0x2a,
    SCSI_SYNCHRONIZE_CACHE_10 = 0x35,
    SCSI_MODE_SENSE_10       = 0x5a,
    SCSI_READ_16             = 0x88,
    SCSI_WRITE_16            = 0x8a,
    SCSI_SYNCHRONIZE_CACHE_16 = 0x91,
    SCSI_SERVICE_ACTION_IN_16 = 0x9e,       /* 第二个字节再分：10h 是 READ CAPACITY(16) */
    SCSI_REPORT_LUNS         = 0xa0,
};

/* out 是发起端给设备的数据，in 是放设备返回的数据的地方，方向的叫法沿用 SCSI 的
 * Data-Out / Data-In。各不超过 BLK_MAX_IOV 段，都可能是 guest 内存 */
struct scsi_req {
    /* transport 填。cdb 必须是拷贝，guest 在执行期间改不到它 */
    uint8_t             cdb[SCSI_CDB_MAX];
    unsigned            cdb_len;
    const struct iovec *out, *in;
    int                 n_out, n_in;

    /* 由 scsi_target_execute 填 */
    size_t   out_len, in_len;
    uint8_t  status;
    uint8_t  sense[SCSI_SENSE_LEN];     /* status 是 CHECK CONDITION 时有效 */
    size_t   done;                      /* 传输了的字节数，总是从数据区开头算起 */
    /* CDB 要求的数据比数据区长，命令没有执行，status 无意义。怎样报告由 transport 规定 */
    bool     overrun;
    bool     slow;                      /* 可能等了磁盘很久 */
};

/* ---- 实现命令的代码用 ---- */

/* 以 CHECK CONDITION 结束，why 是上面的 key/ASC/ASCQ */
void scsi_check(struct scsi_req *r, uint32_t why);
/* INVALID FIELD IN CDB，sense 里指出是 cdb 的哪个字节 */
void scsi_bad_field(struct scsi_req *r, unsigned byte);
/* fixed format 的 sense 数据 */
void scsi_build_sense(uint8_t sense[SCSI_SENSE_LEN], uint32_t why);
/* 返回参数数据。alloc 是 CDB 里的 allocation length：发起端留了多大的地方。数据更长时截
 * 断，数据里的长度字段不随截断改变，发起端据此知道该用多大的重试 */
void scsi_reply(struct scsi_req *r, const void *data, size_t len, size_t alloc);
/* 数据区至少有这么多字节，否则置 overrun 并返回 false */
bool scsi_need(struct scsi_req *r, bool out, uint64_t bytes);

uint64_t scsi_get_be(const uint8_t *p, unsigned bytes);
void     scsi_put_be(uint8_t *p, unsigned bytes, uint64_t v);

#endif /* VMM_SCSI_SCSI_H */
