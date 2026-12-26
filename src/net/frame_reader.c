/* src/net/frame_reader.c — 见 include/net/frame_reader.h */
#include <endian.h>
#include <string.h>

#include "net/frame_reader.h"

#define RECORD_MAX  (FRAME_PREFIX_LEN + FRAME_LEN_MAX)

void frame_reader_reset(struct frame_reader *r)
{
    r->start = r->end = 0;
}

uint8_t *frame_reader_space(struct frame_reader *r, size_t *room)
{
    /* 从 start 起放不下一个最长的帧时才挪动，剩下的总不到一帧 */
    if (sizeof(r->buf) - r->start < RECORD_MAX || r->start == r->end) {
        memmove(r->buf, r->buf + r->start, r->end - r->start);
        r->end -= r->start;
        r->start = 0;
    }
    *room = sizeof(r->buf) - r->end;
    return r->buf + r->end;
}

void frame_reader_fill(struct frame_reader *r, size_t n)
{
    r->end += n;
}

enum frame_state frame_reader_peek(const struct frame_reader *r, const uint8_t **frame, size_t *len)
{
    size_t have = r->end - r->start;
    uint32_t prefix;

    if (have < FRAME_PREFIX_LEN)
        return FRAME_PARTIAL;
    memcpy(&prefix, r->buf + r->start, sizeof(prefix));
    *len = be32toh(prefix);
    if (*len < FRAME_LEN_MIN || *len > FRAME_LEN_MAX)
        return FRAME_BAD_LENGTH;
    if (have - FRAME_PREFIX_LEN < *len)
        return FRAME_PARTIAL;
    *frame = r->buf + r->start + FRAME_PREFIX_LEN;
    return FRAME_READY;
}

void frame_reader_pop(struct frame_reader *r)
{
    const uint8_t *frame;
    size_t len;

    if (frame_reader_peek(r, &frame, &len) == FRAME_READY)
        r->start += FRAME_PREFIX_LEN + len;
}
