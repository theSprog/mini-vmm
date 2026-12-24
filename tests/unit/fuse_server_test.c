/* tests/unit/fuse_server_test.c — FUSE 协议的服务端
 *
 * 链接真实的 fuse_server.c 和 hostdir.c，用例扮演 guest 内核的 FUSE 客户端：自己拼
 * 请求，把它和回复的 buffer 随意切成几段，再从临时目录里核对结果。
 *
 * 判据取自 linux/fuse.h 和 Linux 的客户端（fs/fuse）。操作码和各结构体的长度在这里
 * 另写一份，不用头文件的 sizeof：guest 的协议版本和编译机的头文件无关，回复必须正好
 * 是 7.31 客户端准备的长度。文件语义的判据是 POSIX，用普通系统调用核对。
 * 资源的判据是 hostdir_fds()：guest 归还全部引用之后回到挂载前的数量。
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <linux/fuse.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "vmm.h"
#include "fs/fuse_server.h"
#include "fs/hostdir.h"
#include "harness.h"

int vmm_log_level = -1;
static char g_last_log[512];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* 客户端                                                              */
/* ------------------------------------------------------------------ */

enum { LOOKUP = 1, FORGET, GETATTR, SETATTR, READLINK, SYMLINK, MKNOD = 8, MKDIR, UNLINK, RMDIR,
       RENAME, LINK, OPEN, READ, WRITE, STATFS, RELEASE, FSYNC = 20, SETXATTR, GETXATTR,
       FLUSH = 25, INIT, OPENDIR, READDIR, RELEASEDIR, FSYNCDIR, GETLK, CREATE = 35, INTERRUPT,
       DESTROY = 38, BATCH_FORGET = 42, FALLOCATE, READDIRPLUS, RENAME2, LSEEK, COPY_RANGE,
       SYNCFS = 50 };

#define HDR      40u
#define REPLY    16u
#define ENTRY    128u
#define ATTR     104u
#define ROOT     1ull
#define BUF_MAX  (2u << 20)

static char g_tmp[32];         /* 只含本测试建的东西，结束时整个删掉 */
static char g_share[48];       /* 当前用例共享的目录，每个用例一个新的 */
static struct fuse_server *g_s;
static uint8_t  g_req[BUF_MAX], g_rep[BUF_MAX];
static uint8_t *g_body = g_rep + REPLY;
static size_t   g_req_len;
static uint32_t g_uid, g_gid;       /* 发请求的 guest 用户 */
static bool     g_slow;

/* 把 buf 随意切成最多 8 段，中间可能有空段 */
static int split(struct iovec *iov, uint8_t *buf, size_t len)
{
    int n = 0;
    size_t k;

    while (len && n < 7) {
        k = (size_t)rand() % 3 == 0 ? (size_t)rand() % 60 : (size_t)rand() % (len + 1);
        k = k < len ? k : len;
        iov[n++] = (struct iovec){ buf, k };
        buf += k;
        len -= k;
    }
    iov[n++] = (struct iovec){ buf, len };
    return n;
}

/* 发出 g_req 里 len 字节的请求，回复最多 room 字节。返回 fuse_server_handle 的结果 */
static int raw(size_t len, size_t room)
{
    struct iovec in[8], out[8];
    int n_in = split(in, g_req, len), n_out = split(out, g_rep, room);

    memset(g_rep, 0xCC, room + 64);
    g_slow = false;
    return fuse_server_handle(g_s, in, n_in, out, n_out, &g_slow);
}

static void begin(uint32_t op, uint64_t nodeid)
{
    struct fuse_in_header h = { .opcode = op, .unique = 0x1122334455667788ull, .nodeid = nodeid,
                                .uid = g_uid, .gid = g_gid };

    memcpy(g_req, &h, HDR);
    g_req_len = HDR;
}

static void add(const void *p, size_t len)
{
    memcpy(g_req + g_req_len, p, len);
    g_req_len += len;
}

/* 给回复正文 room 字节的地方，返回正文长度或 -errno，并核对回复头 */
static int finish(size_t room)
{
    struct fuse_out_header *h = (void *)g_rep;
    uint32_t total = (uint32_t)g_req_len;
    int r;

    memcpy(g_req, &total, 4);
    r = raw(g_req_len, REPLY + room);
    if (r < (int)REPLY) {
        CHECK(false, "no reply header, %d", r);
        return -EIO;
    }
    CHECK_U64(h->len, r, "reply length");
    CHECK_U64(h->unique, 0x1122334455667788ull, "unique");
    CHECK(g_rep[REPLY + room] == 0xCC, "wrote past the reply buffer");
    CHECK(h->error <= 0 && (!h->error || h->len == REPLY), "error %d with %u bytes", h->error,
          h->len);
    return h->error ? h->error : r - (int)REPLY;
}

static int call(uint32_t op, uint64_t nodeid, const void *arg, size_t len, size_t room)
{
    begin(op, nodeid);
    add(arg, len);
    return finish(room);
}

static int call_name(uint32_t op, uint64_t nodeid, const void *arg, size_t len, const char *a,
                     const char *b, size_t room)
{
    begin(op, nodeid);
    add(arg, len);
    add(a, strlen(a) + 1);
    if (b)
        add(b, strlen(b) + 1);
    return finish(room);
}

static struct fuse_entry_out *entry(void) { return (void *)g_body; }

static uint64_t look(uint64_t dir, const char *name)
{
    int r = call_name(LOOKUP, dir, "", 0, name, NULL, ENTRY);

    CHECK(r == (int)ENTRY, "lookup %s: %d", name, r);
    return r == (int)ENTRY ? entry()->nodeid : 0;
}

static void forget(uint64_t node, uint64_t n)
{
    begin(FORGET, node);
    add(&n, 8);
    memcpy(g_req, (uint32_t[]){ (uint32_t)g_req_len }, 4);
    CHECK_U64(raw(g_req_len, 0), 0, "FORGET has no reply");
}

static uint64_t open_node(uint32_t op, uint64_t node, uint32_t flags)
{
    uint32_t in[2] = { flags };
    int r = call(op, node, in, 8, 16);

    CHECK(r == 16, "open: %d", r);
    return *(uint64_t *)g_body;
}

static int release(uint32_t op, uint64_t node, uint64_t fh)
{
    uint64_t in[3] = { fh };

    return call(op, node, in, 24, 0);
}

static int do_rw(uint32_t op, uint64_t fh, uint64_t off, uint32_t size, uint32_t wflags,
                 uint32_t oflags, const void *data)
{
    struct fuse_write_in in = { .fh = fh, .offset = off, .size = size, .write_flags = wflags,
                                .flags = oflags };

    begin(op, ROOT);
    add(&in, 40);
    if (data)
        add(data, size);
    return finish(op == READ || op == READDIR || op == READDIRPLUS ? size : 8);
}

static int init(uint32_t major, uint32_t minor, uint32_t flags)
{
    uint32_t in[16] = { major, minor, 131072, flags };

    return call(INIT, 0, in, minor < 36 ? 16 : 64, 64);
}

/* ------------------------------------------------------------------ */
/* host 侧                                                             */
/* ------------------------------------------------------------------ */

static void sh(const char *cmd)
{
    char full[700];

    snprintf(full, sizeof(full), "set -e; cd %s; %s", g_share, cmd);
    if (system(full) != 0) {
        fprintf(stderr, "failed: %s\n", full);
        exit(2);
    }
}

static struct stat host(const char *name)
{
    struct stat st = { 0 };
    char p[300];

    snprintf(p, sizeof(p), "%s/%s", g_share, name);
    lstat(p, &st);
    return st;
}

static unsigned g_base;     /* 只有根目录时的 fd 数 */

static void fresh(void)
{
    static unsigned nr;

    snprintf(g_share, sizeof(g_share), "%s/%u", g_tmp, nr++);
    if (mkdir(g_share, 0755) != 0)
        exit(2);
    sh("mkdir dir; echo hello > file; echo inner > dir/inner");
    if (g_s)
        fuse_server_free(g_s);
    CHECK_U64(hostdir_fds(), 0, "fds after free");
    g_s = fuse_server_new(g_share, "fs");
    if (!g_s)
        exit(2);
    g_base = hostdir_fds();
    if (init(7, 31, ~0u) != 64)
        exit(2);
}

/* ------------------------------------------------------------------ */

static void test_init(void)
{
    struct fuse_init_out *o = (void *)g_body;
    uint64_t node, fh;

    fresh();
    T_CASE("INIT");
    node = look(ROOT, "file");
    fh = open_node(OPEN, node, O_RDONLY);
    CHECK_U64(init(7, 47, FUSE_BIG_WRITES | FUSE_MAX_PAGES | FUSE_WRITEBACK_CACHE), 64, "length");
    CHECK_U64(o->major, 7, "major");
    CHECK_U64(o->minor, 31, "minor");
    CHECK_U64(o->flags, FUSE_BIG_WRITES | FUSE_MAX_PAGES, "only what the client offered");
    CHECK_U64(o->max_write, 1 << 20, "max_write");
    CHECK_U64(o->max_pages, 256, "max_pages");
    T_CASE("a second INIT forgets the first client");
    CHECK_U64(hostdir_fds(), g_base, "fds");
    CHECK_U64(-call(GETATTR, node, (char[16]){ 0 }, 16, ATTR), ESTALE, "an old node");
    CHECK_U64(-release(RELEASE, node, fh), EBADF, "an old file handle");
    init(7, 31, ~0u);
    CHECK(!(o->flags & (FUSE_WRITEBACK_CACHE | FUSE_POSIX_LOCKS | FUSE_FLOCK_LOCKS |
                        FUSE_DONT_MASK | FUSE_POSIX_ACL | FUSE_HANDLE_KILLPRIV |
                        FUSE_HANDLE_KILLPRIV_V2 | FUSE_INIT_EXT | FUSE_EXPORT_SUPPORT)),
          "offers what is not implemented: %#x", o->flags);
    T_CASE("only after INIT");
    CHECK_U64(-init(7, 30, 0), EPROTO, "an older client");
    CHECK_U64(-init(8, 0, 0), EPROTO, "another major version");
    CHECK_U64(call(DESTROY, 0, "", 0, 0), 0, "DESTROY");
    CHECK_U64(-call_name(LOOKUP, ROOT, "", 0, "file", NULL, ENTRY), EIO, "after DESTROY");
    fuse_server_reset(g_s);
    CHECK_U64(-call(STATFS, ROOT, "", 0, 80), EIO, "after a reset");
}

static void test_shapes(void)
{
    uint32_t mk[2] = { 0755 };
    uint64_t file;

    fresh();
    T_CASE("nowhere to report an error");
    begin(GETATTR, ROOT);
    CHECK_U64(raw(39, 200) == -1, 1, "a truncated header");
    memcpy(g_req, (uint32_t[]){ 56 }, 4);
    CHECK_U64(raw(56, 15) == -1, 1, "15 bytes for the reply");
    T_CASE("malformed requests");
    memcpy(g_req, (uint32_t[]){ 57 }, 4);
    CHECK_U64(raw(56, 200), REPLY, "the header disagrees with the buffers");
    CHECK_U64(-((struct fuse_out_header *)g_rep)->error, EINVAL, "error");
    CHECK_U64(-call(GETATTR, ROOT, "", 0, ATTR), EINVAL, "arguments missing");
    CHECK_U64(-call(MKDIR, ROOT, mk, 8, ENTRY), EINVAL, "name missing");
    begin(MKDIR, ROOT);
    add(mk, 8);
    add("abc", 3);
    CHECK_U64(-finish(ENTRY), EINVAL, "name not terminated");
    begin(RENAME, ROOT);
    add((uint64_t[]){ ROOT }, 8);
    add("file", 5);
    CHECK_U64(-finish(0), EINVAL, "one name instead of two");
    begin(LOOKUP, ROOT);
    memset(g_req + HDR, 'x', 40000);
    g_req_len += 40000;
    CHECK_U64(-finish(ENTRY), EINVAL, "an endless name");
    CHECK_U64(-call_name(LOOKUP, ROOT, "", 0, "..", NULL, ENTRY), EINVAL, "..");
    CHECK_U64(-call_name(LOOKUP, ROOT, "", 0, "a/../..", NULL, ENTRY), EINVAL, "a path");
    T_CASE("the reply must fit before anything is done");
    CHECK_U64(-call_name(MKDIR, ROOT, mk, 8, "short", NULL, ENTRY - 1), EINVAL, "MKDIR");
    CHECK_U64(host("short").st_mode, 0, "nothing was created");
    CHECK_U64(hostdir_fds(), g_base, "fds");
    T_CASE("unknown requests");
    CHECK_U64(-call(GETXATTR, ROOT, (char[16]){ 0 }, 16, 0), ENOSYS, "GETXATTR");
    CHECK_U64(-call(GETLK, ROOT, (char[48]){ 0 }, 48, 24), ENOSYS, "GETLK");
    CHECK_U64(-call(SYNCFS, ROOT, (char[8]){ 0 }, 8, 0), ENOSYS, "SYNCFS");
    CHECK_U64(-call(0, ROOT, "", 0, 0), ENOSYS, "opcode 0");
    CHECK_U64(-call(4096, ROOT, "", 0, 0), ENOSYS, "CUSE_INIT");
    CHECK_U64(-call(0xffffffff, ROOT, "", 0, 0), ENOSYS, "the last opcode");
    T_CASE("made up numbers");
    file = look(ROOT, "file");
    CHECK_U64(-call(GETATTR, 0, (char[16]){ 0 }, 16, ATTR), ESTALE, "node 0");
    CHECK_U64(-call(GETATTR, file + 1, (char[16]){ 0 }, 16, ATTR), ESTALE, "the next node");
    CHECK_U64(-call(GETATTR, file | 1ull << 32, (char[16]){ 0 }, 16, ATTR), ESTALE,
              "another generation");
    CHECK_U64(-call(GETATTR, ~0ull, (char[16]){ 0 }, 16, ATTR), ESTALE, "the last node");
    CHECK_U64(-do_rw(READ, 0, 0, 10, 0, 0, NULL), EBADF, "handle 0");
    CHECK_U64(-do_rw(READ, 1, 0, 10, 0, 0, NULL), EBADF, "a handle never given out");
    CHECK_U64(-call_name(LINK, ROOT, (uint64_t[]){ 99 }, 8, "l", NULL, ENTRY), ESTALE, "LINK");
    CHECK_U64(-call_name(RENAME, ROOT, (uint64_t[]){ 99 }, 8, "file", "f", 0), ESTALE, "RENAME");
}

static void test_references(void)
{
    uint64_t f, g, d, again, fh;
    struct { uint32_t count, dummy; uint64_t one[6]; } batch = { .count = 3 };

    fresh();
    T_CASE("FORGET gives back references");
    f = look(ROOT, "file");
    CHECK(f != 0 && f != ROOT, "node %llu", (unsigned long long)f);
    CHECK_U64(look(ROOT, "file"), f, "the same node again");
    CHECK_U64(hostdir_fds(), g_base + 1, "one fd");
    forget(f, 1);
    CHECK_U64(call(GETATTR, f, (char[16]){ 0 }, 16, ATTR), ATTR, "one reference is left");
    fh = open_node(OPEN, f, O_RDONLY);
    forget(f, 1);
    CHECK_U64(-call(GETATTR, f, (char[16]){ 0 }, 16, ATTR), ESTALE, "forgotten");
    CHECK_U64(do_rw(READ, fh, 0, 100, 0, 0, NULL), 6, "an open file outlives its node");
    CHECK_U64(release(RELEASE, f, fh), 0, "RELEASE after the node is gone");
    CHECK_U64(hostdir_fds(), g_base, "fds");
    again = look(ROOT, "file");
    CHECK(again != f && again != 0, "a new node gets a new number");
    CHECK_U64(-call(GETATTR, f, (char[16]){ 0 }, 16, ATTR), ESTALE, "the old number stays dead");
    T_CASE("FORGET that does not add up");
    forget(again, 2);
    CHECK(strstr(g_last_log, "FORGET drops 2"), "log: %s", g_last_log);
    CHECK_U64(call(GETATTR, again, (char[16]){ 0 }, 16, ATTR), ATTR, "the node is still there");
    forget(ROOT, 1);
    forget(ROOT, ~0ull);
    CHECK_U64(call(GETATTR, ROOT, (char[16]){ 0 }, 16, ATTR), ATTR, "the root stays");
    forget(12345, 1);
    forget(again, 1);
    CHECK_U64(hostdir_fds(), g_base, "fds");
    T_CASE("BATCH_FORGET");
    f = look(ROOT, "file");
    look(ROOT, "file");
    d = look(ROOT, "dir");
    g = look(d, "inner");
    memcpy(batch.one, (uint64_t[]){ f, 2, d, 1, g, 1 }, 48);
    begin(BATCH_FORGET, 0);
    add(&batch, 56);
    memcpy(g_req, (uint32_t[]){ (uint32_t)g_req_len }, 4);
    CHECK_U64(raw(g_req_len, 0), 0, "no reply");
    CHECK_U64(hostdir_fds(), g_base, "fds");
    T_CASE("INTERRUPT has no reply");
    begin(INTERRUPT, 0);
    add((uint64_t[]){ 5 }, 8);
    memcpy(g_req, (uint32_t[]){ (uint32_t)g_req_len }, 4);
    CHECK_U64(raw(g_req_len, 0), 0, "INTERRUPT");
}

static void test_attributes(void)
{
    struct fuse_attr_out *o = (void *)g_body;
    struct fuse_setattr_in a = { .valid = FATTR_MODE | FATTR_UID | FATTR_GID, .mode = 04755 };
    struct stat st;
    uint64_t f, fh;

    fresh();
    T_CASE("attributes");
    sh("ln file dir/hard; touch -d @1234.5 file");
    f = look(ROOT, "file");
    st = host("file");
    CHECK_U64(entry()->attr.ino, st.st_ino, "ino");
    CHECK_U64(entry()->attr.mode, S_IFREG | 0644, "mode");
    CHECK_U64(entry()->attr.nlink, 2, "nlink");
    CHECK_U64(entry()->attr.size, 6, "size");
    CHECK_U64(entry()->attr.uid, 0, "uid");
    CHECK_U64(entry()->attr.mtime, 1234, "mtime");
    CHECK_U64(entry()->attr.mtimensec, 500000000, "mtimensec");
    CHECK_U64(entry()->attr.ctime, st.st_ctim.tv_sec, "ctime");
    CHECK_U64(entry()->attr.blksize, st.st_blksize, "blksize");
    CHECK_U64(entry()->entry_valid, 1, "names may be cached for a second");
    CHECK_U64(entry()->attr_valid, 1, "attributes too");
    CHECK_U64(call(GETATTR, f, (char[16]){ 0 }, 16, ATTR), ATTR, "GETATTR");
    CHECK_U64(o->attr_valid, 1, "attr_valid");
    CHECK_U64(o->attr.size, 6, "size");
    CHECK_U64(look(look(ROOT, "dir"), "hard"), f, "a hard link is the same node");

    T_CASE("SETATTR");
    CHECK_U64(call(SETATTR, f, &a, 88, ATTR), ATTR, "mode and owner");
    CHECK_U64(o->attr.mode, S_IFREG | 04755, "setuid survives the chown in the same request");
    a = (struct fuse_setattr_in){ .valid = FATTR_UID, .uid = 9 };
    CHECK_U64(-call(SETATTR, f, &a, 88, ATTR), EPERM, "another owner");
    a = (struct fuse_setattr_in){ .valid = FATTR_GID, .gid = 9 };
    CHECK_U64(-call(SETATTR, f, &a, 88, ATTR), EPERM, "another group");
    a = (struct fuse_setattr_in){ .valid = FATTR_SIZE | FATTR_MTIME | FATTR_ATIME, .size = 100,
                                  .mtime = 77, .mtimensec = 8, .atime = 66 };
    CHECK_U64(call(SETATTR, f, &a, 88, ATTR), ATTR, "size and times");
    CHECK_U64(o->attr.size, 100, "size");
    CHECK_U64(o->attr.mtime, 77, "mtime is what was asked for, not when the size changed");
    CHECK_U64(o->attr.mtimensec, 8, "mtimensec");
    CHECK_U64(o->attr.atime, 66, "atime");
    a = (struct fuse_setattr_in){ .valid = FATTR_MTIME | FATTR_MTIME_NOW };
    call(SETATTR, f, &a, 88, ATTR);
    CHECK(o->attr.mtime > 1000000000, "mtime now, got %llu", (unsigned long long)o->attr.mtime);
    CHECK_U64(o->attr.atime, 66, "atime is left alone");

    T_CASE("the size through an open file");
    CHECK_U64(call_name(CREATE, ROOT, (uint32_t[]){ O_WRONLY | O_CREAT, 0444, 0, 0 }, 16, "ro",
                        NULL, ENTRY + 16), ENTRY + 16, "create a read-only file");
    f = entry()->nodeid;
    fh = *(uint64_t *)(g_body + ENTRY);
    a = (struct fuse_setattr_in){ .valid = FATTR_SIZE | FATTR_FH, .size = 5, .fh = fh };
    CHECK_U64(call(SETATTR, f, &a, 88, ATTR), ATTR, "ftruncate");
    CHECK_U64(host("ro").st_size, 5, "size");
    a.fh = 9999;
    CHECK_U64(-call(SETATTR, f, &a, 88, ATTR), EBADF, "a bad handle");
}

static void test_names(void)
{
    char target[PATH_MAX];
    uint64_t d, f, n;

    fresh();
    d = look(ROOT, "dir");
    f = look(ROOT, "file");
    T_CASE("create, link, rename, remove");
    CHECK_U64(call_name(MKDIR, d, (uint32_t[]){ 0750, 022 }, 8, "sub", NULL, ENTRY), ENTRY,
              "MKDIR");
    CHECK_U64(entry()->attr.mode, S_IFDIR | 0750, "mode");
    CHECK_U64(host("dir/sub").st_ino, entry()->attr.ino, "on the host");
    CHECK_U64(call_name(MKNOD, ROOT, (uint32_t[]){ S_IFIFO | 0600, 0, 0, 0 }, 16, "p", NULL,
                        ENTRY), ENTRY, "MKNOD");
    CHECK_U64(host("p").st_mode, S_IFIFO | 0600, "a FIFO");
    CHECK_U64(call_name(SYMLINK, ROOT, "", 0, "l", "/a/target", ENTRY), ENTRY, "SYMLINK");
    n = entry()->nodeid;
    CHECK_U64(entry()->attr.mode & S_IFMT, S_IFLNK, "a link");
    CHECK_U64(call(READLINK, n, "", 0, 4096), 9, "READLINK");
    CHECK(!memcmp(g_body, "/a/target", 9), "its target");
    CHECK_U64(-call(READLINK, n, "", 0, 8), ENAMETOOLONG, "no room for the target");
    CHECK_U64(-call(READLINK, f, "", 0, 4096), EINVAL, "READLINK on a file");
    memset(target, 't', sizeof(target) - 1);
    target[4095] = 0;
    CHECK_U64(call_name(SYMLINK, ROOT, "", 0, "long", target, ENTRY), ENTRY, "4095 bytes");
    CHECK_U64(call(READLINK, entry()->nodeid, "", 0, 4096), 4095, "and back");
    CHECK_U64(call_name(LINK, d, &f, 8, "hard", NULL, ENTRY), ENTRY, "LINK");
    CHECK_U64(entry()->nodeid, f, "the same node");
    CHECK_U64(entry()->attr.nlink, 2, "nlink");
    CHECK_U64(call_name(RENAME, ROOT, &d, 8, "file", "moved", 0), 0, "RENAME");
    CHECK_U64(host("dir/moved").st_ino, host("dir/hard").st_ino, "moved");
    CHECK_U64(-call_name(RENAME2, d, (uint64_t[]){ d, 1 }, 16, "moved", "inner", 0), EEXIST,
              "RENAME2 NOREPLACE");
    CHECK_U64(call_name(RENAME2, d, (uint64_t[]){ d, 2 }, 16, "moved", "inner", 0), 0,
              "RENAME2 EXCHANGE");
    CHECK_U64(host("dir/inner").st_ino, host("dir/hard").st_ino, "exchanged");
    CHECK_U64(-call_name(RMDIR, ROOT, "", 0, "dir", NULL, 0), ENOTEMPTY, "RMDIR");
    CHECK_U64(call_name(RMDIR, d, "", 0, "sub", NULL, 0), 0, "RMDIR empty");
    CHECK_U64(call_name(UNLINK, d, "", 0, "hard", NULL, 0), 0, "UNLINK");
    CHECK_U64(host("dir/hard").st_mode, 0, "gone");
    CHECK_U64(-call_name(UNLINK, ROOT, "", 0, "nothing", NULL, 0), ENOENT, "UNLINK nothing");
    T_CASE("other guest users cannot own files");
    g_uid = 7;
    CHECK_U64(-call_name(MKDIR, ROOT, (uint32_t[]){ 0755, 0 }, 8, "u", NULL, ENTRY), EPERM,
              "MKDIR");
    g_uid = 0;
    g_gid = 7;
    CHECK_U64(-call_name(SYMLINK, ROOT, "", 0, "u", "x", ENTRY), EPERM, "SYMLINK");
    g_gid = 0;
}

static void test_io(void)
{
    static uint8_t data[1 << 20], back[1 << 20];
    uint64_t f, fh, app;
    char p[200];
    unsigned i;
    int fd;

    for (i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 31 + (i >> 9));
    fresh();
    T_CASE("CREATE, WRITE, READ");
    CHECK_U64(call_name(CREATE, ROOT, (uint32_t[]){ O_RDWR | O_CREAT | O_EXCL, 0640, 0, 0 }, 16,
                        "io", NULL, ENTRY + 16), ENTRY + 16, "CREATE");
    CHECK_U64(entry()->attr.mode, S_IFREG | 0640, "mode");
    f = entry()->nodeid;
    fh = *(uint64_t *)(g_body + ENTRY);
    CHECK_U64(*(uint32_t *)(g_body + ENTRY + 8), 0, "the guest drops its cache on open");
    CHECK_U64(-call_name(CREATE, ROOT, (uint32_t[]){ O_RDWR | O_CREAT | O_EXCL, 0640, 0, 0 }, 16,
                         "io", NULL, ENTRY + 16), EEXIST, "O_EXCL");
    CHECK_U64(do_rw(WRITE, fh, 0, sizeof(data), 0, O_RDWR, data), 8, "1 MiB");
    CHECK_U64(*(uint32_t *)g_body, sizeof(data), "bytes written");
    snprintf(p, sizeof(p), "%s/io", g_share);
    fd = open(p, O_RDONLY);
    CHECK(read(fd, back, sizeof(back)) == sizeof(back) && !memcmp(back, data, sizeof(back)),
          "the file on the host");
    close(fd);
    CHECK_U64(do_rw(READ, fh, 0, sizeof(data), 0, 0, NULL), sizeof(data), "read it back");
    CHECK(!memcmp(g_body, data, sizeof(data)), "the same bytes");
    CHECK_U64(do_rw(READ, fh, 12345, 777, 0, 0, NULL), 777, "from the middle");
    CHECK(!memcmp(g_body, data + 12345, 777), "the right ones");
    CHECK_U64(do_rw(READ, fh, sizeof(data) - 10, 100, 0, 0, NULL), 10, "across the end");
    CHECK_U64(do_rw(READ, fh, sizeof(data), 100, 0, 0, NULL), 0, "at the end");
    CHECK_U64(-do_rw(READ, fh, 1ull << 63, 100, 0, 0, NULL), EINVAL, "a negative offset");
    CHECK_U64(do_rw(WRITE, fh, 5, 3, 0, O_RDWR, "xyz"), 8, "in the middle");
    do_rw(READ, fh, 4, 5, 0, 0, NULL);
    CHECK(g_body[0] == data[4] && !memcmp(g_body + 1, "xyz", 3) && g_body[4] == data[8],
          "only those bytes changed");
    begin(WRITE, f);
    add(&(struct fuse_write_in){ .fh = fh, .size = 100 }, 40);
    add("short", 5);
    CHECK_U64(-finish(8), EINVAL, "less data than size says");

    T_CASE("append");
    app = open_node(OPEN, f, O_WRONLY | O_APPEND);
    sh("printf HOST >> io");
    do_rw(WRITE, app, sizeof(data), 5, 0, O_WRONLY | O_APPEND, "GUEST");
    CHECK_U64(host("io").st_size, sizeof(data) + 9, "the guest did not overwrite the host");
    do_rw(WRITE, app, 0, 4, FUSE_WRITE_CACHE, O_WRONLY | O_APPEND, "page");
    CHECK_U64(host("io").st_size, sizeof(data) + 9, "a page written back is not appended");
    do_rw(READ, fh, 0, 4, 0, 0, NULL);
    CHECK(!memcmp(g_body, "page", 4), "it goes where it belongs");
    CHECK_U64(-do_rw(READ, app, 0, 4, 0, 0, NULL), EBADF, "write only");
    release(RELEASE, f, app);

    T_CASE("OPEN");
    CHECK_U64(-call(OPEN, ROOT, (uint32_t[]){ O_RDONLY, 0 }, 8, 16), EISDIR, "a directory");
    app = open_node(OPEN, f, O_WRONLY | O_TRUNC);
    CHECK_U64(host("io").st_size, 0, "O_TRUNC");
    release(RELEASE, f, app);
    T_CASE("FLUSH, FSYNC, RELEASE");
    CHECK_U64(call(FLUSH, f, (uint64_t[]){ fh, 0, 0 }, 24, 0), 0, "FLUSH");
    CHECK(!g_slow, "FLUSH does not wait for the disk");
    CHECK_U64(call(FSYNC, f, (uint64_t[]){ fh, 0 }, 16, 0), 0, "FSYNC");
    CHECK(g_slow, "FSYNC may");
    CHECK_U64(-call(FSYNC, f, (uint64_t[]){ 77, 0 }, 16, 0), EBADF, "FSYNC on a bad handle");
    CHECK_U64(release(RELEASE, f, fh), 0, "RELEASE");
    CHECK_U64(-release(RELEASE, f, fh), EBADF, "twice");
    CHECK_U64(-do_rw(READ, fh, 0, 4, 0, 0, NULL), EBADF, "after RELEASE");
}

static void test_ranges(void)
{
    uint64_t f, fh, g, gh;

    fresh();
    T_CASE("LSEEK, FALLOCATE, COPY_FILE_RANGE");
    sh("truncate -s 1M sparse; printf X | dd of=sparse bs=1 seek=524288 conv=notrunc 2>/dev/null");
    f = look(ROOT, "sparse");
    fh = open_node(OPEN, f, O_RDWR);
    CHECK_U64(call(LSEEK, f, (uint64_t[]){ fh, 0, SEEK_DATA }, 24, 8), 8, "SEEK_DATA");
    CHECK(*(uint64_t *)g_body > 0 && *(uint64_t *)g_body <= 524288, "data at %llu",
          (unsigned long long)*(uint64_t *)g_body);
    CHECK_U64(-call(LSEEK, f, (uint64_t[]){ fh, 0, SEEK_CUR }, 24, 8), EINVAL, "SEEK_CUR");
    CHECK_U64(call(FALLOCATE, f, (uint64_t[]){ fh, 1 << 20, 4096, 0 }, 32, 0), 0, "FALLOCATE");
    CHECK_U64(host("sparse").st_size, (1 << 20) + 4096, "extended");
    g = look(ROOT, "file");
    gh = open_node(OPEN, g, O_RDONLY);
    CHECK_U64(call(COPY_RANGE, g, (uint64_t[]){ gh, 1, f, fh, 100, 50, 0 }, 56, 8), 8, "COPY");
    CHECK_U64(*(uint32_t *)g_body, 5, "to the end of the source");
    do_rw(READ, fh, 100, 5, 0, 0, NULL);
    CHECK(!memcmp(g_body, "ello\n", 5), "the bytes");
    sh("truncate -s 20M large");
    g = look(ROOT, "large");
    gh = open_node(OPEN, g, O_RDONLY);
    CHECK_U64(call(COPY_RANGE, g, (uint64_t[]){ gh, 0, f, fh, 0, 20 << 20, 0 }, 56, 8), 8, "COPY");
    CHECK(*(uint32_t *)g_body > 0 && *(uint32_t *)g_body <= 16 << 20, "%u bytes in one request",
          *(uint32_t *)g_body);
    CHECK_U64(call(STATFS, ROOT, "", 0, 80), 80, "STATFS");
    CHECK(((struct fuse_statfs_out *)g_body)->st.bsize >= 512, "block size");
    CHECK_U64(((struct fuse_statfs_out *)g_body)->st.namelen, 255, "name length");
}

/* 用 op 把目录 d 读完，每次给 4096 字节，核对名字 e0..e599 各出现一次。返回带了节点
 * 的项数，节点依次记在 g_listed 里 */
static uint64_t g_listed[600];

static unsigned list(uint32_t op, uint64_t d, uint64_t fh)
{
    const unsigned skip = op == READDIRPLUS ? ENTRY : 0;
    struct fuse_read_in in = { .fh = fh, .size = 4096 };
    unsigned seen[600] = { 0 }, i, bad = 0, nodes = 0, others = 0;
    int r, at;

    while ((r = call(op, d, &in, 40, 4096)) > 0) {
        for (at = 0; at < r;) {
            struct fuse_entry_out *e = (void *)(g_body + at);
            struct fuse_dirent *de = (void *)(g_body + at + skip);

            in.offset = de->off;
            if (de->name[0] == 'e')
                seen[strtoul(de->name + 1, NULL, 10) % 600]++;
            else
                others++;
            if (skip && de->name[0] == 'e')
                bad += e->attr.ino != de->ino || e->attr.mode != (S_IFREG | 0644);
            if (skip && e->nodeid != 0)
                g_listed[nodes++ % 600] = e->nodeid;
            bad += skip && e->nodeid != 0 && de->name[0] == '.';
            at += (int)((skip + 24 + de->namelen + 7) & ~7u);
        }
        CHECK_U64(at, r, "whole records");
    }
    CHECK_U64(r, 0, "the end");
    CHECK_U64(others, 2, ". and ..");
    CHECK_U64(bad, 0, "wrong attributes or a node for . or ..");
    for (i = 0; i < 600; i++)
        bad += seen[i] != 1;
    CHECK_U64(bad, 0, "names not listed exactly once");
    return nodes;
}

static void test_directories(void)
{
    uint64_t d, fh, f;
    unsigned i;

    fresh();
    sh("mkdir many && cd many && for i in $(seq 0 599); do : > e$i; done");
    d = look(ROOT, "many");
    fh = open_node(OPENDIR, d, 0);
    T_CASE("READDIR");
    CHECK_U64(list(READDIR, d, fh), 0, "nodes");
    CHECK_U64(hostdir_fds(), g_base + 2, "no nodes are created");
    CHECK_U64(-do_rw(READDIR, fh, 0, 24, 0, 0, NULL), EINVAL, "no room for one entry");
    T_CASE("READDIRPLUS");
    CHECK_U64(list(READDIRPLUS, d, fh), 600, "every file comes with a node");
    CHECK_U64(hostdir_fds(), g_base + 602, "and its fd");
    for (i = 0; i < 600; i++)
        CHECK(call(GETATTR, g_listed[i], (char[16]){ 0 }, 16, ATTR) == ATTR, "node of entry %u", i);
    for (i = 0; i < 600; i++)
        forget(g_listed[i], 1);
    CHECK_U64(hostdir_fds(), g_base + 2, "one reference for each entry that was returned");
    T_CASE("handles of directories and files");
    CHECK_U64(-call(OPENDIR, look(ROOT, "file"), (uint32_t[]){ 0, 0 }, 8, 16), ENOTDIR, "OPENDIR");
    f = open_node(OPEN, look(ROOT, "file"), O_RDONLY);
    CHECK_U64(-do_rw(READDIR, f, 0, 4096, 0, 0, NULL), EBADF, "READDIR on a file");
    CHECK_U64(call(FSYNCDIR, d, (uint64_t[]){ fh, 0 }, 16, 0), 0, "FSYNCDIR");
    CHECK_U64(release(RELEASEDIR, d, fh), 0, "RELEASEDIR");
    fuse_server_reset(g_s);
    CHECK_U64(hostdir_fds(), g_base, "a reset releases everything");
}

static void test_dev(void)
{
    struct fuse_server *was = g_s;

    T_CASE("device nodes are shown, not opened");
    g_s = fuse_server_new("/dev", "dev");
    if (!g_s || init(7, 31, ~0u) != 64)
        exit(2);
    look(ROOT, "null");
    CHECK_U64(entry()->attr.mode & S_IFMT, S_IFCHR, "type");
    CHECK_U64(entry()->attr.rdev, 1 << 8 | 3, "1:3 in the kernel's encoding");
    CHECK_U64(-call(OPEN, entry()->nodeid, (uint32_t[]){ O_RDWR, 0 }, 8, 16), ENXIO, "OPEN");
    CHECK_U64(-call_name(LOOKUP, ROOT, "", 0, "pts", NULL, ENTRY), EXDEV, "another mount");
    fuse_server_free(g_s);
    g_s = was;
}

/* 每种请求固定部分的长度（单位 8 字节）和名字个数，用来拼出形状正确的随机请求 */
static const struct { uint8_t op, words, names; } g_shape[] = {
    { LOOKUP, 0, 1 }, { FORGET, 1, 0 }, { GETATTR, 2, 0 }, { SETATTR, 11, 0 }, { READLINK, 0, 0 },
    { SYMLINK, 0, 2 }, { MKNOD, 2, 1 }, { MKDIR, 1, 1 }, { UNLINK, 0, 1 }, { RMDIR, 0, 1 },
    { RENAME, 1, 2 }, { LINK, 1, 1 }, { OPEN, 1, 0 }, { READ, 5, 0 }, { WRITE, 5, 1 },
    { STATFS, 0, 0 }, { RELEASE, 3, 0 }, { FSYNC, 2, 0 }, { FLUSH, 3, 0 }, { OPENDIR, 1, 0 },
    { READDIR, 5, 0 }, { RELEASEDIR, 3, 0 }, { FSYNCDIR, 2, 0 }, { CREATE, 2, 1 },
    { INTERRUPT, 1, 0 }, { BATCH_FORGET, 3, 0 }, { FALLOCATE, 4, 0 }, { READDIRPLUS, 5, 0 },
    { RENAME2, 2, 2 }, { LSEEK, 3, 0 }, { COPY_RANGE, 7, 0 },
};
#define SHAPES (sizeof(g_shape) / sizeof(g_shape[0]))

/* 先前的回复给出的编号，node 和 fh 混在一起，拿错也是要测的 */
static uint64_t g_ids[32];

/* 一半落在一定能用的前 4 个上，否则需要几个编号同时配对的请求几乎不会成功 */
static uint64_t random_id(void)
{
    return g_ids[rand() % (rand() % 2 ? 4 : 32)];
}

/* 一个参数：给过的编号、新建用的标志和权限、小数，或者极端值 */
static uint64_t random_arg(void)
{
    static const uint64_t odd[] = { ~0ull, 1ull << 63, 1ull << 32, INT64_MAX, 0xffffffff };

    switch (rand() % 8) {
    case 0:         return odd[rand() % 5];
    case 1:         return 0;
    case 2:         return (uint64_t)rand() % 5;
    case 3:         return (uint64_t)rand() % 5000;
    case 4:         return (O_RDWR | O_CREAT) | (uint64_t)(S_IFREG | 0755) << 32;
    case 5:         return (S_IFREG | 0755);
    default:        return random_id();
    }
}

/* 拼一条请求并发出，成功且有回复时返回 true。八分之一的形状是错的 */
static bool random_request(unsigned shape)
{
    static const char *const names[] = { "file", "dir", "inner", "new", "file", "dir", "..", ".",
                                         "../canary", "/", "up", "", "link" };
    struct fuse_out_header *h = (void *)g_rep;
    unsigned words = g_shape[shape].words, n = g_shape[shape].names, k;
    size_t room = rand() % 8 ? 4096 : (size_t)rand() % 200;
    uint64_t v;

    if (rand() % 8 == 0) {
        words = (unsigned)rand() % 12;
        n = (unsigned)rand() % 3;
    }
    begin(g_shape[shape].op, random_id());
    while (words--) {
        v = random_arg();
        add(&v, 8);
    }
    while (n--) {
        const char *name = names[rand() % 13];

        add(name, strlen(name) + 1);
    }
    k = (uint32_t)g_req_len + (rand() % 50 == 0);
    memcpy(g_req, &k, 4);
    if (raw(g_req_len, room) < (int)REPLY || h->error)
        return false;
    if (h->len >= REPLY + 16)
        g_ids[4 + rand() % 28] = *(uint64_t *)g_body;
    if (h->len == REPLY + ENTRY + 16)
        g_ids[4 + rand() % 28] = *(uint64_t *)(g_body + ENTRY);
    return true;
}

/* 任何一条请求都不该碰到共享目录旁边的哨兵，也不该留下还不掉的 fd；内存错误由
 * sanitizer 报。每种请求至少成功过一次，说明随机请求没有全被挡在门口。请求会把目录
 * 改乱、把打开的文件关掉，所以每轮很短，用一个新的共享目录 */
static void test_random(void)
{
    unsigned ok[SHAPES] = { 0 }, i, round, missing = 0;
    char p[100];
    struct stat st;

    snprintf(p, sizeof(p), "%s/canary", g_tmp);
    T_CASE("random requests stay inside");
    for (round = 0; round < 200; round++) {
        fresh();
        sh("echo safe > ../canary; ln -s .. up; ln -s ../canary link");
        for (i = 0; i < 32; i++)
            g_ids[i] = ROOT;
        /* 前 4 个不会被回复里的编号换掉，保证总有能用的 */
        g_ids[2] = look(ROOT, "file");
        g_ids[3] = open_node(OPEN, g_ids[2], O_RDWR);
        for (i = 0; i < 30 * SHAPES; i++)
            ok[i % SHAPES] += random_request(i % SHAPES);
        CHECK(stat(p, &st) == 0 && st.st_size == 5 && st.st_nlink == 1 &&
              st.st_mode == (S_IFREG | 0644), "the canary changed");
        fuse_server_reset(g_s);
        CHECK_U64(hostdir_fds(), g_base, "fds");
    }
    for (i = 0; i < SHAPES; i++)
        if (!ok[i] && g_shape[i].op != FORGET && g_shape[i].op != BATCH_FORGET &&
            g_shape[i].op != INTERRUPT) {
            printf("       opcode %u never succeeded\n", g_shape[i].op);
            missing++;
        }
    CHECK_U64(missing, 0, "operations the random requests never reach");
}

int main(int argc, char **argv)
{
    char cmd[100];

    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    srand(1);
    strcpy(g_tmp, "/tmp/fuse_test.XXXXXX");
    if (!mkdtemp(g_tmp))
        return 2;
    test_init();
    test_shapes();
    test_references();
    test_attributes();
    test_names();
    test_io();
    test_ranges();
    test_directories();
    test_dev();
    test_random();
    fuse_server_free(g_s);
    snprintf(cmd, sizeof(cmd), "chmod -R u+rwx %s; rm -rf %s", g_tmp, g_tmp);
    if (system(cmd) != 0)
        return 2;
    return T_SUMMARY();
}
