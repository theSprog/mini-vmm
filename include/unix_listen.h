/* include/unix_listen.h — 在一个路径上建 unix socket */
#ifndef VMM_UNIX_LISTEN_H
#define VMM_UNIX_LISTEN_H

/* 建一个绑定在 path 上的 socket，type 是 SOCK_STREAM 或 SOCK_DGRAM。返回 fd（非阻塞、
 * close-on-exec），失败时打印以 what 开头的原因并返回 -1。
 *
 * path 已经是一个 socket 时先删掉：那是上次没有正常退出留下的，不删就 bind 不上；别的
 * 文件不碰。只有当前用户能连：bind 建出来的文件沿用 socket 自己的权限，所以在 bind 之前就收紧，
 * 没有别人能连的空档，也不必改进程级的 umask（它会影响别的线程正在创建的文件）。
 * 关闭之后由调用方删除 path */
int unix_bind(const char *what, const char *path, int type);

/* 同上，并开始监听连接 */
int unix_listen(const char *what, const char *path, int backlog);

#endif /* VMM_UNIX_LISTEN_H */
