/* src/net/link_sim.c — 见 include/net/link_sim.h */
#include <stdlib.h>
#include <string.h>

#include "vmm.h"
#include "net/link_sim.h"

/* 线上最多同时有多少帧。没有带宽限制、时延又长时，只有它限制内存 */
#define MAX_FRAMES  8192

#define ETH_HDR_LEN     14
#define ETH_TYPE_OFF    12
#define ETH_TYPE_ARP    0x0806

/* 每帧要做的几个决定，各用一个随机数：改一种概率不会影响别的决定 */
enum { DRAW_LOSS, DRAW_DUPLICATE, DRAW_CORRUPT, DRAW_WHERE, DRAW_REORDER, NR_DRAWS };

/* splitmix64 的输出函数：把相邻的整数打散成互不相关的数 */
static uint64_t mix(uint64_t x)
{
    x += 0x9e3779b97f4a7c15u;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9u;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebu;
    return x ^ (x >> 31);
}

/* 第 n 帧的第 what 个随机数 */
static uint64_t draw(const struct link_sim *ls, uint64_t n, unsigned what)
{
    return mix(ls->stream ^ (n * NR_DRAWS + what));
}

static bool happens(const struct link_sim *ls, uint64_t n, unsigned what, uint32_t ppm)
{
    return draw(ls, n, what) % LINK_PPM < ppm;
}

void link_sim_init(struct link_sim *ls, const struct link_params *p, unsigned direction,
                   size_t hdr_len)
{
    memset(ls, 0, sizeof(*ls));
    ls->p = *p;
    ls->stream = mix(mix(p->seed) + direction);
    ls->hdr_len = hdr_len;
}

void link_sim_destroy(struct link_sim *ls)
{
    while (ls->head)
        link_sim_pop(ls);
}

/* 帧什么时候离开瓶颈。队列满了返回 false */
static bool leave_bottleneck(struct link_sim *ls, uint64_t now_us, size_t len, uint64_t *at_us)
{
    uint64_t start = ls->idle_at_us > now_us ? ls->idle_at_us : now_us;
    uint64_t each;

    *at_us = now_us;
    if (!ls->p.rate)
        return true;
    /* 排着多少帧由还要送多久折算：队列的长度按满长的帧计，短帧占得少 */
    each = 1514 * 8 * 1000000ull / ls->p.rate;
    if (start - now_us >= ls->p.queue * each)
        return false;
    ls->idle_at_us = *at_us = start + len * 8 * 1000000ull / ls->p.rate;
    return true;
}

/* 没有内存时返回 NULL，和线上丢了一样 */
static struct link_frame *insert(struct link_sim *ls, uint64_t at_us, const uint8_t *frame,
                                 size_t len)
{
    struct link_frame *f = malloc(sizeof(*f) + len), *after = ls->tail;

    if (!f)
        return NULL;
    f->at_us = at_us;
    f->len = len;
    memcpy(f->data, frame, len);
    while (after && after->at_us > at_us)
        after = after->prev;
    f->prev = after;
    f->next = after ? after->next : ls->head;
    *(f->next ? &f->next->prev : &ls->tail) = f;
    *(after ? &after->next : &ls->head) = f;
    ls->nr_frames++;
    return f;
}

/* 翻转一个比特。校验和一定能发现一个比特的错误，所以收到的内容仍然应当完全正确。放过两样没有
 * 校验和的东西：以太网头和 ARP，它们在真实的网线上由帧尾的 FCS 保护，坏了的话接收的网卡就丢掉了，
 * 不会出现在这里 */
static bool corrupt(const struct link_sim *ls, uint64_t n, uint8_t *frame, size_t len)
{
    const size_t from = ls->hdr_len + ETH_HDR_LEN;
    const uint8_t *type = frame + ls->hdr_len + ETH_TYPE_OFF;
    uint64_t bit;

    if (len <= from || (type[0] << 8 | type[1]) == ETH_TYPE_ARP)
        return false;
    bit = draw(ls, n, DRAW_WHERE) % ((len - from) * 8);
    frame[from + bit / 8] ^= (uint8_t)(1u << (bit % 8));
    return true;
}

void link_sim_push(struct link_sim *ls, uint64_t now_us, const uint8_t *frame, size_t len)
{
    uint64_t n = ls->stats.frames++, at_us;
    struct link_frame *f;

    if (ls->nr_frames >= MAX_FRAMES || !leave_bottleneck(ls, now_us, len - ls->hdr_len, &at_us)) {
        ls->stats.overflowed++;
        return;
    }
    /* 丢掉的帧也占用了瓶颈：它是在线上丢的 */
    if (happens(ls, n, DRAW_LOSS, ls->p.loss)) {
        ls->stats.lost++;
        return;
    }
    if (happens(ls, n, DRAW_REORDER, ls->p.reorder))
        ls->stats.reordered++;
    else
        at_us += ls->p.delay_us;

    if (happens(ls, n, DRAW_DUPLICATE, ls->p.duplicate)) {
        ls->stats.duplicated++;
        insert(ls, at_us, frame, len);
    }
    /* 重复的两份里只坏一份 */
    f = insert(ls, at_us, frame, len);
    if (f && happens(ls, n, DRAW_CORRUPT, ls->p.corrupt) && corrupt(ls, n, f->data, len))
        ls->stats.corrupted++;
}

const struct link_frame *link_sim_peek(const struct link_sim *ls, uint64_t now_us)
{
    return ls->head && ls->head->at_us <= now_us ? ls->head : NULL;
}

void link_sim_pop(struct link_sim *ls)
{
    struct link_frame *f = ls->head;

    ls->head = f->next;
    *(f->next ? &f->next->prev : &ls->tail) = NULL;
    ls->nr_frames--;
    free(f);
}

uint64_t link_sim_deadline(const struct link_sim *ls)
{
    return ls->head ? ls->head->at_us : UINT64_MAX;
}
