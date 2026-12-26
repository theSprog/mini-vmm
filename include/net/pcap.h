/* include/net/pcap.h — 把一个 netdev 收发的帧存成 pcap 文件
 *
 * 抓包点在 netdev 的公共部分，所以任何后端类型都能抓，看到的是前端和后端之间真正来往的帧。
 *
 * 文件格式见 https://datatracker.ietf.org/doc/html/draft-ietf-opsawg-pcap：一个 24 字节的文件头，
 * 之后每帧一个 16 字节的记录头加帧的内容。各字段用写文件的机器的字节序，读的一方从 magic 判断。
 *
 * 每帧用一次 writev 写完，不在进程里攒着：VMM 崩溃或者被杀时，已经发生的收发都在文件里，
 * 运行中也可以用 tail -c +1 -f FILE | tcpdump -r - 看。
 */
#ifndef NET_PCAP_H
#define NET_PCAP_H

#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include <sys/uio.h>

struct pcap {
    int             fd;         /* 没打开、或者写失败之后是 -1 */
    const char     *id;         /* netdev 的 id，日志用 */
    const char     *path;
    uint64_t        frames;
    /* 收发在不同的线程上。锁里取时间并写文件，所以记录按时间先后排列、互不穿插 */
    pthread_mutex_t lock;
};

/* 新建或清空 path 并写文件头。id 和 path 在 pcap_close 之前要一直有效。失败时已打印原因，
 * 返回 VMM_ERR_SYS */
int  pcap_open(struct pcap *p, const char *id, const char *path);

/* 记下一帧，任意线程。帧是 iov 里跳过前 skip 个字节之后的内容。写失败时警告一次并停止抓包，
 * 不影响收发 */
void pcap_frame(struct pcap *p, const struct iovec *iov, int iovcnt, size_t skip);

/* 同上，调用者持有 lock。发送一帧并记下它要在一次持锁里完成：帧一交出去，对面的回应就可能在另一个线程
 * 上被记下来，文件里就成了先有回应后有请求 */
void pcap_frame_locked(struct pcap *p, const struct iovec *iov, int iovcnt, size_t skip);

/* 之后不能再有别的线程调用 pcap_frame */
void pcap_close(struct pcap *p);

#endif /* NET_PCAP_H */
