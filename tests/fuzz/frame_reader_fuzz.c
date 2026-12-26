/* tests/fuzz/frame_reader_fuzz.c — 从字节流里拼帧的 libFuzzer target（src/net/frame_reader.c）
 *
 * 流的内容和每次读到多少都由对面的进程决定。oracle 是把整条流放在一起直接切：不管分几次、在哪里
 * 切断，得到的帧序列、最后停在哪里都必须一样，另外不得触发 ASan/UBSan 报告。
 *
 * 输入格式：[0] 几个分段长度（n），[1 .. 2n] 每段的长度（小端 16 位，用完了从头再来，0 当作 1），
 * 其余是流的内容。
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "net/frame_reader.h"

static void require(int ok)
{
    if (!ok)
        abort();
}

/* 直接在整条流上切出 off 处的记录 */
static enum frame_state cut(const uint8_t *s, size_t size, size_t off, size_t *len)
{
    if (size - off < 4)
        return FRAME_PARTIAL;
    s += off;
    *len = (size_t)s[0] << 24 | s[1] << 16 | s[2] << 8 | s[3];
    if (*len < 14 || *len > 65553)
        return FRAME_BAD_LENGTH;
    return size - off - 4 < *len ? FRAME_PARTIAL : FRAME_READY;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct frame_reader r;
    const uint8_t *steps = data + 1, *s, *frame;
    size_t n, off = 0, fed = 0, step, room, len, want, i = 0;
    enum frame_state state = FRAME_PARTIAL;

    if (!size || size < 1 + 2 * (size_t)data[0])
        return 0;
    n = data[0];
    s = steps + 2 * n;
    size -= 1 + 2 * n;
    frame_reader_reset(&r);
    while (fed < size && state != FRAME_BAD_LENGTH) {
        uint8_t *p = frame_reader_space(&r, &room);

        require(room > 0 && p >= r.buf && p + room <= r.buf + sizeof(r.buf));
        step = n ? steps[2 * (i % n)] | (size_t)steps[2 * (i % n) + 1] << 8 : room;
        i++;
        step = step ? step : 1;
        step = step < room ? step : room;
        step = step < size - fed ? step : size - fed;
        memcpy(p, s + fed, step);
        frame_reader_fill(&r, step);
        fed += step;
        while ((state = frame_reader_peek(&r, &frame, &len)) == FRAME_READY) {
            require(cut(s, size, off, &want) == FRAME_READY && len == want);
            require(!memcmp(frame, s + off + 4, len));
            off += 4 + len;
            frame_reader_pop(&r);
        }
    }
    require(cut(s, size, off, &want) == state);
    return 0;
}
