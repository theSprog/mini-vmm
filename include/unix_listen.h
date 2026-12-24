/* include/unix_listen.h — 在一个路径上监听 unix socket */
#ifndef VMM_UNIX_LISTEN_H
#define VMM_UNIX_LISTEN_H

/* 返回监听 fd（非阻塞、close-on-exec），失败时打印以 what 开头的原因并返回 -1。
 *
 * path 已经是一个 socket 时先删掉：那是上次没有正常退出留下的，不删就 bind 不上；别的
 * 文件不碰。只有当前用户能连：权限在 bind 之后、listen 之前收紧，这段时间里的连接一律
 * 被拒绝，所以不必改进程级的 umask（它会影响别的线程正在创建的文件）。
 * 关闭之后由调用方删除 path */
int unix_listen(const char *what, const char *path, int backlog);

#endif /* VMM_UNIX_LISTEN_H */
