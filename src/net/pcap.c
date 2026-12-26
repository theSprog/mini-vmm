/* src/net/pcap.c — 把帧存成 pcap 文件，约定见 include/net/pcap.h */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vmm.h"
#include "net/pcap.h"

#define PCAP_MAGIC_NSEC     0xa1b23c4d  /* 时间戳的小数部分以纳秒计 */
#define LINKTYPE_ETHERNET   1
/* 每条记录最多保存这么多字节。帧总是整个写进去，这个数只是告诉读的一方要准备多大的缓冲，
 * 取 libpcap 接受的最大值，大于任何一帧 */
#define PCAP_SNAPLEN        262144

struct pcap_file_hdr {
    uint32_t magic;
    uint16_t version_major, version_minor;
    uint32_t reserved1, reserved2;
    uint32_t snaplen;
    uint32_t linktype;
};

struct pcap_record_hdr {
    uint32_t ts_sec, ts_nsec;
    uint32_t captured_len;      /* 文件里跟着多少字节 */
    uint32_t original_len;      /* 线上的帧有多长 */
};

_Static_assert(sizeof(struct pcap_file_hdr) == 24, "pcap file header layout");
_Static_assert(sizeof(struct pcap_record_hdr) == 16, "pcap record header layout");

int pcap_open(struct pcap *p, const char *id, const char *path)
{
    struct pcap_file_hdr h = {
        .magic = PCAP_MAGIC_NSEC, .version_major = 2, .version_minor = 4,
        .snaplen = PCAP_SNAPLEN, .linktype = LINKTYPE_ETHERNET,
    };

    p->id = id;
    p->path = path;
    p->frames = 0;
    pthread_mutex_init(&p->lock, NULL);
    /* 帧里可能有密码之类的内容，只让属主读 */
    p->fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (p->fd < 0) {
        vmm_err("netdev %s: pcap=%s: %s", id, path, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (write(p->fd, &h, sizeof(h)) != (ssize_t)sizeof(h)) {
        vmm_err("netdev %s: pcap=%s: cannot write the file header: %s", id, path,
                strerror(errno));
        close(p->fd);
        p->fd = -1;
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

/* 调用者持锁。iov[0] 是留给记录头的，后面 n - 1 段是帧，共 len 字节 */
static void write_record(struct pcap *p, struct iovec *iov, int n, size_t len)
{
    struct pcap_record_hdr h = { .captured_len = (uint32_t)len, .original_len = (uint32_t)len };
    struct timespec now;
    ssize_t r;

    clock_gettime(CLOCK_REALTIME, &now);
    h.ts_sec = (uint32_t)now.tv_sec;
    h.ts_nsec = (uint32_t)now.tv_nsec;
    iov[0] = (struct iovec){ .iov_base = &h, .iov_len = sizeof(h) };
    r = writev(p->fd, iov, n);
    if (r == (ssize_t)(sizeof(h) + len)) {
        p->frames++;
        return;
    }
    /* 最常见的是磁盘满。留下的半条记录在文件末尾，读的一方会报告截断但前面的帧都在；接着写
     * 会让后面的记录全部错位，所以到此为止 */
    vmm_warn("netdev %s: pcap=%s: writing a frame failed: %s, capture stopped after %llu frames",
             p->id, p->path, r < 0 ? strerror(errno) : "short write",
             (unsigned long long)p->frames);
    close(p->fd);
    p->fd = -1;
}

void pcap_frame_locked(struct pcap *p, const struct iovec *iov, int iovcnt, size_t skip)
{
    struct iovec rec[iovcnt + 1];
    size_t len = 0;
    int i, n = 1;

    for (i = 0; i < iovcnt; i++) {
        size_t cut = skip < iov[i].iov_len ? skip : iov[i].iov_len;

        skip -= cut;
        if (cut == iov[i].iov_len)
            continue;
        rec[n++] = (struct iovec){ (uint8_t *)iov[i].iov_base + cut, iov[i].iov_len - cut };
        len += iov[i].iov_len - cut;
    }
    if (p->fd >= 0)
        write_record(p, rec, n, len);
}

void pcap_frame(struct pcap *p, const struct iovec *iov, int iovcnt, size_t skip)
{
    pthread_mutex_lock(&p->lock);
    pcap_frame_locked(p, iov, iovcnt, skip);
    pthread_mutex_unlock(&p->lock);
}

void pcap_close(struct pcap *p)
{
    if (p->fd < 0)
        return;
    vmm_info("netdev %s: %llu frames written to %s", p->id, (unsigned long long)p->frames,
             p->path);
    close(p->fd);
    p->fd = -1;
}
