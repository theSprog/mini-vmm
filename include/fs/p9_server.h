/* include/fs/p9_server.h — 9P2000.L 协议的服务端，在一个 host 目录上执行请求
 *
 * 客户端是 guest 内核的 fs/9p。这里不认识 virtqueue，一次调用处理一条消息；host 文件
 * 的访问全部经过 fs/hostdir.h。
 *
 * 9P 的文件编号叫 fid，和 FUSE 的 nodeid 相反，号码由客户端挑，服务端只记着它现在指
 * 向谁：Tattach 让一个 fid 指向根目录，Twalk 从一个 fid 沿名字走，让另一个 fid 指向
 * 终点，Tclunk 收回。Tlopen 之后同一个 fid 又代表打开的文件，没有单独的句柄。所以：
 *
 *   - 作废的编号不需要代次，号码重用是客户端自己的事；服务端只要保证一个正在使用
 *     的号码不被悄悄改指别的文件。
 *   - 多个 fid 可以指向同一个文件，每个 fid 不占 fd，数量就不受 hostdir 的 fd 预算限
 *     制，另有上限。
 *   - fid 记着 Tattach 时的用户，它走出来的 fid 都继承这个用户，新建文件时用。
 *
 * 名字里的 ".." 一律拒绝。协议允许用它走到上级，Linux 的客户端不用；而一个目录如果正
 * 好被 host 移到了共享目录外面，它的上级就不再是共享目录里的东西。
 *
 * 缓存由客户端的挂载参数决定，服务端能做的是让 qid.version 随文件内容改变：客户端用
 * 它判断缓存的页还算不算数，值为 0 表示不许缓存。
 *
 * 追加：协议只在打开时有 APPEND 标志，写请求总是带着客户端算好的偏移。只写加 APPEND
 * 打开的由 host 决定位置，host 同时在追加也不会互相覆盖；读写加 APPEND 的按偏移写，
 * 因为客户端启用写缓存时会借这个 fid 写回任意位置的页，按追加处理就会把它们接到文
 * 件末尾。启用写缓存的客户端不会以只写方式打开，所以前一种情况没有这个问题。
 *
 * 文件锁只在 guest 内部有效：客户端先在本地加锁再问服务端，这里总是同意。host 上加锁
 * 可能要等，而请求是同步执行的。扩展属性不支持，回 EOPNOTSUPP。
 *
 * 消息里的整数是小端。参考：Plan 9 手册第 5 节（intro、walk、open、read、version）；
 * 9P2000.L 的消息没有正式规范，以 Linux 的 net/9p/client.c 和 include/net/9p/9p.h 为准。
 */
#ifndef VMM_FS_P9_SERVER_H
#define VMM_FS_P9_SERVER_H

#include <stdbool.h>
#include <sys/uio.h>

struct p9_server;

/* 共享 path，name 用于日志。失败时已记日志，返回 NULL */
struct p9_server *p9_server_new(const char *path, uint32_t owner, const char *name);
void p9_server_free(struct p9_server *s);

/* 忘掉客户端的一切：收回所有 fid，关闭打开的文件 */
void p9_server_reset(struct p9_server *s);

/* 执行一条消息，in 是请求，out 是放回复的地方，各不超过 IOV_MAX 段。返回写进 out 的字
 * 节数；连消息头或错误回复都放不下时无法报告结果，返回 -1。请求可能等了磁盘很久时把
 * *slow 置为 true */
int p9_server_handle(struct p9_server *s, const struct iovec *in, int n_in,
                     const struct iovec *out, int n_out, bool *slow);

#endif /* VMM_FS_P9_SERVER_H */
