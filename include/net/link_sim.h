/* include/net/link_sim.h — 一条会丢帧、乱序、重复、损坏、有时延和带宽的线路，一个方向
 *
 * 纯计算：不碰 fd，也不看时钟，时间由调用方传进来（微秒，只增不减）。帧依次经过：
 *
 *   push ─→ [瓶颈队列，按 rate 逐帧送出，满了就丢] ─→ [线路：丢失、损坏、重复、时延] ─→ peek/pop
 *
 * 第 n 帧的遭遇只由 seed、方向和 n 决定，和它什么时候到、两个方向怎样交错都没有关系，所以同一个
 * seed 总是丢掉同样序号的帧。唯一的例外是瓶颈队列满而丢帧，那由到达的快慢决定。
 */
#ifndef NET_LINK_SIM_H
#define NET_LINK_SIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LINK_PPM  1000000u          /* 概率的单位是百万分之一 */

struct link_params {
    uint32_t loss, duplicate, corrupt;
    uint32_t reorder;               /* 不经过时延，于是越过前面还在路上的帧 */
    uint64_t delay_us;              /* 单程 */
    uint64_t rate;                  /* 每秒的比特数，0 表示不限 */
    unsigned queue;                 /* 瓶颈队列的长度，单位是帧。只在 rate 不为 0 时有意义 */
    uint64_t seed;
};

struct link_stats {
    uint64_t frames;                /* 送进来的 */
    uint64_t lost, duplicated, corrupted, reordered;
    uint64_t overflowed;            /* 瓶颈队列满了 */
};

struct link_frame {
    struct link_frame *next, *prev;
    uint64_t at_us;                 /* 到达另一端的时刻 */
    size_t   len;
    uint8_t  data[];
};

struct link_sim {
    struct link_params p;
    uint64_t stream;                /* 这个方向的随机数流 */
    size_t   hdr_len;               /* 每帧前面不在线上传输的字节，不会损坏 */
    uint64_t idle_at_us;            /* 瓶颈送完已经排队的帧的时刻 */
    struct link_frame *head, *tail; /* 按 at_us 从早到晚，同一时刻的按进来的顺序 */
    unsigned nr_frames;
    struct link_stats stats;
};

/* direction 让两个方向的随机数互不相干 */
void link_sim_init(struct link_sim *ls, const struct link_params *p, unsigned direction,
                   size_t hdr_len);
void link_sim_destroy(struct link_sim *ls);

/* 一帧上线，内容被复制。len 至少是 hdr_len */
void link_sim_push(struct link_sim *ls, uint64_t now_us, const uint8_t *frame, size_t len);

/* 已经到达另一端的下一帧，没有时返回 NULL。取走之前一直是同一帧 */
const struct link_frame *link_sim_peek(const struct link_sim *ls, uint64_t now_us);
void link_sim_pop(struct link_sim *ls);

/* 下一帧到达的时刻，线上没有帧时是 UINT64_MAX */
uint64_t link_sim_deadline(const struct link_sim *ls);

#endif /* NET_LINK_SIM_H */
