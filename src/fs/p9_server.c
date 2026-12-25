/* src/fs/p9_server.c — 9P2000.L 协议的服务端，见 include/fs/p9_server.h */
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/magic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vmm.h"
#include "iov.h"
#include "fs/hostdir.h"
#include "fs/p9_server.h"

/* 请求的编号，回复是它加 1 */
enum {
    RLERROR = 7, TSTATFS = 8, TLOPEN = 12, TLCREATE = 14, TSYMLINK = 16, TMKNOD = 18,
    TREADLINK = 22, TGETATTR = 24, TSETATTR = 26, TREADDIR = 40, TFSYNC = 50, TLOCK = 52,
    TGETLOCK = 54, TLINK = 70, TMKDIR = 72, TRENAMEAT = 74, TUNLINKAT = 76, TVERSION = 100,
    TATTACH = 104, TFLUSH = 108, TWALK = 110, TREAD = 116, TWRITE = 118, TCLUNK = 120,
};

#define NOFID          0xffffffffu
#define NOUID          0xffffffffu      /* 客户端没有说是谁 */

#define QT_DIR         0x80
#define QT_SYMLINK     0x02
#define QID_LEN        13

/* Tlopen、Tlcreate 的标志，数值由协议规定 */
#define L_TRUNC        01000
#define L_APPEND       02000
#define L_EXCL         00200
#define L_DSYNC        010000
#define L_SYNC         04000000

#define SET_MODE       0x001
#define SET_UID        0x002
#define SET_GID        0x004
#define SET_SIZE       0x008
#define SET_ATIME      0x010
#define SET_MTIME      0x020
#define SET_ATIME_TO   0x080            /* 用请求里的时间，否则用当前时间 */
#define SET_MTIME_TO   0x100

#define GETATTR_BASIC  0x7ffull         /* mode 到 blocks，btime 等没有 */
#define AT_RMDIR       0x200
#define LOCK_UNLCK     2

#define HDR_LEN        7                /* size[4] type[1] tag[2] */
#define ERROR_LEN      (HDR_LEN + 4)
#define WRITE_FIXED    16               /* fid[4] offset[8] count[4]，后面是数据 */
#define MAX_WALK       16
/* 客户端的 virtio transport 用不到更大的，它限制一条消息的描述符数 */
#define MAX_MSIZE      (1u << 20)
#define MIN_MSIZE      4096             /* Linux 的客户端不接受更小的 */
#define MAX_FIDS       (1u << 20)

/* 数据之外最长的消息是带一个路径的 Tsymlink，最长的回复是 Rreadlink */
#define BODY_MAX       8192
#define REPLY_MAX      (PATH_MAX + 64)
#define DENTS_BUF      32768

/* ------------------------------------------------------------------ */
/* fid                                                                 */
/* ------------------------------------------------------------------ */

struct fid {
    struct fid      *next;      /* 哈希链 */
    uint32_t         id;
    uint32_t         uid;       /* Tattach 时的用户 */
    struct hostnode *h;
    int              fd;        /* -1 表示没有打开 */
    bool             writable;
    bool             append;    /* 由 host 决定写在哪里 */
};

struct request {
    const struct iovec *in, *out;
    int                 n_in, n_out;
    size_t              data_len;   /* Twrite 的数据长度 */
    size_t              room;       /* 回复头之后还能写多少 */
    /* 按 struct op 的格式串解析出来的参数，同一类的依次排 */
    uint64_t            n[12];
    char               *s[MAX_WALK];
    struct fid         *f[2];
    unsigned            nr_names;
    size_t              len;        /* 已经放进 reply 的 */
    bool                slow;
};

struct p9_server {
    struct hostdir dir;
    const char    *name;
    struct fid   **bucket;
    uint32_t       nr_buckets, nr_fids;
    uint32_t       msize;           /* 0：Tversion 之前 */
    uint8_t        body[BODY_MAX];
    uint8_t        reply[REPLY_MAX];
    char           dents[DENTS_BUF] __attribute__((aligned(8)));
    struct iovec   iov[IOV_MAX];
};

#define p9_guest_warn(s, fmt, ...) vmm_guest_warn("%s: " fmt, (s)->name, ##__VA_ARGS__)

static struct fid **fid_slot(struct p9_server *s, uint32_t id)
{
    struct fid **p = &s->bucket[id & (s->nr_buckets - 1)];

    while (*p && (*p)->id != id)
        p = &(*p)->next;
    return p;
}

/* 桶数翻倍。内存不够时保持原样，链变长但仍然正确 */
static void grow(struct p9_server *s)
{
    struct fid **old = s->bucket, *f, *next, **p;
    uint32_t i, nr = s->nr_buckets;

    p = calloc((size_t)nr * 2, sizeof(*p));
    if (!p)
        return;
    s->bucket = p;
    s->nr_buckets = nr * 2;
    for (i = 0; i < nr; i++) {
        for (f = old[i]; f; f = next) {
            next = f->next;
            f->next = NULL;
            *fid_slot(s, f->id) = f;
        }
    }
    free(old);
}

/* 让 id 指向 h。接管对 h 的引用，失败时也一样。id 不能在用 */
static int fid_add(struct p9_server *s, uint32_t id, uint32_t uid, struct hostnode *h)
{
    struct fid *f = NULL;

    if (s->nr_fids < MAX_FIDS)
        f = malloc(sizeof(*f));
    if (!f) {
        hostdir_put(&s->dir, h);
        return s->nr_fids < MAX_FIDS ? -ENOMEM : -ENFILE;
    }
    *f = (struct fid){ .id = id, .uid = uid, .h = h, .fd = -1 };
    if (s->nr_fids++ >= s->nr_buckets)
        grow(s);
    *fid_slot(s, id) = f;
    return 0;
}

/* 改指 h，接管对它的引用 */
static void fid_move(struct p9_server *s, struct fid *f, struct hostnode *h)
{
    hostdir_put(&s->dir, f->h);
    f->h = h;
}

static void fid_drop(struct p9_server *s, struct fid *f)
{
    struct fid **p = fid_slot(s, f->id);

    *p = f->next;
    s->nr_fids--;
    if (f->fd >= 0)
        hostdir_close_fd(f->fd);
    hostdir_put(&s->dir, f->h);
    free(f);
}

void p9_server_reset(struct p9_server *s)
{
    uint32_t i;

    for (i = 0; i < s->nr_buckets; i++)
        while (s->bucket[i])
            fid_drop(s, s->bucket[i]);
    s->msize = 0;
}

/* ------------------------------------------------------------------ */
/* 回复                                                                */
/* ------------------------------------------------------------------ */

/* 在 reply 里追加一个 bytes 字节的小端整数。固定长度的回复都远小于 REPLY_MAX */
static void put(struct p9_server *s, struct request *r, uint64_t v, unsigned bytes)
{
    v = htole64(v);
    memcpy(s->reply + r->len, &v, bytes);
    r->len += bytes;
}

static void put_str(struct p9_server *s, struct request *r, const char *str, size_t len)
{
    put(s, r, len, 2);
    memcpy(s->reply + r->len, str, len);
    r->len += len;
}

static uint8_t qid_type(mode_t type)
{
    return type == S_IFDIR ? QT_DIR : type == S_IFLNK ? QT_SYMLINK : 0;
}

/* 内容变了，version 就要变，而且不能是 0。大小也算进去，因为文件系统的时间戳有粒度，
 * 紧挨着的两次写可能得到同一个修改时间 */
static uint32_t qid_version(const struct stat *st)
{
    uint64_t t = (uint64_t)st->st_mtim.tv_sec * 1000000000ull + (uint64_t)st->st_mtim.tv_nsec;
    uint64_t v = (t ^ (uint64_t)st->st_size << 20) * 0x9e3779b97f4a7c15ull;

    return (uint32_t)(v >> 32) | 1;
}

static void put_qid(struct p9_server *s, struct request *r, const struct stat *st)
{
    put(s, r, qid_type(st->st_mode & S_IFMT), 1);
    put(s, r, qid_version(st), 4);
    put(s, r, st->st_ino, 8);
}

/* 回复 h 的 qid */
static int reply_qid(struct p9_server *s, struct request *r, struct hostnode *h)
{
    struct stat st;
    int ret = hostdir_stat(&s->dir, h, &st);

    if (ret == 0)
        put_qid(s, r, &st);
    return ret;
}

/* 新建的一项的 qid，放掉对它的引用。协议里新建和取得 fid 是两件事，客户端会再走过去 */
static int reply_new(struct p9_server *s, struct request *r, struct hostnode *h)
{
    int ret = reply_qid(s, r, h);

    hostdir_put(&s->dir, h);
    return ret;
}

/* fid 的用户在新建文件时的身份。access=any 挂载时客户端不说是谁，按 VMM 的用户算 */
static struct hostcred cred_of(const struct fid *f, uint64_t gid)
{
    return (struct hostcred){ f->uid == NOUID ? 0 : f->uid, (uint32_t)gid };
}

/* ------------------------------------------------------------------ */
/* 会话                                                                */
/* ------------------------------------------------------------------ */

/* msize version。它结束旧的会话，重新挂载也从这里开始 */
static int do_version(struct p9_server *s, struct request *r)
{
    const bool known = !strcmp(r->s[0], "9P2000.L");
    uint32_t msize = r->n[0] < MAX_MSIZE ? (uint32_t)r->n[0] : MAX_MSIZE;

    p9_server_reset(s);
    if (msize < MIN_MSIZE) {
        p9_guest_warn(s, "Tversion with msize %u, at least %u is needed", msize, MIN_MSIZE);
        return -EMSGSIZE;
    }
    if (known) {
        s->msize = msize;
        vmm_info("%s: mounted by the guest, 9P2000.L, msize %u", s->name, msize);
    } else {
        vmm_err("%s: the guest asks for 9P version \"%s\", only 9P2000.L is supported (mount "
                "with version=9p2000.L)", s->name, r->s[0]);
    }
    put(s, r, msize, 4);
    put_str(s, r, known ? "9P2000.L" : "unknown", known ? 8 : 7);
    return 0;
}

/* fid afid uname aname n_uname */
static int do_attach(struct p9_server *s, struct request *r)
{
    const uint32_t id = (uint32_t)r->n[0];
    int ret;

    if (r->n[1] != NOFID)
        return -EOPNOTSUPP;
    /* aname 选择同一个服务端导出的不同目录，这里只有一个。忽略它会让 guest 以为自己挂
     * 载的是别的目录 */
    if (r->s[1][0] && strcmp(r->s[1], "/")) {
        p9_guest_warn(s, "Tattach to aname \"%s\", there is only one tree", r->s[1]);
        return -ENOENT;
    }
    if (id == NOFID || *fid_slot(s, id))
        return -EINVAL;
    ret = fid_add(s, id, (uint32_t)r->n[2], hostdir_get(s->dir.root));
    return ret < 0 ? ret : reply_qid(s, r, s->dir.root);
}

/* 请求是同步执行的，它要取消的那一个已经回复了 */
static int do_flush(struct p9_server *s, struct request *r)
{
    return 0;
}

/* fid newfid 名字...。走不完时，第一级就失败的报错，否则回复走通的那几级，newfid 不生
 * 效。0 级是复制一个 fid */
static int do_walk(struct p9_server *s, struct request *r)
{
    struct hostnode *h = hostdir_get(r->f[0]->h), *next;
    const uint32_t id = (uint32_t)r->n[0];
    struct stat st;
    unsigned i;
    int ret = 0;

    if (r->room < 2 + r->nr_names * QID_LEN)
        ret = -EMSGSIZE;
    else if (r->f[0]->fd >= 0 || id == NOFID || (id != r->f[0]->id && *fid_slot(s, id)))
        ret = -EINVAL;
    put(s, r, 0, 2);
    for (i = 0; ret == 0 && i < r->nr_names; i++) {
        ret = hostdir_lookup(&s->dir, h, r->s[i], &next);
        if (ret == -EINVAL)
            p9_guest_warn(s, "Twalk to \"%s\" refused", r->s[i]);
        if (ret < 0)
            break;
        hostdir_put(&s->dir, h);
        h = next;
        ret = hostdir_stat(&s->dir, h, &st);
        if (ret == 0)
            put_qid(s, r, &st);
    }
    s->reply[HDR_LEN] = (uint8_t)i;
    if (ret < 0) {
        hostdir_put(&s->dir, h);
        return i ? 0 : ret;
    }
    if (id != r->f[0]->id)
        return fid_add(s, id, r->f[0]->uid, h);
    fid_move(s, r->f[0], h);
    return 0;
}

static int do_clunk(struct p9_server *s, struct request *r)
{
    fid_drop(s, r->f[0]);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 属性                                                                */
/* ------------------------------------------------------------------ */

/* fid mask。总是给出全部基本属性，mask 是提示 */
static int do_getattr(struct p9_server *s, struct request *r)
{
    struct stat st;
    int i, ret = hostdir_stat(&s->dir, r->f[0]->h, &st);

    if (ret < 0)
        return ret;
    put(s, r, GETATTR_BASIC, 8);
    put_qid(s, r, &st);
    put(s, r, st.st_mode, 4);
    put(s, r, st.st_uid, 4);
    put(s, r, st.st_gid, 4);
    put(s, r, st.st_nlink, 8);
    put(s, r, hostdir_rdev(&st), 8);
    put(s, r, (uint64_t)st.st_size, 8);
    put(s, r, (uint64_t)st.st_blksize, 8);
    put(s, r, (uint64_t)st.st_blocks, 8);
    put(s, r, (uint64_t)st.st_atim.tv_sec, 8);
    put(s, r, (uint64_t)st.st_atim.tv_nsec, 8);
    put(s, r, (uint64_t)st.st_mtim.tv_sec, 8);
    put(s, r, (uint64_t)st.st_mtim.tv_nsec, 8);
    put(s, r, (uint64_t)st.st_ctim.tv_sec, 8);
    put(s, r, (uint64_t)st.st_ctim.tv_nsec, 8);
    for (i = 0; i < 4; i++)     /* btime、gen、data_version，mask 里没有它们 */
        put(s, r, 0, 8);
    return 0;
}

static struct timespec set_time(uint64_t valid, uint64_t set, uint64_t to, const uint64_t *t)
{
    if (!(valid & set))
        return (struct timespec){ .tv_nsec = UTIME_OMIT };
    if (!(valid & to))
        return (struct timespec){ .tv_nsec = UTIME_NOW };
    /* UTIME_NOW 和 UTIME_OMIT 也是 tv_nsec 的取值，不能由 guest 的数字碰上 */
    return (struct timespec){ (time_t)t[0], t[1] < 1000000000 ? (long)t[1] : -1 };
}

/* fid valid mode uid gid size atime[2] mtime[2] */
static int do_setattr(struct p9_server *s, struct request *r)
{
    const uint64_t valid = r->n[0], *t = r->n + 5;
    struct fid *f = r->f[0];
    struct timespec ts[2];
    int ret = 0;

    /* 属主在权限之前：chown 会清掉 setuid 位，同一个请求里要求的权限以后者为准 */
    if (valid & (SET_UID | SET_GID))
        ret = hostdir_chown(&s->dir, f->h, valid & SET_UID ? (uint32_t)r->n[2] : (uint32_t)-1,
                            valid & SET_GID ? (uint32_t)r->n[3] : (uint32_t)-1);
    if (ret == 0 && (valid & SET_MODE))
        ret = hostdir_chmod(&s->dir, f->h, (mode_t)r->n[1]);
    /* 打开着就用那个 fd，因为用只读权限新建并打开着的文件，只有它能写 */
    if (ret == 0 && (valid & SET_SIZE))
        ret = !f->writable ? hostdir_truncate(&s->dir, f->h, r->n[4]) :
              ftruncate(f->fd, (off_t)r->n[4]) < 0 ? -errno : 0;
    /* 时间在大小之后，改大小会更新修改时间 */
    if (ret == 0 && (valid & (SET_ATIME | SET_MTIME))) {
        ts[0] = set_time(valid, SET_ATIME, SET_ATIME_TO, t);
        ts[1] = set_time(valid, SET_MTIME, SET_MTIME_TO, t + 2);
        ret = hostdir_utimens(f->h, ts);
    }
    return ret;
}

static int do_statfs(struct p9_server *s, struct request *r)
{
    struct statfs st;
    int ret = hostdir_statfs(r->f[0]->h, &st);

    if (ret < 0)
        return ret;
    put(s, r, V9FS_MAGIC, 4);
    put(s, r, (uint64_t)st.f_bsize, 4);
    put(s, r, st.f_blocks, 8);
    put(s, r, st.f_bfree, 8);
    put(s, r, st.f_bavail, 8);
    put(s, r, st.f_files, 8);
    put(s, r, st.f_ffree, 8);
    put(s, r, 0, 8);
    put(s, r, (uint64_t)st.f_namelen, 4);
    return 0;
}

static int do_readlink(struct p9_server *s, struct request *r)
{
    char target[PATH_MAX];
    int len = hostdir_readlink(r->f[0]->h, target, sizeof(target));

    if (len < 0)
        return len;
    if ((size_t)len + 2 > r->room)
        return -ENAMETOOLONG;
    put_str(s, r, target, (size_t)len);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 新建、删除、改名                                                    */
/* ------------------------------------------------------------------ */

/* dfid name mode major minor gid */
static int do_mknod(struct p9_server *s, struct request *r)
{
    struct hostnode *h;
    int ret = hostdir_mknod(&s->dir, r->f[0]->h, r->s[0], (mode_t)r->n[0],
                            cred_of(r->f[0], r->n[3]), &h);

    return ret < 0 ? ret : reply_new(s, r, h);
}

/* dfid name mode gid */
static int do_mkdir(struct p9_server *s, struct request *r)
{
    struct hostnode *h;
    int ret = hostdir_mkdir(&s->dir, r->f[0]->h, r->s[0], (mode_t)r->n[0],
                            cred_of(r->f[0], r->n[1]), &h);

    return ret < 0 ? ret : reply_new(s, r, h);
}

/* dfid name target gid */
static int do_symlink(struct p9_server *s, struct request *r)
{
    struct hostnode *h;
    int ret = hostdir_symlink(&s->dir, r->f[0]->h, r->s[0], r->s[1],
                              cred_of(r->f[0], r->n[0]), &h);

    return ret < 0 ? ret : reply_new(s, r, h);
}

/* dfid fid name */
static int do_link(struct p9_server *s, struct request *r)
{
    return hostdir_link(&s->dir, r->f[1]->h, r->f[0]->h, r->s[0]);
}

/* dfid name flags */
static int do_unlinkat(struct p9_server *s, struct request *r)
{
    if (r->n[0] & ~(uint64_t)AT_RMDIR)
        return -EINVAL;
    return hostdir_unlink(r->f[0]->h, r->s[0], r->n[0] & AT_RMDIR);
}

/* olddfid oldname newdfid newname */
static int do_renameat(struct p9_server *s, struct request *r)
{
    return hostdir_rename(r->f[0]->h, r->s[0], r->f[1]->h, r->s[1], 0);
}

/* ------------------------------------------------------------------ */
/* 文件                                                                */
/* ------------------------------------------------------------------ */

static int open_flags(uint64_t f)
{
    return (int)(f & O_ACCMODE) | (f & L_TRUNC ? O_TRUNC : 0) | (f & L_EXCL ? O_EXCL : 0) |
           (f & L_SYNC ? O_SYNC : f & L_DSYNC ? O_DSYNC : 0);
}

/* f 从此代表打开的 fd，回复 qid 和 iounit。iounit 为 0 时客户端按 msize 决定一次读写多
 * 少 */
static int opened(struct p9_server *s, struct request *r, struct fid *f, int fd, uint64_t flags)
{
    f->fd       = fd;
    f->writable = (flags & O_ACCMODE) != O_RDONLY && f->h->type == S_IFREG;
    f->append   = (flags & L_APPEND) && (flags & O_ACCMODE) == O_WRONLY;
    put(s, r, 0, 4);
    return 0;
}

/* fid flags */
static int do_lopen(struct p9_server *s, struct request *r)
{
    struct fid *f = r->f[0];
    int fd, ret;

    if (f->fd >= 0)
        return -EINVAL;
    if (f->h->type == S_IFDIR && (r->n[0] & (O_ACCMODE | L_TRUNC)))
        return -EISDIR;
    fd = hostdir_open_fd(&s->dir, f->h, open_flags(r->n[0]));
    if (fd < 0)
        return fd;
    ret = reply_qid(s, r, f->h);
    if (ret < 0) {
        hostdir_close_fd(fd);
        return ret;
    }
    return opened(s, r, f, fd, r->n[0]);
}

/* dfid name flags mode gid。成功之后 dfid 不再指向目录，而是新建并打开的文件 */
static int do_lcreate(struct p9_server *s, struct request *r)
{
    struct fid *f = r->f[0];
    struct hostnode *h;
    int fd, ret;

    if (f->fd >= 0)
        return -EINVAL;
    fd = hostdir_create(&s->dir, f->h, r->s[0], open_flags(r->n[0]), (mode_t)r->n[1],
                        cred_of(f, r->n[2]), &h);
    if (fd < 0)
        return fd;
    ret = reply_qid(s, r, h);
    if (ret < 0) {
        hostdir_close_fd(fd);
        hostdir_put(&s->dir, h);
        return ret;
    }
    fid_move(s, f, h);
    return opened(s, r, f, fd, r->n[0]);
}

/* fid offset count。数据直接读进 guest 的 buffer，跟在 count[4] 之后 */
static int do_read(struct p9_server *s, struct request *r)
{
    size_t count = r->n[1] < r->room - 4 ? r->n[1] : r->room - 4;
    ssize_t n;
    int cnt;

    if (r->f[0]->fd < 0)
        return -EBADF;
    cnt = iov_slice(s->iov, r->out, r->n_out, HDR_LEN + 4, count);
    n = preadv(r->f[0]->fd, s->iov, cnt, (off_t)r->n[0]);
    if (n < 0)
        return -errno;
    put(s, r, (uint64_t)n, 4);
    return (int)n;
}

/* fid offset count，后面是数据 */
static int do_write(struct p9_server *s, struct request *r)
{
    const struct fid *f = r->f[0];
    ssize_t n;
    int cnt;

    if (f->fd < 0)
        return -EBADF;
    if (r->n[1] != r->data_len) {
        p9_guest_warn(s, "Twrite of %llu bytes carries %zu bytes", (unsigned long long)r->n[1],
                      r->data_len);
        return -EINVAL;
    }
    cnt = iov_slice(s->iov, r->in, r->n_in, HDR_LEN + WRITE_FIXED, r->data_len);
    n = pwritev2(f->fd, s->iov, cnt, (off_t)r->n[0], f->append ? RWF_APPEND : 0);
    if (n < 0)
        return -errno;
    put(s, r, (uint64_t)n, 4);
    return 0;
}

/* fid datasync */
static int do_fsync(struct p9_server *s, struct request *r)
{
    int fd = r->f[0]->fd;

    if (fd < 0)
        return -EBADF;
    r->slow = true;
    return (r->n[0] ? fdatasync(fd) : fsync(fd)) < 0 ? -errno : 0;
}

/* fid type flags start length proc_id client_id */
static int do_lock(struct p9_server *s, struct request *r)
{
    put(s, r, 0, 1);            /* P9_LOCK_SUCCESS */
    return 0;
}

/* fid type start length proc_id client_id：没有冲突的锁，其余的原样送回 */
static int do_getlock(struct p9_server *s, struct request *r)
{
    size_t len = strlen(r->s[0]);

    if (1 + 8 + 8 + 4 + 2 + len > r->room || len > PATH_MAX)
        return -EINVAL;
    put(s, r, LOCK_UNLCK, 1);
    put(s, r, r->n[1], 8);
    put(s, r, r->n[2], 8);
    put(s, r, r->n[3], 4);
    put_str(s, r, r->s[0], len);
    return 0;
}

/* fid offset count。一项是 qid[13] offset[8] type[1] name[s]，offset 是下一项的位置。客户
 * 端只用 qid 里的 inode 号，为 version 逐个 stat 不值得，填 0 */
static int do_readdir(struct p9_server *s, struct request *r)
{
    size_t room = r->n[1] < r->room - 4 ? r->n[1] : r->room - 4, done = 0, len, nlen;
    const size_t at = HDR_LEN + 4;
    const struct dirent64 *de;
    struct fid *f = r->f[0];
    ssize_t got = 0, pos = 0;

    if (f->fd < 0 || f->h->type != S_IFDIR)
        return -EBADF;
    if (lseek(f->fd, (off_t)r->n[0], SEEK_SET) < 0)
        return -errno;
    for (;; pos += de->d_reclen) {
        if (pos == got) {
            got = getdents64(f->fd, s->dents, sizeof(s->dents));
            pos = 0;
        }
        if (got <= 0)
            break;
        de = (const struct dirent64 *)(s->dents + pos);
        nlen = strlen(de->d_name);
        len = QID_LEN + 8 + 1 + 2 + nlen;
        if (len > room - done)
            break;
        r->len = HDR_LEN;
        put(s, r, qid_type(DTTOIF(de->d_type)), 1);
        put(s, r, 0, 4);
        put(s, r, de->d_ino, 8);
        put(s, r, (uint64_t)de->d_off, 8);
        put(s, r, de->d_type, 1);
        put_str(s, r, de->d_name, nlen);
        iov_write(r->out, r->n_out, at + done, s->reply + HDR_LEN, len);
        done += len;
    }
    if (got < 0 && done == 0)
        return -errno;
    if (got > 0 && done == 0)
        return -EINVAL;         /* 连一项都放不下；回复 0 字节的意思是读完了 */
    r->len = HDR_LEN;
    put(s, r, done, 4);
    return (int)done;
}

/* ------------------------------------------------------------------ */
/* 分发                                                                */
/* ------------------------------------------------------------------ */

/* 执行之前按这张表检查完请求的形状和回复的空间，处理函数可以放心使用参数，也不会在改
 * 动了文件之后才发现回复放不下。
 *
 * fmt 逐个说明参数：b、w、d、q 是 1、2、4、8 字节的整数，依次进 n[]；f 是一个必须存在
 * 的 fid，进 f[]；s 是字符串，进 s[]；W 是 Twalk 的个数加名字。
 *
 * fn 把回复的正文放进 reply，返回它之后还有多少字节已经直接写进了 guest，或 -errno */
struct op {
    int       (*fn)(struct p9_server *s, struct request *r);
    const char *fmt;
    uint16_t    reply_len;      /* 长度可变的写最短的，其余由 fn 检查 */
};

static const struct op ops[] = {
    [TSTATFS]   = { do_statfs,   "f",           60 },
    [TLOPEN]    = { do_lopen,    "fd",          QID_LEN + 4 },
    [TLCREATE]  = { do_lcreate,  "fsddd",       QID_LEN + 4 },
    [TSYMLINK]  = { do_symlink,  "fssd",        QID_LEN },
    [TMKNOD]    = { do_mknod,    "fsdddd",      QID_LEN },
    [TREADLINK] = { do_readlink, "f",           2 },
    [TGETATTR]  = { do_getattr,  "fq",          153 },
    [TSETATTR]  = { do_setattr,  "fddddqqqqq",  0 },
    [TREADDIR]  = { do_readdir,  "fqd",         4 },
    [TFSYNC]    = { do_fsync,    "fd",          0 },
    [TLOCK]     = { do_lock,     "fbdqqds",     1 },
    [TGETLOCK]  = { do_getlock,  "fbqqds",      1 },
    [TLINK]     = { do_link,     "ffs",         0 },
    [TMKDIR]    = { do_mkdir,    "fsdd",        QID_LEN },
    [TRENAMEAT] = { do_renameat, "fsfs",        0 },
    [TUNLINKAT] = { do_unlinkat, "fsd",         0 },
    [TVERSION]  = { do_version,  "ds",          4 + 2 + 8 },
    [TATTACH]   = { do_attach,   "ddssd",       QID_LEN },
    [TFLUSH]    = { do_flush,    "w",           0 },
    [TWALK]     = { do_walk,     "fdW",         2 },
    [TREAD]     = { do_read,     "fqd",         4 },
    [TWRITE]    = { do_write,    "fqd",         4 },
    [TCLUNK]    = { do_clunk,    "f",           0 },
};

/* 请求正文里还没解析的部分 */
struct cursor {
    uint8_t *p;
    size_t   left;
};

static bool take(struct cursor *c, unsigned bytes, uint64_t *v)
{
    uint64_t le = 0;

    if (c->left < bytes)
        return false;
    memcpy(&le, c->p, bytes);
    *v = le64toh(le);
    c->p += bytes;
    c->left -= bytes;
    return true;
}

/* 字符串是 len[2] 加内容，没有结尾的 0。把内容往前挪一个字节，占掉长度字段的一半，后面
 * 就有地方放 0，不会盖住下一个参数。内容里有 0 的不要：那样检查过的和用到的不是同一个
 * 名字 */
static bool take_str(struct cursor *c, char **out)
{
    uint64_t len;

    if (!take(c, 2, &len) || c->left < len || memchr(c->p, 0, len))
        return false;
    *out = (char *)c->p - 1;
    memmove(*out, c->p, len);
    (*out)[len] = 0;
    c->p += len;
    c->left -= len;
    return true;
}

static bool take_names(struct cursor *c, struct request *r)
{
    uint64_t nr;
    unsigned i;

    if (!take(c, 2, &nr) || nr > MAX_WALK)
        return false;
    for (i = 0; i < nr; i++)
        if (!take_str(c, &r->s[i]))
            return false;
    r->nr_names = (unsigned)nr;
    return true;
}

/* 按 fmt 解析正文，成功返回 0 */
static int parse(struct p9_server *s, struct request *r, const char *fmt, size_t len)
{
    struct cursor c = { s->body, len };
    unsigned nn = 0, ns = 0, nf = 0;
    uint64_t id;
    bool ok = true;

    for (; ok && *fmt; fmt++) {
        switch (*fmt) {
        case 'b': ok = take(&c, 1, &r->n[nn++]); break;
        case 'w': ok = take(&c, 2, &r->n[nn++]); break;
        case 'd': ok = take(&c, 4, &r->n[nn++]); break;
        case 'q': ok = take(&c, 8, &r->n[nn++]); break;
        case 's': ok = take_str(&c, &r->s[ns++]); break;
        case 'W': ok = take_names(&c, r); break;
        case 'f':
            ok = take(&c, 4, &id);
            if (ok && !(r->f[nf++] = *fid_slot(s, (uint32_t)id)))
                return -EBADF;
            break;
        }
    }
    return ok && c.left == 0 ? 0 : -EINVAL;
}

static int execute(struct p9_server *s, struct request *r, uint8_t type, size_t len)
{
    const struct op *op = type < sizeof(ops) / sizeof(ops[0]) ? &ops[type] : NULL;
    size_t fixed = len;
    int ret;

    /* 客户端对其中几种有替代的办法，靠这个错误码决定要不要用 */
    if (!op || !op->fn)
        return -EOPNOTSUPP;
    if (!s->msize && type != TVERSION)
        return -EIO;
    if (type == TWRITE && len > WRITE_FIXED) {
        fixed = WRITE_FIXED;
        r->data_len = len - fixed;
    }
    if (fixed > sizeof(s->body) || r->room < op->reply_len) {
        p9_guest_warn(s, "message type %u: %zu bytes, %zu for the reply, need %u", type, len,
                      r->room, op->reply_len);
        return -EMSGSIZE;
    }
    iov_read(r->in, r->n_in, HDR_LEN, s->body, fixed);
    ret = parse(s, r, op->fmt, fixed);
    if (ret == -EINVAL)
        p9_guest_warn(s, "message type %u: malformed body of %zu bytes", type, len);
    return ret < 0 ? ret : op->fn(s, r);
}

int p9_server_handle(struct p9_server *s, const struct iovec *in, int n_in,
                     const struct iovec *out, int n_out, bool *slow)
{
    size_t in_len = iov_len(in, n_in), room = iov_len(out, n_out);
    struct request r = { .in = in, .n_in = n_in, .out = out, .n_out = n_out, .len = HDR_LEN };
    uint8_t hdr[HDR_LEN];
    uint32_t size;
    int ret;

    if (iov_read(in, n_in, 0, hdr, HDR_LEN) != HDR_LEN || room < ERROR_LEN)
        return -1;
    if (s->msize && room > s->msize)
        room = s->msize;
    r.room = room - HDR_LEN;
    memcpy(&size, hdr, 4);
    size = le32toh(size);
    if (size != in_len) {
        p9_guest_warn(s, "message type %u: header says %u bytes, the buffers hold %zu", hdr[4],
                      size, in_len);
        ret = -EINVAL;
    } else {
        ret = execute(s, &r, hdr[4], in_len - HDR_LEN);
    }
    *slow = r.slow;
    if (ret < 0) {
        r.len = HDR_LEN;
        put(s, &r, (uint64_t)-ret, 4);
    }
    size = (uint32_t)r.len + (ret > 0 ? (uint32_t)ret : 0);
    s->reply[0] = (uint8_t)size;
    s->reply[1] = (uint8_t)(size >> 8);
    s->reply[2] = (uint8_t)(size >> 16);
    s->reply[3] = (uint8_t)(size >> 24);
    s->reply[4] = ret < 0 ? RLERROR : (uint8_t)(hdr[4] + 1);
    memcpy(s->reply + 5, hdr + 5, 2);
    iov_write(out, n_out, 0, s->reply, r.len);
    return (int)size;
}

struct p9_server *p9_server_new(const char *path, uint32_t owner, const char *name)
{
    struct p9_server *s = calloc(1, sizeof(*s));

    if (s) {
        s->name = name;
        s->nr_buckets = 64;
        s->bucket = calloc(s->nr_buckets, sizeof(s->bucket[0]));
    }
    if (!s || !s->bucket) {
        vmm_err("%s: out of memory", name);
        free(s);
        return NULL;
    }
    if (hostdir_open(&s->dir, path, owner, name) != VMM_OK) {
        free(s->bucket);
        free(s);
        return NULL;
    }
    return s;
}

void p9_server_free(struct p9_server *s)
{
    p9_server_reset(s);
    hostdir_close(&s->dir);
    free(s->bucket);
    free(s);
}
