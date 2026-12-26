/* include/net/frame_reader.h — 从字节流里找出一个个帧
 *
 * 流上的格式是 QEMU 的 -netdev stream 定下的：每一帧前面是 4 字节大端的长度，只算帧本身。流不保留
 * 边界，一次读到的可以是半个长度、半帧，也可以是好几帧。没有别的同步手段，所以长度一旦不合理，
 * 后面的字节就再也分不清了，只能断开重来。
 *
 * 只管理缓冲，不碰 fd：
 *
 *   p = frame_reader_space(r, &room);  读到 p，最多 room 字节
 *   frame_reader_fill(r, n);           读到了 n 字节
 *   while (frame_reader_peek(r, &frame, &len) == FRAME_READY) { 用掉它; frame_reader_pop(r); }
 */
#ifndef NET_FRAME_READER_H
#define NET_FRAME_READER_H

#include <stddef.h>
#include <stdint.h>

#define FRAME_PREFIX_LEN  4

/* 一帧的长度范围：至少有以太网首部；最长的是 MTU 65535 的帧，加上首部和 VLAN tag */
#define FRAME_LEN_MIN     14
#define FRAME_LEN_MAX     (65535 + 14 + 4)

/* 放得下好几个最长的帧，一次系统调用能多读一些 */
#define FRAME_READER_BUF  (4 * (FRAME_PREFIX_LEN + FRAME_LEN_MAX))

enum frame_state {
    FRAME_READY,
    FRAME_PARTIAL,      /* 要再读一些才知道 */
    FRAME_BAD_LENGTH,   /* 这条流不能再用 */
};

struct frame_reader {
    size_t  start, end;             /* 还没有取走的字节是 buf[start, end) */
    uint8_t buf[FRAME_READER_BUF];
};

void frame_reader_reset(struct frame_reader *r);

/* 可以写进新数据的地方。没有完整的帧等着时，*room 总是大于 0。之前 peek 得到的指针失效 */
uint8_t *frame_reader_space(struct frame_reader *r, size_t *room);
void frame_reader_fill(struct frame_reader *r, size_t n);

/* 最前面的一帧。FRAME_BAD_LENGTH 时 *len 是那个长度 */
enum frame_state frame_reader_peek(const struct frame_reader *r, const uint8_t **frame, size_t *len);
/* 去掉 peek 得到的那一帧 */
void frame_reader_pop(struct frame_reader *r);

#endif /* NET_FRAME_READER_H */
