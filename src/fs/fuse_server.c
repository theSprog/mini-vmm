/* src/fs/fuse_server.c — FUSE 协议的服务端，见 include/fs/fuse_server.h */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/fuse.h>
#include <sys/sysmacros.h>

#include "vmm.h"
#include "iov.h"
#include "fs/fuse_server.h"
#include "fs/hostdir.h"

/* 报给客户端的次版本，它决定双方用哪一版结构体。7.31 是 virtio-fs 进入 Linux 的版
 * 本，这里用到的都已经有了；更老的客户端没有 virtio-fs */
#define SERVER_MINOR   31

/* 协议里结构体的长度。不用 sizeof：结构体随协议版本在末尾加字段，编译机的头文件可能
 * 比 guest 的新，回复比客户端准备的缓冲区长就放不下 */
#define IN_HDR_LEN     40
#define OUT_HDR_LEN    16
#define INIT_IN_LEN    16
#define INIT_OUT_LEN   64
#define ENTRY_OUT_LEN  128
#define ATTR_OUT_LEN   104
#define OPEN_OUT_LEN   16
#define STATFS_OUT_LEN 80
#define WRITE_IN_LEN   40

/* WRITE 的数据和 BATCH_FORGET 的列表直接从 guest 内存取，其余请求的正文整个拷出来，
 * 最长的是带两个 PATH_MAX 名字的改名 */
#define BODY_MAX       16384

#define VALID_SECONDS  1
/* 一次 COPY_FILE_RANGE 最多复制这么多，客户端会接着发剩下的 */
#define COPY_MAX       (16u << 20)
#define DENTS_BUF      32768

/* ------------------------------------------------------------------ */
/* 编号表：发给客户端的编号 → 对象                                     */
/* ------------------------------------------------------------------ */

/* 编号是 代次 << 32 | (下标 + 1)，第一个编号因此是 1 */
struct id_slot {
    void    *obj;       /* NULL 表示空闲 */
    uint32_t gen;
    uint32_t next_free;
};

struct id_table {
    struct id_slot *slot;
    uint32_t        nr, cap;
    uint32_t        free;       /* 空闲链的头，等于 nr 时没有空闲的 */
};

static uint64_t id_add(struct id_table *t, void *obj)
{
    uint32_t i = t->free, cap = t->cap ? t->cap * 2 : 64;
    struct id_slot *p;

    if (i == t->nr) {
        if (t->nr == t->cap) {
            p = realloc(t->slot, cap * sizeof(*p));
            if (!p)
                return 0;
            t->slot = p;
            t->cap  = cap;
        }
        t->slot[t->nr] = (struct id_slot){ .next_free = t->nr + 1 };
        t->nr++;
    }
    t->free = t->slot[i].next_free;
    t->slot[i].obj = obj;
    return (uint64_t)t->slot[i].gen << 32 | (i + 1);
}

static void *id_get(const struct id_table *t, uint64_t id)
{
    uint32_t i = (uint32_t)id - 1;

    return i < t->nr && t->slot[i].gen == id >> 32 ? t->slot[i].obj : NULL;
}

/* id 必须有效 */
static void id_del(struct id_table *t, uint64_t id)
{
    uint32_t i = (uint32_t)id - 1;

    t->slot[i].obj = NULL;
    t->slot[i].gen++;
    t->slot[i].next_free = t->free;
    t->free = i;
}

/* ------------------------------------------------------------------ */
/* 服务端的状态                                                        */
/* ------------------------------------------------------------------ */

struct node {
    struct hostnode *h;         /* h->cookie 是本节点的 nodeid */
    uint64_t         nlookup;   /* 客户端持有的引用数；根不计 */
};

struct file {
    int  fd;
    bool dir;
};

struct request {
    struct fuse_in_header hdr;
    const struct iovec   *in, *out;
    int                   n_in, n_out;
    size_t                in_len;       /* 头之后的字节数 */
    size_t                out_len;      /* 回复头之后还能写多少 */
    const void           *arg;          /* 固定部分，长度见 struct op，已拷贝 */
    const char           *name[2];
    struct hostnode      *node;         /* hdr.nodeid */
    bool                  slow;
};

struct fuse_server {
    struct hostdir  dir;
    const char     *name;
    struct id_table nodes, files;
    bool            ready;              /* INIT 之后，DESTROY 之前 */
    uint64_t        body[BODY_MAX / 8 + 1];     /* 多出来的 8 字节总是 0 */
    char            dents[DENTS_BUF] __attribute__((aligned(8)));
    struct iovec    iov[IOV_MAX];
};

#define fs_guest_warn(s, fmt, ...) vmm_guest_warn("%s: " fmt, (s)->name, ##__VA_ARGS__)

static int put_reply(struct request *r, const void *src, size_t len)
{
    return (int)iov_write(r->out, r->n_out, OUT_HDR_LEN, src, len);
}

static struct hostcred cred_of(const struct request *r)
{
    return (struct hostcred){ r->hdr.uid, r->hdr.gid };
}

static struct hostnode *node_get(struct fuse_server *s, uint64_t id)
{
    struct node *n = id_get(&s->nodes, id);

    return n ? n->h : NULL;
}

static void node_drop(struct fuse_server *s, struct node *n)
{
    id_del(&s->nodes, n->h->cookie);
    n->h->cookie = 0;
    hostdir_put(&s->dir, n->h);
    free(n);
}

/* 客户端要多得到一次 h 的引用。接管调用方对 h 的引用，失败时也一样 */
static int node_ref(struct fuse_server *s, struct hostnode *h)
{
    struct node *n;

    if (h->cookie) {
        n = id_get(&s->nodes, h->cookie);
        n->nlookup++;
        hostdir_put(&s->dir, h);
        return 0;
    }
    n = calloc(1, sizeof(*n));
    if (n)
        h->cookie = id_add(&s->nodes, n);
    if (!h->cookie) {
        free(n);
        hostdir_put(&s->dir, h);
        return -ENOMEM;
    }
    n->h = h;
    n->nlookup = 1;
    return 0;
}

static struct file *file_get(struct fuse_server *s, uint64_t fh)
{
    return id_get(&s->files, fh);
}

/* 登记一个打开的 fd，填好 fuse_open_out。失败时关掉 fd */
static int file_add(struct fuse_server *s, int fd, bool dir, struct fuse_open_out *out)
{
    struct file *f = calloc(1, sizeof(*f));

    memset(out, 0, sizeof(*out));
    if (f) {
        *f = (struct file){ .fd = fd, .dir = dir };
        out->fh = id_add(&s->files, f);
    }
    if (out->fh)
        return 0;
    free(f);
    hostdir_close_fd(fd);
    return -ENOMEM;
}

static void file_drop(struct fuse_server *s, uint64_t fh)
{
    struct file *f = file_get(s, fh);

    id_del(&s->files, fh);
    hostdir_close_fd(f->fd);
    free(f);
}

/* ------------------------------------------------------------------ */
/* 属性和目录项                                                        */
/* ------------------------------------------------------------------ */

static void fill_attr(struct fuse_attr *a, const struct stat *st)
{
    unsigned maj = major(st->st_rdev), min = minor(st->st_rdev);

    *a = (struct fuse_attr){
        .ino       = st->st_ino,
        .size      = (uint64_t)st->st_size,
        .blocks    = (uint64_t)st->st_blocks,
        .atime     = (uint64_t)st->st_atim.tv_sec,
        .mtime     = (uint64_t)st->st_mtim.tv_sec,
        .ctime     = (uint64_t)st->st_ctim.tv_sec,
        .atimensec = (uint32_t)st->st_atim.tv_nsec,
        .mtimensec = (uint32_t)st->st_mtim.tv_nsec,
        .ctimensec = (uint32_t)st->st_ctim.tv_nsec,
        .mode      = st->st_mode,
        .nlink     = (uint32_t)st->st_nlink,
        .uid       = st->st_uid,
        .gid       = st->st_gid,
        /* 内核自己的 dev_t 编码，和 glibc 的不同 */
        .rdev      = (min & 0xff) | maj << 8 | (min & ~0xffu) << 12,
        .blksize   = (uint32_t)st->st_blksize,
    };
}

/* 把 h 作为一个目录项交给客户端。接管对 h 的引用，失败时也一样 */
static int fill_entry(struct fuse_server *s, struct hostnode *h, struct fuse_entry_out *e)
{
    struct stat st;
    int r = hostdir_stat(&s->dir, h, &st);

    if (r < 0) {
        hostdir_put(&s->dir, h);
        return r;
    }
    r = node_ref(s, h);
    if (r < 0)
        return r;
    *e = (struct fuse_entry_out){
        .nodeid = h->cookie, .entry_valid = VALID_SECONDS, .attr_valid = VALID_SECONDS,
    };
    fill_attr(&e->attr, &st);
    return 0;
}

static int reply_entry(struct fuse_server *s, struct request *r, struct hostnode *h)
{
    struct fuse_entry_out e;
    int ret = fill_entry(s, h, &e);

    return ret < 0 ? ret : put_reply(r, &e, ENTRY_OUT_LEN);
}

static int reply_attr(struct fuse_server *s, struct request *r)
{
    struct fuse_attr_out out = { .attr_valid = VALID_SECONDS };
    struct stat st;
    int ret = hostdir_stat(&s->dir, r->node, &st);

    if (ret < 0)
        return ret;
    fill_attr(&out.attr, &st);
    return put_reply(r, &out, ATTR_OUT_LEN);
}

static int do_lookup(struct fuse_server *s, struct request *r)
{
    struct hostnode *h;
    int ret = hostdir_lookup(&s->dir, r->node, r->name[0], &h);

    return ret < 0 ? ret : reply_entry(s, r, h);
}

static int do_getattr(struct fuse_server *s, struct request *r)
{
    return reply_attr(s, r);
}

/* 大小：客户端给了 fh 就用它，因为用只读权限新建并打开着的文件，只有这个 fd 能写 */
static int set_size(struct fuse_server *s, struct request *r, const struct fuse_setattr_in *a)
{
    struct file *f;

    if (!(a->valid & FATTR_FH))
        return hostdir_truncate(&s->dir, r->node, a->size);
    f = file_get(s, a->fh);
    if (!f)
        return -EBADF;
    return ftruncate(f->fd, (off_t)a->size) < 0 ? -errno : 0;
}

static struct timespec set_time(uint32_t valid, uint32_t set, uint32_t now, uint64_t sec,
                                uint32_t nsec)
{
    if (!(valid & set))
        return (struct timespec){ .tv_nsec = UTIME_OMIT };
    if (valid & now)
        return (struct timespec){ .tv_nsec = UTIME_NOW };
    return (struct timespec){ .tv_sec = (time_t)sec, .tv_nsec = nsec };
}

static int do_setattr(struct fuse_server *s, struct request *r)
{
    const struct fuse_setattr_in *a = r->arg;
    struct timespec ts[2];
    int ret = 0;

    /* 属主在权限之前：chown 会清掉 setuid 位，同一个请求里要求的权限以后者为准 */
    if (a->valid & (FATTR_UID | FATTR_GID))
        ret = hostdir_chown(&s->dir, r->node, a->valid & FATTR_UID ? a->uid : (uint32_t)-1,
                            a->valid & FATTR_GID ? a->gid : (uint32_t)-1);
    if (ret == 0 && (a->valid & FATTR_MODE))
        ret = hostdir_chmod(&s->dir, r->node, a->mode);
    if (ret == 0 && (a->valid & FATTR_SIZE))
        ret = set_size(s, r, a);
    /* 时间在大小之后，改大小会更新修改时间 */
    if (ret == 0 && (a->valid & (FATTR_ATIME | FATTR_MTIME))) {
        ts[0] = set_time(a->valid, FATTR_ATIME, FATTR_ATIME_NOW, a->atime, a->atimensec);
        ts[1] = set_time(a->valid, FATTR_MTIME, FATTR_MTIME_NOW, a->mtime, a->mtimensec);
        ret = hostdir_utimens(r->node, ts);
    }
    return ret < 0 ? ret : reply_attr(s, r);
}

static int do_readlink(struct fuse_server *s, struct request *r)
{
    char target[PATH_MAX];
    int len = hostdir_readlink(r->node, target, sizeof(target));

    if (len < 0)
        return len;
    return (size_t)len > r->out_len ? -ENAMETOOLONG : put_reply(r, target, (size_t)len);
}

static int do_statfs(struct fuse_server *s, struct request *r)
{
    struct fuse_statfs_out out = { 0 };
    struct statfs st;
    int ret = hostdir_statfs(r->node, &st);

    if (ret < 0)
        return ret;
    out.st.blocks  = st.f_blocks;
    out.st.bfree   = st.f_bfree;
    out.st.bavail  = st.f_bavail;
    out.st.files   = st.f_files;
    out.st.ffree   = st.f_ffree;
    out.st.bsize   = (uint32_t)st.f_bsize;
    out.st.namelen = (uint32_t)st.f_namelen;
    out.st.frsize  = (uint32_t)st.f_frsize;
    return put_reply(r, &out, STATFS_OUT_LEN);
}

/* ------------------------------------------------------------------ */
/* 新建、删除、改名                                                    */
/* ------------------------------------------------------------------ */

static int do_mknod(struct fuse_server *s, struct request *r)
{
    const struct fuse_mknod_in *a = r->arg;
    struct hostnode *h;
    int ret = hostdir_mknod(&s->dir, r->node, r->name[0], a->mode, cred_of(r), &h);

    return ret < 0 ? ret : reply_entry(s, r, h);
}

static int do_mkdir(struct fuse_server *s, struct request *r)
{
    const struct fuse_mkdir_in *a = r->arg;
    struct hostnode *h;
    int ret = hostdir_mkdir(&s->dir, r->node, r->name[0], a->mode, cred_of(r), &h);

    return ret < 0 ? ret : reply_entry(s, r, h);
}

/* 协议里第一个字符串是新的名字，第二个是链接的内容 */
static int do_symlink(struct fuse_server *s, struct request *r)
{
    struct hostnode *h;
    int ret = hostdir_symlink(&s->dir, r->node, r->name[0], r->name[1], cred_of(r), &h);

    return ret < 0 ? ret : reply_entry(s, r, h);
}

static int do_link(struct fuse_server *s, struct request *r)
{
    const struct fuse_link_in *a = r->arg;
    struct hostnode *h = node_get(s, a->oldnodeid);
    int ret = h ? hostdir_link(&s->dir, h, r->node, r->name[0]) : -ESTALE;

    if (ret < 0)
        return ret;
    return reply_entry(s, r, hostdir_get(h));
}

static int do_unlink(struct fuse_server *s, struct request *r)
{
    return hostdir_unlink(r->node, r->name[0], false);
}

static int do_rmdir(struct fuse_server *s, struct request *r)
{
    return hostdir_unlink(r->node, r->name[0], true);
}

static int do_rename_to(struct fuse_server *s, struct request *r, uint64_t newdir, unsigned flags)
{
    struct hostnode *to = node_get(s, newdir);

    return to ? hostdir_rename(r->node, r->name[0], to, r->name[1], flags) : -ESTALE;
}

static int do_rename(struct fuse_server *s, struct request *r)
{
    const struct fuse_rename_in *a = r->arg;

    return do_rename_to(s, r, a->newdir, 0);
}

static int do_rename2(struct fuse_server *s, struct request *r)
{
    const struct fuse_rename2_in *a = r->arg;

    return do_rename_to(s, r, a->newdir, a->flags);
}

/* ------------------------------------------------------------------ */
/* 文件                                                                */
/* ------------------------------------------------------------------ */

static int do_open(struct fuse_server *s, struct request *r)
{
    const struct fuse_open_in *a = r->arg;
    struct fuse_open_out out;
    int ret, fd;

    if (r->node->type == S_IFDIR)
        return -EISDIR;
    fd = hostdir_open_fd(&s->dir, r->node, (int)a->flags);
    if (fd < 0)
        return fd;
    ret = file_add(s, fd, false, &out);
    return ret < 0 ? ret : put_reply(r, &out, OPEN_OUT_LEN);
}

static int do_opendir(struct fuse_server *s, struct request *r)
{
    struct fuse_open_out out;
    int ret, fd;

    if (r->node->type != S_IFDIR)
        return -ENOTDIR;
    fd = hostdir_open_fd(&s->dir, r->node, O_RDONLY);
    if (fd < 0)
        return fd;
    ret = file_add(s, fd, true, &out);
    return ret < 0 ? ret : put_reply(r, &out, OPEN_OUT_LEN);
}

static int do_create(struct fuse_server *s, struct request *r)
{
    const struct fuse_create_in *a = r->arg;
    struct {
        struct fuse_entry_out e;
        struct fuse_open_out  o;
    } out;
    struct hostnode *h;
    int fd, ret;

    _Static_assert(offsetof(typeof(out), o) == ENTRY_OUT_LEN, "the two parts are adjacent");
    fd = hostdir_create(&s->dir, r->node, r->name[0], (int)a->flags, a->mode, cred_of(r), &h);
    if (fd < 0)
        return fd;
    ret = file_add(s, fd, false, &out.o);
    if (ret < 0) {
        hostdir_put(&s->dir, h);
        return ret;
    }
    ret = fill_entry(s, h, &out.e);
    if (ret < 0) {
        file_drop(s, out.o.fh);
        return ret;
    }
    return put_reply(r, &out, ENTRY_OUT_LEN + OPEN_OUT_LEN);
}

static int do_read(struct fuse_server *s, struct request *r)
{
    const struct fuse_read_in *a = r->arg;
    struct file *f = file_get(s, a->fh);
    size_t size = a->size < r->out_len ? a->size : r->out_len;
    ssize_t n;
    int cnt;

    if (!f)
        return -EBADF;
    cnt = iov_slice(s->iov, r->out, r->n_out, OUT_HDR_LEN,
                    size < FUSE_SERVER_MAX_IO ? size : FUSE_SERVER_MAX_IO);
    n = preadv(f->fd, s->iov, cnt, (off_t)a->offset);
    return n < 0 ? -errno : (int)n;
}

static int do_write(struct fuse_server *s, struct request *r)
{
    const struct fuse_write_in *a = r->arg;
    struct fuse_write_out out = { 0 };
    struct file *f = file_get(s, a->fh);
    int cnt, flags = 0;
    ssize_t n;

    if (!f)
        return -EBADF;
    if (a->size > FUSE_SERVER_MAX_IO || a->size > r->in_len - WRITE_IN_LEN) {
        fs_guest_warn(s, "WRITE of %u bytes carries %zu bytes", a->size,
                      r->in_len - WRITE_IN_LEN);
        return -EINVAL;
    }
    /* 追加由 host 决定位置，host 同时在写也不会互相覆盖。从 guest 页缓存写回的页
     * （WRITE_CACHE）有自己的位置，即使那个文件是以追加方式打开的 */
    if ((a->flags & O_APPEND) && !(a->write_flags & FUSE_WRITE_CACHE))
        flags = RWF_APPEND;
    cnt = iov_slice(s->iov, r->in, r->n_in, IN_HDR_LEN + WRITE_IN_LEN, a->size);
    n = pwritev2(f->fd, s->iov, cnt, (off_t)a->offset, flags);
    if (n < 0)
        return -errno;
    out.size = (uint32_t)n;
    return put_reply(r, &out, sizeof(out));
}

static int do_fsync(struct fuse_server *s, struct request *r)
{
    const struct fuse_fsync_in *a = r->arg;
    struct file *f = file_get(s, a->fh);

    if (!f)
        return -EBADF;
    r->slow = true;
    return (a->fsync_flags & FUSE_FSYNC_FDATASYNC ? fdatasync(f->fd) : fsync(f->fd)) < 0 ?
           -errno : 0;
}

/* close(2) 时客户端发来的，给延迟报错的文件系统一个机会；这里写请求当时就报错了 */
static int do_flush(struct fuse_server *s, struct request *r)
{
    const struct fuse_flush_in *a = r->arg;

    return file_get(s, a->fh) ? 0 : -EBADF;
}

static int do_release(struct fuse_server *s, struct request *r)
{
    const struct fuse_release_in *a = r->arg;

    if (!file_get(s, a->fh))
        return -EBADF;
    file_drop(s, a->fh);
    return 0;
}

static int do_lseek(struct fuse_server *s, struct request *r)
{
    const struct fuse_lseek_in *a = r->arg;
    struct fuse_lseek_out out;
    struct file *f = file_get(s, a->fh);
    off_t off;

    if (!f)
        return -EBADF;
    /* 其余的 whence 相对于客户端自己的文件位置，不会发过来 */
    if (a->whence != SEEK_DATA && a->whence != SEEK_HOLE)
        return -EINVAL;
    off = lseek(f->fd, (off_t)a->offset, (int)a->whence);
    if (off < 0)
        return -errno;
    out.offset = (uint64_t)off;
    return put_reply(r, &out, sizeof(out));
}

static int do_fallocate(struct fuse_server *s, struct request *r)
{
    const struct fuse_fallocate_in *a = r->arg;
    struct file *f = file_get(s, a->fh);

    if (!f)
        return -EBADF;
    r->slow = true;
    return fallocate(f->fd, (int)a->mode, (off_t)a->offset, (off_t)a->length) < 0 ? -errno : 0;
}

static int do_copy_file_range(struct fuse_server *s, struct request *r)
{
    const struct fuse_copy_file_range_in *a = r->arg;
    struct file *in = file_get(s, a->fh_in), *out = file_get(s, a->fh_out);
    off_t off_in = (off_t)a->off_in, off_out = (off_t)a->off_out;
    struct fuse_write_out reply = { 0 };
    ssize_t n;

    if (!in || !out)
        return -EBADF;
    r->slow = true;
    n = copy_file_range(in->fd, &off_in, out->fd, &off_out, a->len < COPY_MAX ? a->len : COPY_MAX,
                        (unsigned)a->flags);
    if (n < 0)
        return -errno;
    reply.size = (uint32_t)n;
    return put_reply(r, &reply, sizeof(reply));
}

/* ------------------------------------------------------------------ */
/* 读目录                                                              */
/* ------------------------------------------------------------------ */

/* 写一项，返回它占的字节数，放不下时返回 0。plus 时带上属性，省掉客户端随后对每一项
 * 的 LOOKUP */
static size_t put_dirent(struct fuse_server *s, struct request *r, size_t at,
                         const struct dirent64 *de, bool plus)
{
    struct {
        struct fuse_entry_out e;
        struct fuse_dirent    d;
    } rec = { 0 };
    size_t nlen = strlen(de->d_name), hdr = plus ? ENTRY_OUT_LEN + sizeof(rec.d) : sizeof(rec.d);
    size_t total = (hdr + nlen + 7) & ~(size_t)7;
    static const char pad[8];
    struct hostnode *h;

    _Static_assert(offsetof(typeof(rec), d) == ENTRY_OUT_LEN, "struct fuse_direntplus");
    if (total > r->out_len - at)
        return 0;
    /* nodeid 0 表示“没有带属性”，客户端也不会为它多记一次引用：列出来之后消失的、在
     * 另一个挂载点上的项都这样。"." 和 ".." 客户端规定不计引用，lookup 正好不接受它们 */
    if (plus && hostdir_lookup(&s->dir, r->node, de->d_name, &h) == 0 &&
        fill_entry(s, h, &rec.e) < 0)
        memset(&rec.e, 0, sizeof(rec.e));
    rec.d.ino     = de->d_ino;
    rec.d.off     = (uint64_t)de->d_off;
    rec.d.namelen = (uint32_t)nlen;
    rec.d.type    = de->d_type;
    at += OUT_HDR_LEN;
    iov_write(r->out, r->n_out, at, plus ? (void *)&rec : (void *)&rec.d, hdr);
    iov_write(r->out, r->n_out, at + hdr, de->d_name, nlen);
    iov_write(r->out, r->n_out, at + hdr + nlen, pad, total - hdr - nlen);
    return total;
}

static int read_dir(struct fuse_server *s, struct request *r, bool plus)
{
    const struct fuse_read_in *a = r->arg;
    struct file *f = file_get(s, a->fh);
    size_t done = 0, len;
    ssize_t got, pos;

    if (!f || !f->dir)
        return -EBADF;
    if (a->size < r->out_len)
        r->out_len = a->size;
    /* 位置由客户端每次给出，是上一次某一项的 off，不依赖 fd 上次停在哪里 */
    if (lseek(f->fd, (off_t)a->offset, SEEK_SET) < 0)
        return -errno;
    while ((got = getdents64(f->fd, s->dents, sizeof(s->dents))) > 0) {
        for (pos = 0; pos < got; pos += ((struct dirent64 *)(s->dents + pos))->d_reclen) {
            len = put_dirent(s, r, done, (struct dirent64 *)(s->dents + pos), plus);
            if (len == 0)
                return done ? (int)done : -EINVAL;
            done += len;
        }
    }
    return got < 0 && done == 0 ? -errno : (int)done;
}

static int do_readdir(struct fuse_server *s, struct request *r)
{
    return read_dir(s, r, false);
}

static int do_readdirplus(struct fuse_server *s, struct request *r)
{
    return read_dir(s, r, true);
}

/* ------------------------------------------------------------------ */
/* 会话                                                                */
/* ------------------------------------------------------------------ */

static void forget_one(struct fuse_server *s, uint64_t nodeid, uint64_t nlookup)
{
    struct node *n = id_get(&s->nodes, nodeid);

    if (nodeid == FUSE_ROOT_ID)
        return;
    if (!n || nlookup > n->nlookup) {
        fs_guest_warn(s, "FORGET drops %llu references of node %#llx, which has %llu",
                      (unsigned long long)nlookup, (unsigned long long)nodeid,
                      (unsigned long long)(n ? n->nlookup : 0));
        return;
    }
    n->nlookup -= nlookup;
    if (n->nlookup == 0)
        node_drop(s, n);
}

static int do_forget(struct fuse_server *s, struct request *r)
{
    const struct fuse_forget_in *a = r->arg;

    forget_one(s, r->hdr.nodeid, a->nlookup);
    return 0;
}

static int do_batch_forget(struct fuse_server *s, struct request *r)
{
    const struct fuse_batch_forget_in *a = r->arg;
    struct fuse_forget_one one;
    size_t off = IN_HDR_LEN + sizeof(*a);
    uint32_t i;

    for (i = 0; i < a->count; i++, off += sizeof(one)) {
        if (iov_read(r->in, r->n_in, off, &one, sizeof(one)) != sizeof(one))
            break;
        forget_one(s, one.nodeid, one.nlookup);
    }
    return 0;
}

static void drop_client_state(struct fuse_server *s)
{
    uint32_t i;

    for (i = 0; i < s->files.nr; i++)
        if (s->files.slot[i].obj)
            file_drop(s, (uint64_t)s->files.slot[i].gen << 32 | (i + 1));
    /* 0 号是根目录 */
    for (i = 1; i < s->nodes.nr; i++)
        if (s->nodes.slot[i].obj)
            node_drop(s, s->nodes.slot[i].obj);
    s->ready = false;
}

static int do_init(struct fuse_server *s, struct request *r)
{
    const struct fuse_init_in *a = r->arg;
    const uint32_t want = FUSE_ASYNC_READ | FUSE_ATOMIC_O_TRUNC | FUSE_BIG_WRITES |
                          FUSE_AUTO_INVAL_DATA | FUSE_DO_READDIRPLUS | FUSE_READDIRPLUS_AUTO |
                          FUSE_ASYNC_DIO | FUSE_PARALLEL_DIROPS | FUSE_MAX_PAGES;
    struct fuse_init_out out = {
        .major          = FUSE_KERNEL_VERSION,
        .minor          = SERVER_MINOR,
        .max_readahead  = a->max_readahead,
        .flags          = a->flags & want,
        .max_write      = FUSE_SERVER_MAX_IO,
        .time_gran      = 1,
        .max_pages      = FUSE_SERVER_MAX_IO / 4096,
    };

    if (a->major != FUSE_KERNEL_VERSION || a->minor < SERVER_MINOR) {
        vmm_err("%s: the guest speaks FUSE %u.%u, at least %u.%u is needed", s->name, a->major,
                a->minor, FUSE_KERNEL_VERSION, SERVER_MINOR);
        return -EPROTO;
    }
    /* 重新挂载也从 INIT 开始，上一次的编号对新的客户端没有意义 */
    drop_client_state(s);
    s->ready = true;
    vmm_info("%s: mounted by the guest, FUSE %u.%u", s->name, a->major, a->minor);
    return put_reply(r, &out, INIT_OUT_LEN);
}

static int do_destroy(struct fuse_server *s, struct request *r)
{
    drop_client_state(s);
    vmm_info("%s: unmounted by the guest", s->name);
    return 0;
}

/* 请求都是同步执行的，它要打断的那一个已经做完了 */
static int do_interrupt(struct fuse_server *s, struct request *r)
{
    return 0;
}

/* ------------------------------------------------------------------ */
/* 分发                                                                */
/* ------------------------------------------------------------------ */

/* 执行之前按这张表检查完请求的形状，处理函数可以放心使用 arg、name、node，也不会在
 * 改动了文件之后才发现回复放不下。fn 返回写进回复正文的字节数或 -errno */
struct op {
    int    (*fn)(struct fuse_server *s, struct request *r);
    uint16_t arg_len;
    uint16_t out_len;       /* 回复正文的长度；长度可变的写 0，由 fn 自己检查 */
    uint8_t  names;         /* arg 之后有几个字符串 */
    bool     no_node;       /* nodeid 没有意义，或者允许已经失效 */
    bool     no_reply;
};

static const struct op ops[] = {
    [FUSE_LOOKUP]      = { do_lookup,      0,  ENTRY_OUT_LEN, .names = 1 },
    [FUSE_FORGET]      = { do_forget,      8,  0, .no_node = true, .no_reply = true },
    [FUSE_GETATTR]     = { do_getattr,     16, ATTR_OUT_LEN },
    [FUSE_SETATTR]     = { do_setattr,     88, ATTR_OUT_LEN },
    [FUSE_READLINK]    = { do_readlink,    0,  0 },
    [FUSE_SYMLINK]     = { do_symlink,     0,  ENTRY_OUT_LEN, .names = 2 },
    [FUSE_MKNOD]       = { do_mknod,       16, ENTRY_OUT_LEN, .names = 1 },
    [FUSE_MKDIR]       = { do_mkdir,       8,  ENTRY_OUT_LEN, .names = 1 },
    [FUSE_UNLINK]      = { do_unlink,      0,  0, .names = 1 },
    [FUSE_RMDIR]       = { do_rmdir,       0,  0, .names = 1 },
    [FUSE_RENAME]      = { do_rename,      8,  0, .names = 2 },
    [FUSE_LINK]        = { do_link,        8,  ENTRY_OUT_LEN, .names = 1 },
    [FUSE_OPEN]        = { do_open,        8,  OPEN_OUT_LEN },
    [FUSE_READ]        = { do_read,        40, 0 },
    [FUSE_WRITE]       = { do_write,       WRITE_IN_LEN, 8 },
    [FUSE_STATFS]      = { do_statfs,      0,  STATFS_OUT_LEN },
    [FUSE_RELEASE]     = { do_release,     24, 0, .no_node = true },
    [FUSE_FSYNC]       = { do_fsync,       16, 0 },
    [FUSE_FLUSH]       = { do_flush,       24, 0 },
    [FUSE_INIT]        = { do_init,        INIT_IN_LEN, INIT_OUT_LEN, .no_node = true },
    [FUSE_OPENDIR]     = { do_opendir,     8,  OPEN_OUT_LEN },
    [FUSE_READDIR]     = { do_readdir,     40, 0 },
    [FUSE_RELEASEDIR]  = { do_release,     24, 0, .no_node = true },
    [FUSE_FSYNCDIR]    = { do_fsync,       16, 0 },
    [FUSE_CREATE]      = { do_create,      16, ENTRY_OUT_LEN + OPEN_OUT_LEN, .names = 1 },
    [FUSE_INTERRUPT]   = { do_interrupt,   8,  0, .no_node = true, .no_reply = true },
    [FUSE_DESTROY]     = { do_destroy,     0,  0, .no_node = true },
    [FUSE_BATCH_FORGET] = { do_batch_forget, 8, 0, .no_node = true, .no_reply = true },
    [FUSE_FALLOCATE]   = { do_fallocate,   32, 0 },
    [FUSE_READDIRPLUS] = { do_readdirplus, 40, 0 },
    [FUSE_RENAME2]     = { do_rename2,     16, 0, .names = 2 },
    [FUSE_LSEEK]       = { do_lseek,       24, 8 },
    [FUSE_COPY_FILE_RANGE] = { do_copy_file_range, 56, 8 },
};

/* 按 op 解析正文 */
static int parse(struct fuse_server *s, struct request *r, const struct op *op)
{
    size_t want = r->in_len < BODY_MAX ? r->in_len : BODY_MAX, off = op->arg_len;
    char *body = (char *)s->body;
    unsigned i;

    if (r->hdr.opcode == FUSE_WRITE)
        want = want < WRITE_IN_LEN ? want : WRITE_IN_LEN;
    iov_read(r->in, r->n_in, IN_HDR_LEN, body, want);
    /* 结构体的声明可能比请求里的长，长出来的部分读到 0 */
    memset(body + want, 0, sizeof(uint64_t));
    if (r->in_len < op->arg_len || r->out_len < op->out_len) {
        fs_guest_warn(s, "opcode %u: %zu bytes of arguments and %zu for the reply, need %u and %u",
                      r->hdr.opcode, r->in_len, r->out_len, op->arg_len, op->out_len);
        return -EINVAL;
    }
    r->arg = body;
    for (i = 0; i < op->names; i++) {
        r->name[i] = body + off;
        off += strnlen(body + off, want - off) + 1;
        if (off > want) {
            fs_guest_warn(s, "opcode %u: name %u is not terminated", r->hdr.opcode, i);
            return -EINVAL;
        }
    }
    r->node = node_get(s, r->hdr.nodeid);
    return op->no_node || r->node ? 0 : -ESTALE;
}

static int execute(struct fuse_server *s, struct request *r, const struct op *op)
{
    int ret;

    if (!op || !op->fn)
        return -ENOSYS;
    if (!s->ready && r->hdr.opcode != FUSE_INIT)
        return -EIO;
    ret = parse(s, r, op);
    return ret < 0 ? ret : op->fn(s, r);
}

int fuse_server_handle(struct fuse_server *s, const struct iovec *in, int n_in,
                       const struct iovec *out, int n_out, bool *slow)
{
    size_t in_len = iov_len(in, n_in), out_len = iov_len(out, n_out);
    struct request r = { .in = in, .n_in = n_in, .out = out, .n_out = n_out };
    struct fuse_out_header rep;
    const struct op *op;
    int ret;

    if (iov_read(in, n_in, 0, &r.hdr, IN_HDR_LEN) != IN_HDR_LEN)
        return -1;
    op = r.hdr.opcode < sizeof(ops) / sizeof(ops[0]) ? &ops[r.hdr.opcode] : NULL;
    if (out_len < OUT_HDR_LEN && !(op && op->no_reply))
        return -1;
    r.in_len  = in_len - IN_HDR_LEN;
    r.out_len = out_len < OUT_HDR_LEN ? 0 : out_len - OUT_HDR_LEN;
    if (r.hdr.len != in_len) {
        fs_guest_warn(s, "opcode %u: header says %u bytes, the buffers hold %zu", r.hdr.opcode,
                      r.hdr.len, in_len);
        ret = -EINVAL;
    } else {
        ret = execute(s, &r, op);
    }
    *slow = r.slow;
    if (op && op->no_reply)
        return 0;
    rep = (struct fuse_out_header){
        .len    = OUT_HDR_LEN + (ret > 0 ? (uint32_t)ret : 0),
        .error  = ret < 0 ? ret : 0,
        .unique = r.hdr.unique,
    };
    iov_write(out, n_out, 0, &rep, OUT_HDR_LEN);
    return (int)rep.len;
}

struct fuse_server *fuse_server_new(const char *path, const char *name)
{
    struct fuse_server *s = calloc(1, sizeof(*s));
    struct node *root = calloc(1, sizeof(*root));

    if (!s || !root || hostdir_open(&s->dir, path, name) != VMM_OK) {
        free(s);
        free(root);
        return NULL;
    }
    s->name = name;
    root->h = s->dir.root;
    root->h->cookie = id_add(&s->nodes, root);
    if (root->h->cookie == FUSE_ROOT_ID)
        return s;
    vmm_err("%s: out of memory", name);
    free(root);
    fuse_server_free(s);
    return NULL;
}

void fuse_server_reset(struct fuse_server *s)
{
    drop_client_state(s);
}

void fuse_server_free(struct fuse_server *s)
{
    if (s->nodes.nr) {
        drop_client_state(s);
        free(s->nodes.slot[0].obj);
    }
    hostdir_close(&s->dir);
    free(s->nodes.slot);
    free(s->files.slot);
    free(s);
}
