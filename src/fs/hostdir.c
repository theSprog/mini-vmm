/* src/fs/hostdir.c — 代替 guest 访问一个 host 目录，见 include/fs/hostdir.h */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/openat2.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>

#include "vmm.h"
#include "fs/hostdir.h"

/* 留给 VMM 其他部分的 fd：磁盘、TAP、eventfd、monitor 连接等 */
#define FD_RESERVE   256
#define MIN_BUCKETS  64

/* ------------------------------------------------------------------ */
/* fd 预算                                                             */
/* ------------------------------------------------------------------ */

/* 进程的 fd 限制是所有共享目录共用的 */
static atomic_uint g_fds;
static atomic_uint g_fd_limit;

unsigned hostdir_fds(void)
{
    return atomic_load(&g_fds);
}

static int raise_fd_limit(const char *name)
{
    struct rlimit rl;

    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        vmm_err("%s: getrlimit(RLIMIT_NOFILE): %s", name, strerror(errno));
        return VMM_ERR_SYS;
    }
    if (rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
            vmm_warn("%s: cannot raise the open file limit: %s", name, strerror(errno));
        getrlimit(RLIMIT_NOFILE, &rl);
    }
    if (rl.rlim_cur <= 2 * FD_RESERVE) {
        vmm_err("%s: the open file limit (%llu) is too low to share a directory", name,
                (unsigned long long)rl.rlim_cur);
        return VMM_ERR_SYS;
    }
    if (rl.rlim_cur > INT32_MAX)
        rl.rlim_cur = INT32_MAX;
    atomic_store(&g_fd_limit, (unsigned)rl.rlim_cur - FD_RESERVE);
    return VMM_OK;
}

/* 给刚得到的 fd 记账。fd 可以是失败的系统调用的返回值，此时返回 -errno */
static int take_fd(int fd)
{
    if (fd < 0)
        return -errno;
    if (atomic_fetch_add(&g_fds, 1) >= atomic_load(&g_fd_limit)) {
        hostdir_close_fd(fd);
        return -ENFILE;
    }
    return fd;
}

void hostdir_close_fd(int fd)
{
    close(fd);
    atomic_fetch_sub(&g_fds, 1);
}

/* ------------------------------------------------------------------ */
/* 节点                                                                */
/* ------------------------------------------------------------------ */

static int result(int r)
{
    return r < 0 ? -errno : 0;
}

static int check_name(const char *name)
{
    size_t len = strlen(name);

    if (len == 0 || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, ".."))
        return -EINVAL;
    return len > NAME_MAX ? -ENAMETOOLONG : 0;
}

static struct hostnode **bucket_of(struct hostdir *d, dev_t dev, ino_t ino)
{
    uint64_t h = (ino ^ ((uint64_t)dev << 32)) * 0x9e3779b97f4a7c15ull;

    return &d->bucket[(h >> 32) & (d->nr_buckets - 1)];
}

/* 桶数翻倍。内存不够时保持原样，链变长但仍然正确 */
static void grow(struct hostdir *d)
{
    struct hostnode **old = d->bucket, **b, *n, *next;
    size_t i, nr = d->nr_buckets;

    b = calloc(nr * 2, sizeof(*b));
    if (!b)
        return;
    d->bucket = b;
    d->nr_buckets = nr * 2;
    for (i = 0; i < nr; i++) {
        for (n = old[i]; n; n = next) {
            next = n->next;
            b = bucket_of(d, n->dev, n->ino);
            n->next = *b;
            *b = n;
        }
    }
    free(old);
}

/* 为 O_PATH fd 找到或新建节点，fd 归它。已有节点持着自己的 fd，它的 inode 号不会被
 * 重用，所以 (dev, ino) 相同就是同一个文件 */
static int node_from_fd(struct hostdir *d, int fd, struct hostnode **out)
{
    struct hostnode *n, **b;
    struct stat st;
    int r = result(fstat(fd, &st));

    if (r < 0) {
        hostdir_close_fd(fd);
        return r;
    }
    for (n = *bucket_of(d, st.st_dev, st.st_ino); n; n = n->next) {
        if (n->dev == st.st_dev && n->ino == st.st_ino) {
            hostdir_close_fd(fd);
            *out = hostdir_get(n);
            return 0;
        }
    }
    n = calloc(1, sizeof(*n));
    if (!n) {
        hostdir_close_fd(fd);
        return -ENOMEM;
    }
    if (d->nr_nodes++ >= d->nr_buckets)
        grow(d);
    n->fd   = fd;
    n->dev  = st.st_dev;
    n->ino  = st.st_ino;
    n->type = st.st_mode & S_IFMT;
    n->refs = 1;
    b = bucket_of(d, n->dev, n->ino);
    n->next = *b;
    *b = n;
    *out = n;
    return 0;
}

struct hostnode *hostdir_get(struct hostnode *n)
{
    n->refs++;
    return n;
}

void hostdir_put(struct hostdir *d, struct hostnode *n)
{
    struct hostnode **p;

    if (--n->refs)
        return;
    for (p = bucket_of(d, n->dev, n->ino); *p != n; p = &(*p)->next)
        ;
    *p = n->next;
    d->nr_nodes--;
    hostdir_close_fd(n->fd);
    free(n);
}

int hostdir_lookup(struct hostdir *d, struct hostnode *dir, const char *name,
                   struct hostnode **out)
{
    struct open_how how = {
        .flags   = O_PATH | O_NOFOLLOW | O_CLOEXEC,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_XDEV | RESOLVE_NO_MAGICLINKS,
    };
    int r = check_name(name), fd;

    if (r < 0)
        return r;
    fd = take_fd((int)syscall(SYS_openat2, dir->fd, name, &how, sizeof(how)));
    return fd < 0 ? fd : node_from_fd(d, fd, out);
}

int hostdir_open(struct hostdir *d, const char *path, uint32_t owner, const char *name)
{
    int fd, r;

    memset(d, 0, sizeof(*d));
    d->name = name;
    d->uid  = geteuid();
    d->gid  = getegid();
    d->owner = owner;
    r = raise_fd_limit(name);
    if (r != VMM_OK)
        return r;
    d->proc_fd = take_fd(open("/proc/self/fd", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (d->proc_fd < 0) {
        vmm_err("%s: cannot open /proc/self/fd: %s", name, strerror(-d->proc_fd));
        return VMM_ERR_SYS;
    }
    d->nr_buckets = MIN_BUCKETS;
    d->bucket = calloc(d->nr_buckets, sizeof(d->bucket[0]));
    fd = d->bucket ? take_fd(open(path, O_PATH | O_DIRECTORY | O_CLOEXEC)) : -ENOMEM;
    r = fd < 0 ? fd : node_from_fd(d, fd, &d->root);
    if (r < 0) {
        vmm_err("%s: cannot share %s: %s", name, path, strerror(-r));
        free(d->bucket);
        hostdir_close_fd(d->proc_fd);
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

void hostdir_close(struct hostdir *d)
{
    size_t i;

    for (i = 0; i < d->nr_buckets; i++) {
        while (d->bucket[i]) {
            d->bucket[i]->refs = 1;
            hostdir_put(d, d->bucket[i]);
        }
    }
    free(d->bucket);
    hostdir_close_fd(d->proc_fd);
}

/* ------------------------------------------------------------------ */
/* 对一个节点的操作                                                    */
/* ------------------------------------------------------------------ */

/* 节点在 /proc/self/fd 下的名字。O_PATH fd 不能读写，经这个链接可以重新打开同一个
 * inode，不经过它的路径，所以被改名、被删掉的文件也能打开 */
struct fd_name {
    char s[16];
};

static struct fd_name fd_name(int fd)
{
    struct fd_name n;

    snprintf(n.s, sizeof(n.s), "%d", fd);
    return n;
}

int hostdir_stat(struct hostdir *d, struct hostnode *n, struct stat *st)
{
    int r = result(fstatat(n->fd, "", st, AT_EMPTY_PATH));

    if (r < 0)
        return r;
    st->st_uid = st->st_uid == d->uid ? d->owner : HOSTDIR_NOBODY;
    st->st_gid = st->st_gid == d->gid ? d->owner : HOSTDIR_NOBODY;
    return 0;
}

uint32_t hostdir_rdev(const struct stat *st)
{
    const unsigned maj = major(st->st_rdev), min = minor(st->st_rdev);

    return (min & 0xff) | maj << 8 | (min & ~0xffu) << 12;
}

int hostdir_statfs(struct hostnode *n, struct statfs *st)
{
    return result(fstatfs(n->fd, st));
}

int hostdir_readlink(struct hostnode *n, char *buf, size_t size)
{
    ssize_t len;

    if (n->type != S_IFLNK)
        return -EINVAL;
    len = readlinkat(n->fd, "", buf, size);
    return len < 0 ? -errno : (int)len;
}

int hostdir_chmod(struct hostdir *d, struct hostnode *n, mode_t mode)
{
    if (n->type == S_IFLNK)
        return -EOPNOTSUPP;
    return result(fchmodat(d->proc_fd, fd_name(n->fd).s, mode & 07777, 0));
}

int hostdir_chown(struct hostdir *d, struct hostnode *n, uint32_t uid, uint32_t gid)
{
    const uint32_t keep = (uint32_t)-1;

    if ((uid != d->owner && uid != keep) || (gid != d->owner && gid != keep))
        return -EPERM;
    return result(fchownat(n->fd, "", uid == keep ? keep : d->uid, gid == keep ? keep : d->gid,
                           AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW));
}

int hostdir_utimens(struct hostnode *n, const struct timespec ts[2])
{
    return result(utimensat(n->fd, "", ts, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW));
}

int hostdir_open_fd(struct hostdir *d, struct hostnode *n, int flags)
{
    if (n->type == S_IFDIR)
        flags = O_RDONLY | O_DIRECTORY;
    else if (n->type == S_IFREG)
        flags &= O_ACCMODE | O_TRUNC | O_SYNC | O_DSYNC;
    else
        return n->type == S_IFLNK ? -ELOOP : -ENXIO;
    return take_fd(openat(d->proc_fd, fd_name(n->fd).s, flags | O_CLOEXEC));
}

int hostdir_truncate(struct hostdir *d, struct hostnode *n, uint64_t size)
{
    int fd, r;

    if (n->type != S_IFREG)
        return n->type == S_IFDIR ? -EISDIR : -EINVAL;
    if (size > INT64_MAX)
        return -EINVAL;
    fd = hostdir_open_fd(d, n, O_WRONLY);
    if (fd < 0)
        return fd;
    r = result(ftruncate(fd, (off_t)size));
    hostdir_close_fd(fd);
    return r;
}

/* ------------------------------------------------------------------ */
/* 新建、删除、改名                                                    */
/* ------------------------------------------------------------------ */

/* 新建一项之前的检查，并让 umask 不起作用：umask 由 guest 自己算过，host 再减一遍
 * 权限就不对了。umask 是整个进程共用的，改它会波及别的线程同时新建的文件，所以调用
 * 线程先脱离共用的 fs 属性（CLONE_FS），之后只影响自己，用完用 end_new 恢复 */
static int begin_new(const struct hostdir *d, const char *name, struct hostcred who,
                     mode_t *saved)
{
    static _Thread_local bool own_umask;
    int r = check_name(name);

    if (r < 0)
        return r;
    if ((who.uid != 0 && who.uid != d->owner) || (who.gid != 0 && who.gid != d->owner))
        return -EPERM;
    if (!own_umask) {
        r = result(unshare(CLONE_FS));
        if (r < 0)
            return r;
        own_umask = true;
    }
    *saved = umask(0);
    return 0;
}

static int end_new(int r, mode_t saved)
{
    r = result(r);
    umask(saved);
    return r;
}

/* 新建的普通文件的节点，由它的 fd 得到，而不是再查一次名字：名字可能已经被换掉 */
static int node_of_open_fd(struct hostdir *d, int fd, struct hostnode **out)
{
    int path_fd = take_fd(openat(d->proc_fd, fd_name(fd).s, O_PATH | O_CLOEXEC));

    return path_fd < 0 ? path_fd : node_from_fd(d, path_fd, out);
}

/* 打开已经存在的一项 */
static int open_existing(struct hostdir *d, struct hostnode *dir, const char *name, int flags,
                         struct hostnode **out)
{
    int fd, r = hostdir_lookup(d, dir, name, out);

    if (r < 0)
        return r;
    fd = (*out)->type == S_IFDIR ? -EISDIR : hostdir_open_fd(d, *out, flags);
    if (fd < 0)
        hostdir_put(d, *out);
    return fd;
}

int hostdir_create(struct hostdir *d, struct hostnode *dir, const char *name, int flags,
                   mode_t mode, struct hostcred who, struct hostnode **out)
{
    /* 总是带 O_EXCL：不带的话，这个名字下如果是 FIFO，open 会一直等对端 */
    int how = (flags & (O_ACCMODE | O_SYNC | O_DSYNC)) | O_CREAT | O_EXCL | O_CLOEXEC;
    mode_t saved;
    int r = begin_new(d, name, who, &saved), fd;

    if (r < 0)
        return r;
    fd = take_fd(openat(dir->fd, name, how, mode & 07777));
    umask(saved);
    if (fd == -EEXIST && !(flags & O_EXCL))
        return open_existing(d, dir, name, flags, out);
    if (fd < 0)
        return fd;
    r = node_of_open_fd(d, fd, out);
    if (r < 0) {
        hostdir_close_fd(fd);
        return r;
    }
    return fd;
}

int hostdir_mkdir(struct hostdir *d, struct hostnode *dir, const char *name, mode_t mode,
                  struct hostcred who, struct hostnode **out)
{
    mode_t saved;
    int r = begin_new(d, name, who, &saved);

    if (r == 0)
        r = end_new(mkdirat(dir->fd, name, mode & 07777), saved);
    return r < 0 ? r : hostdir_lookup(d, dir, name, out);
}

int hostdir_mknod(struct hostdir *d, struct hostnode *dir, const char *name, mode_t mode,
                  struct hostcred who, struct hostnode **out)
{
    mode_t saved;
    int r;

    if (!S_ISREG(mode) && !S_ISFIFO(mode) && !S_ISSOCK(mode))
        return -EPERM;
    r = begin_new(d, name, who, &saved);
    if (r == 0)
        r = end_new(mknodat(dir->fd, name, mode & (S_IFMT | 07777), 0), saved);
    return r < 0 ? r : hostdir_lookup(d, dir, name, out);
}

int hostdir_symlink(struct hostdir *d, struct hostnode *dir, const char *name,
                    const char *target, struct hostcred who, struct hostnode **out)
{
    mode_t saved;
    int r = begin_new(d, name, who, &saved);

    if (r == 0)
        r = end_new(symlinkat(target, dir->fd, name), saved);
    return r < 0 ? r : hostdir_lookup(d, dir, name, out);
}

int hostdir_link(struct hostdir *d, struct hostnode *n, struct hostnode *dir, const char *name)
{
    int r = check_name(name);

    if (r < 0)
        return r;
    /* 跟随的是 /proc/self/fd 里的链接，到节点本身为止；节点是符号链接时链接的就是它 */
    return result(linkat(d->proc_fd, fd_name(n->fd).s, dir->fd, name, AT_SYMLINK_FOLLOW));
}

int hostdir_unlink(struct hostnode *dir, const char *name, bool rmdir)
{
    int r = check_name(name);

    return r < 0 ? r : result(unlinkat(dir->fd, name, rmdir ? AT_REMOVEDIR : 0));
}

int hostdir_rename(struct hostnode *from, const char *name, struct hostnode *to,
                   const char *newname, unsigned flags)
{
    int r = check_name(name);

    if (r == 0)
        r = check_name(newname);
    if (r < 0)
        return r;
    if (flags & ~(unsigned)(RENAME_NOREPLACE | RENAME_EXCHANGE))
        return -EINVAL;
    return result(renameat2(from->fd, name, to->fd, newname, flags));
}
