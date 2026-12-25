/* include/fs/hostdir.h — 代替 guest 访问一个 host 目录，并且只访问这个目录
 *
 * 文件共享协议（FUSE、9P）的服务端都要在 host 目录上执行 guest 要求的操作，而
 * 名字和次序完全由 guest 决定。这一层把“出不去”集中在一处，协议代码不直接用
 * 路径，也就没有机会写错。它不认识任何协议。
 *
 * 怎样保证出不去：
 *   - 不拼路径。每个文件由一个 struct hostnode 代表，里面是它的 O_PATH fd；所有操
 *     作的形式都是“这个节点”或者“这个目录节点下叫 name 的一项”，name 只有一级，不
 *     含 '/'，不是 "." 或 ".."。路径字符串在检查和使用之间可能被改名或换成符号链
 *     接，fd 不会。
 *   - 不跟随符号链接。链接的内容原样交给 guest，由 guest 内核在 guest 的目录树里解
 *     释，指向 /etc 的链接指的就是 guest 的 /etc。
 *   - 不跨挂载点（RESOLVE_NO_XDEV），遇到时报 EXDEV。guest 看到的是一个文件系统，两
 *     个 host 文件系统的 inode 号可能相同，tar、find 靠它判断硬链接和回路。
 *   - 打开一个节点之前核对类型，只打开普通文件和目录。打开 FIFO 会一直等对端，打开
 *     设备节点有副作用；guest 自己处理这些类型，不需要 host 打开。
 *   - 不创建设备节点，否则以 root 运行的 VMM 会替 guest 造出 host 设备的入口。
 *
 * 属主：VMM 以普通用户运行时，它建的文件只能属于自己，所以只有一对映射：VMM 的有效
 * uid、gid 对应 guest 的一个用户 owner（uid 和 gid 相同），默认是 root。别的 host 用
 * 户在 guest 里显示为 65534。guest 要求的其他属主（chown，或者别的用户新建文件）得
 * 不到满足，报 EPERM，不悄悄换一个属主。唯一的例外是 guest 的 root：它总能新建文
 * 件，新文件属于 owner，否则 owner 不是 root 时，guest 里以 root 运行的程序什么都写
 * 不了。访问权限由 host 内核按 VMM 的身份检查。
 *
 * fd 预算：节点和打开的文件各占一个 fd，guest 缓存多少 inode 就占多少。hostdir_open
 * 把进程的 fd 软限制提到硬限制，并给 VMM 的其他部分留出一份，超出时报 ENFILE；否则
 * guest 遍历一棵大目录树就能让 VMM 打不开任何文件。
 *
 * 线程：一个 hostdir 的全部调用要在外部串行；不同的 hostdir 之间没有约束。
 *
 * 返回值：除 hostdir_open 外，失败时都返回 -errno，成功返回 0 或说明中的非负值。
 */
#ifndef VMM_FS_HOSTDIR_H
#define VMM_FS_HOSTDIR_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <time.h>

/* host 上没有对应的 guest 用户时显示的 uid、gid，和内核的 overflowuid 一致 */
#define HOSTDIR_NOBODY 65534u
/* owner 的上限。再大的编号里有 (uid_t)-1，它在 chown 里表示“不改” */
#define HOSTDIR_MAX_OWNER 0x7fffffffu

struct hostnode {
    struct hostnode *next;      /* 哈希链 */
    int              fd;        /* O_PATH */
    dev_t            dev;
    ino_t            ino;
    mode_t           type;      /* S_IFMT 部分；一个 inode 的类型不会变 */
    unsigned         refs;
    uint64_t         cookie;    /* 归使用者，建立时为 0 */
};

struct hostdir {
    const char       *name;     /* 日志用 */
    struct hostnode  *root;     /* 从 open 到 close 一直存在 */
    int               proc_fd;  /* /proc/self/fd：由 O_PATH fd 得到能读写的 fd */
    uid_t             uid;
    gid_t             gid;
    uint32_t          owner;    /* 它们在 guest 里显示成的 uid、gid */
    struct hostnode **bucket;   /* 同一个 inode 只有一个节点，按 (dev, ino) 查 */
    size_t            nr_buckets, nr_nodes;
};

/* 打开 path。owner 见文件头。失败时已记日志，返回 VMM_ERR_* */
int  hostdir_open(struct hostdir *d, const char *path, uint32_t owner, const char *name);
/* 释放全部节点，包括还被引用的 */
void hostdir_close(struct hostdir *d);

/* 所有 hostdir 此刻占用的 fd 数 */
unsigned hostdir_fds(void);

/* ---- 节点。返回节点的函数都给出一个引用，用完 put ---- */

int  hostdir_lookup(struct hostdir *d, struct hostnode *dir, const char *name,
                    struct hostnode **out);
struct hostnode *hostdir_get(struct hostnode *n);
void hostdir_put(struct hostdir *d, struct hostnode *n);

/* st 里的 uid、gid 已经换成 guest 看到的 */
int  hostdir_stat(struct hostdir *d, struct hostnode *n, struct stat *st);
/* 设备节点的编号，按内核对外的 32 位编码。st_rdev 是 glibc 自己的编码，guest 看不懂 */
uint32_t hostdir_rdev(const struct stat *st);
int  hostdir_statfs(struct hostnode *n, struct statfs *st);
/* 返回长度，结果没有结尾的 0；超过 size 的部分截掉 */
int  hostdir_readlink(struct hostnode *n, char *buf, size_t size);

int  hostdir_chmod(struct hostdir *d, struct hostnode *n, mode_t mode);
/* uid、gid 是 guest 的，(uint32_t)-1 表示不改 */
int  hostdir_chown(struct hostdir *d, struct hostnode *n, uint32_t uid, uint32_t gid);
int  hostdir_utimens(struct hostnode *n, const struct timespec ts[2]);
int  hostdir_truncate(struct hostdir *d, struct hostnode *n, uint64_t size);

/* 打开普通文件或目录，返回 fd，用 hostdir_close_fd 关闭。只认 O_ACCMODE、O_TRUNC、
 * O_SYNC、O_DSYNC：其余的或者只在 guest 里有意义，或者（O_DIRECT）对 buffer 的对齐
 * 要求在 guest 内存上不成立。O_APPEND 也不认，因为同一个 fd 还要按偏移写回 guest
 * 映射过的页，追加由写的一方逐次指定 */
int  hostdir_open_fd(struct hostdir *d, struct hostnode *n, int flags);
void hostdir_close_fd(int fd);

/* ---- 目录 dir 下的一项 ---- */

/* 新建的一方在 guest 里的身份。mode 就是最终的权限，umask 由 guest 自己算好 */
struct hostcred {
    uint32_t uid, gid;
};

/* 新建并打开普通文件，返回 fd。已经存在时，flags 带 O_EXCL 就报 EEXIST，否则打开它 */
int  hostdir_create(struct hostdir *d, struct hostnode *dir, const char *name, int flags,
                    mode_t mode, struct hostcred who, struct hostnode **out);
int  hostdir_mkdir(struct hostdir *d, struct hostnode *dir, const char *name, mode_t mode,
                   struct hostcred who, struct hostnode **out);
/* mode 的类型部分是普通文件、FIFO 或 socket */
int  hostdir_mknod(struct hostdir *d, struct hostnode *dir, const char *name, mode_t mode,
                   struct hostcred who, struct hostnode **out);
int  hostdir_symlink(struct hostdir *d, struct hostnode *dir, const char *name,
                     const char *target, struct hostcred who, struct hostnode **out);
int  hostdir_link(struct hostdir *d, struct hostnode *n, struct hostnode *dir, const char *name);
/* rmdir 为真时只删目录，否则只删目录以外的 */
int  hostdir_unlink(struct hostnode *dir, const char *name, bool rmdir);
/* flags 是 RENAME_NOREPLACE 或 RENAME_EXCHANGE */
int  hostdir_rename(struct hostnode *from, const char *name, struct hostnode *to,
                    const char *newname, unsigned flags);

#endif /* VMM_FS_HOSTDIR_H */
