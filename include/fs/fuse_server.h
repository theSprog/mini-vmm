/* include/fs/fuse_server.h — FUSE 协议的服务端，在一个 host 目录上执行请求
 *
 * 客户端是 guest 内核的 fs/fuse：它把 VFS 操作编码成请求，自己做路径解析、权限检查
 * 和缓存，服务端看到的是“在 nodeid 5 这个目录里查 foo”。这里不认识 virtqueue，一次
 * 调用处理一条请求；host 文件的访问全部经过 fs/hostdir.h。
 *
 * 服务端替客户端记着两种东西，编号都由 guest 发回来，所以每次都要核对：
 *
 *   - nodeid 代表 guest 缓存着的一个 inode。每个返回 fuse_entry_out 的回复都给 guest
 *     多一次引用（nlookup），guest 丢掉缓存时用 FORGET 一次还清，这里才能放掉节点和
 *     它的 fd。根目录固定是 1，不会被放掉。
 *   - fh 代表一个打开的文件或目录，RELEASE 时关闭。
 *
 *   两种编号都是“表里的位置 + 代次”，位置重用时代次不同，所以 guest 发来一个早已
 *   作废的编号时得到 EBADF 或 ESTALE，而不是另一个文件。
 *
 * 和缓存有关的选择：目录项和属性允许 guest 缓存 1 秒，每次 open 让 guest 丢掉这个文件
 * 的页缓存。host 的改动因此有时限地变得可见，这和 virtiofsd 的 cache=auto 相同。不提
 * 供 WRITEBACK_CACHE：那样文件大小和修改时间以 guest 为准，host 同时改文件就会错。
 *
 * 没有实现的请求回 ENOSYS，协议规定客户端从此不再发这一种，并按没有这个功能处理。
 * 其中 GETLK/SETLK 不协商，文件锁只在 guest 内部有效：host 上加锁要等，而请求是在
 * I/O 线程上同步执行的。
 *
 * 请求里的整数是本机字节序，FUSE 客户端和服务端原本在同一台机器上，virtio-fs 沿用了
 * 这个格式；guest 和 host 都是 x86，不用转换。
 *
 * 参考：linux/fuse.h；Linux fs/fuse/（客户端对每种回复的要求）。
 */
#ifndef VMM_FS_FUSE_SERVER_H
#define VMM_FS_FUSE_SERVER_H

#include <stdbool.h>
#include <sys/uio.h>

/* 一次读写的最大字节数，也是 Linux 客户端默认的上限（256 页） */
#define FUSE_SERVER_MAX_IO   (1u << 20)

struct fuse_server;

/* 共享 path，name 用于日志。失败时已记日志，返回 NULL */
struct fuse_server *fuse_server_new(const char *path, uint32_t owner, const char *name);
void fuse_server_free(struct fuse_server *s);

/* 忘掉客户端的一切：关闭它打开的文件，放掉除根目录以外的节点 */
void fuse_server_reset(struct fuse_server *s);

/* 执行一条请求，in 是请求，out 是放回复的地方，各不超过 IOV_MAX 段。返回写进 out 的
 * 字节数；请求不需要回复时返回 0。连请求头或回复头都放不下时无法报告结果，返回 -1。
 * 请求可能等了磁盘很久（落盘、大范围复制）时把 *slow 置为 true */
int fuse_server_handle(struct fuse_server *s, const struct iovec *in, int n_in,
                       const struct iovec *out, int n_out, bool *slow);

#endif /* VMM_FS_FUSE_SERVER_H */
