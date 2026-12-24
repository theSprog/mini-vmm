/* include/iov.h — 按字节位置访问一串 iovec
 *
 * guest 怎样把一条消息切成几段由它决定，解析消息的代码只认字节位置。拷出来的值要
 * 先检查再使用：之后编译器不会改回去重读 guest 内存，guest 在检查之后改它也不影响。
 */
#ifndef VMM_IOV_H
#define VMM_IOV_H

#include <stddef.h>
#include <sys/uio.h>

size_t iov_len(const struct iovec *iov, int n);

/* 跳过 skip 字节之后的 len 字节，写进 out（容量至少 n），返回 iovec 数。不够长时只
 * 切到末尾 */
int iov_slice(struct iovec *out, const struct iovec *iov, int n, size_t skip, size_t len);

/* 从 off 处开始拷贝 len 字节，返回实际拷贝的字节数 */
size_t iov_read(const struct iovec *iov, int n, size_t off, void *dst, size_t len);
size_t iov_write(const struct iovec *iov, int n, size_t off, const void *src, size_t len);

#endif /* VMM_IOV_H */
