/* src/iov.c — 按字节位置访问一串 iovec，见 include/iov.h */
#include <stdbool.h>
#include <string.h>

#include "iov.h"

size_t iov_len(const struct iovec *iov, int n)
{
    size_t len = 0;
    int i;

    for (i = 0; i < n; i++)
        len += iov[i].iov_len;
    return len;
}

/* 从第 *i 段的 *off 处取下一块不跨段的内存，最多 len 字节，并前进。到末尾返回 0 */
static size_t next_piece(const struct iovec *iov, int n, int *i, size_t *off, size_t len,
                         void **p)
{
    size_t left;

    while (*i < n && *off >= iov[*i].iov_len)
        *off -= iov[(*i)++].iov_len;
    if (*i == n || len == 0)
        return 0;
    left = iov[*i].iov_len - *off;
    *p = (char *)iov[*i].iov_base + *off;
    left = left < len ? left : len;
    *off += left;
    return left;
}

int iov_slice(struct iovec *out, const struct iovec *iov, int n, size_t skip, size_t len)
{
    int i = 0, nr = 0;
    size_t got;
    void *p;

    while ((got = next_piece(iov, n, &i, &skip, len, &p)) > 0) {
        out[nr++] = (struct iovec){ p, got };
        len -= got;
    }
    return nr;
}

static size_t copy(const struct iovec *iov, int n, size_t off, char *buf, size_t len, bool out)
{
    size_t done = 0, got;
    int i = 0;
    void *p;

    while ((got = next_piece(iov, n, &i, &off, len - done, &p)) > 0) {
        memcpy(out ? buf + done : p, out ? p : buf + done, got);
        done += got;
    }
    return done;
}

size_t iov_read(const struct iovec *iov, int n, size_t off, void *dst, size_t len)
{
    return copy(iov, n, off, dst, len, true);
}

size_t iov_write(const struct iovec *iov, int n, size_t off, const void *src, size_t len)
{
    return copy(iov, n, off, (char *)src, len, false);
}
