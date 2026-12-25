/* tests/unit/p9_server_test.c — 9P2000.L 协议的服务端
 *
 * 链接真实的 p9_server.c 和 hostdir.c，用例扮演 guest 内核的 9P 客户端：自己拼请求，把
 * 它和回复的 buffer 随意切成几段，再从临时目录里核对结果。
 *
 * 判据取自 Plan 9 手册第 5 节（fid 的规则、Rwalk 走不完时的含义）和 Linux 的客户端
 * （net/9p/client.c 的消息格式、fs/9p 对回复的使用）。消息编号和长度在这里另写一份。
 * 文件语义的判据是 POSIX，用普通系统调用核对。资源的判据是 hostdir_fds()：客户端收回
 * 全部 fid 之后回到挂载前的数量。
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>

#include "vmm.h"
#include "fs/hostdir.h"
#include "fs/p9_server.h"
#include "harness.h"
#include "share_dir.h"

/* ------------------------------------------------------------------ */
/* 客户端                                                              */
/* ------------------------------------------------------------------ */

enum { LERROR = 7, STATFS = 8, LOPEN = 12, LCREATE = 14, SYMLINK = 16, MKNOD = 18, RENAME = 20,
       READLINK = 22, GETATTR = 24, SETATTR = 26, XATTRWALK = 30, READDIR = 40, FSYNC = 50,
       LOCK = 52, GETLOCK = 54, LINK = 70, MKDIR = 72, RENAMEAT = 74, UNLINKAT = 76,
       VERSION = 100, AUTH = 102, ATTACH = 104, FLUSH = 108, WALK = 110, READ = 116,
       WRITE = 118, CLUNK = 120, REMOVE = 122, WSTAT = 126 };

#define HDR      7u
#define NOFID    0xffffffffu
#define BUF_MAX  (2u << 20)
#define ROOT     1u             /* 每个用例开始时指向根目录的 fid */
#define Q(v)     ((uint64_t)(v))

static struct p9_server *g_s;
static uint8_t  g_req[BUF_MAX], g_rep[BUF_MAX];
static uint8_t *g_body = g_rep + HDR;
static size_t   g_req_len;
static size_t   g_room = 8192;      /* 给回复的字节数，含消息头 */
static bool     g_slow;

static uint64_t le(const uint8_t *p, unsigned bytes)
{
    uint64_t v = 0;

    while (bytes--)
        v = v << 8 | p[bytes];
    return v;
}
#define BODY(at, bytes) le(g_body + (at), bytes)

static void add_int(uint64_t v, unsigned bytes)
{
    while (bytes--) {
        g_req[g_req_len++] = (uint8_t)v;
        v >>= 8;
    }
}

static void add(const void *p, size_t len)
{
    memcpy(g_req + g_req_len, p, len);
    g_req_len += len;
}

static void add_str(const char *s)
{
    add_int(strlen(s), 2);
    add(s, strlen(s));
}

static void begin(uint8_t type)
{
    g_req_len = 4;
    add_int(type, 1);
    add_int(0xBEEF, 2);
}

/* 发出 g_req 里 len 字节的请求，返回 p9_server_handle 的结果 */
static int raw(size_t len, size_t room)
{
    struct iovec in[8], out[8];
    int n_in = split(in, g_req, len), n_out = split(out, g_rep, room);

    memset(g_rep, 0xCC, room + 64);
    g_slow = false;
    return p9_server_handle(g_s, in, n_in, out, n_out, &g_slow);
}

/* 核对回复头，返回正文长度或 -errno */
static int finish(void)
{
    uint8_t type = g_req[4];
    unsigned i, bad = 0;
    int r;

    memcpy(g_req, (uint32_t[]){ (uint32_t)g_req_len }, 4);
    r = raw(g_req_len, g_room);
    if (r < (int)HDR) {
        CHECK(false, "no reply, %d", r);
        return -EIO;
    }
    CHECK_U64(le(g_rep, 4), r, "size in the header");
    CHECK_U64(le(g_rep + 5, 2), 0xBEEF, "tag");
    for (i = 0; i < 64; i++)
        bad += g_rep[g_room + i] != 0xCC;
    CHECK_U64(bad, 0, "bytes written past the reply buffer");
    if (g_rep[4] == LERROR) {
        CHECK_U64(r, HDR + 4, "length of an error");
        CHECK(BODY(0, 4) > 0 && BODY(0, 4) < 4096, "error %llu", (unsigned long long)BODY(0, 4));
        return -(int)BODY(0, 4);
    }
    CHECK_U64(g_rep[4], type + 1, "reply type");
    return r - (int)HDR;
}

/* fmt 里 b、w、d 是 1、2、4 字节的整数（传 unsigned），q 是 8 字节的（用 Q()），s 是字
 * 符串 */
static void add_args(const char *fmt, va_list ap)
{
    for (; *fmt; fmt++) {
        switch (*fmt) {
        case 'b': add_int(va_arg(ap, unsigned), 1); break;
        case 'w': add_int(va_arg(ap, unsigned), 2); break;
        case 'd': add_int(va_arg(ap, unsigned), 4); break;
        case 'q': add_int(va_arg(ap, uint64_t), 8); break;
        case 's': add_str(va_arg(ap, const char *)); break;
        default:  exit(2);
        }
    }
}

static int rpc(uint8_t type, const char *fmt, ...)
{
    va_list ap;

    begin(type);
    va_start(ap, fmt);
    add_args(fmt, ap);
    va_end(ap);
    return finish();
}

/* 沿 path（用 / 分隔，空串是 0 级）从 fid 走到 newfid。返回走通的级数或 -errno */
static int walk(uint32_t fid, uint32_t newfid, const char *path)
{
    size_t at, len;
    unsigned nr = 0;
    int r;

    begin(WALK);
    add_int(fid, 4);
    add_int(newfid, 4);
    at = g_req_len;
    add_int(0, 2);
    while (*path) {
        len = strcspn(path, "/");
        add_int(len, 2);
        add(path, len);
        path += len + (path[len] == '/');
        nr++;
    }
    g_req[at] = (uint8_t)nr;
    r = finish();
    if (r < 0)
        return r;
    CHECK_U64(r, 2 + 13 * BODY(0, 2), "one qid for each name");
    return (int)BODY(0, 2);
}

/* 只有一个名字，名字里可以有 / */
static int walk_name(uint32_t fid, uint32_t newfid, const char *name)
{
    return rpc(WALK, "ddws", fid, newfid, 1u, name);
}

static int clunk(uint32_t fid) { return rpc(CLUNK, "d", fid); }

static int version(uint32_t msize)
{
    return rpc(VERSION, "ds", msize, "9P2000.L");
}

static int attach(uint32_t fid, uint32_t uid)
{
    return rpc(ATTACH, "ddssd", fid, NOFID, "", "", uid);
}

static int do_write(uint32_t fid, uint64_t off, const void *data, uint32_t len)
{
    int r;

    begin(WRITE);
    add_int(fid, 4);
    add_int(off, 8);
    add_int(len, 4);
    add(data, len);
    r = finish();
    return r < 0 ? r : (int)BODY(0, 4);
}

/* 数据在 g_body + 4 */
static int do_read(uint32_t type, uint32_t fid, uint64_t off, uint32_t count)
{
    int r = rpc(type, "dqd", fid, off, count);

    if (r < 0)
        return r;
    CHECK_U64(r, 4 + BODY(0, 4), "count agrees with the length of the message");
    CHECK(BODY(0, 4) <= count, "%llu bytes for a count of %u", (unsigned long long)BODY(0, 4),
          count);
    return (int)BODY(0, 4);
}

static unsigned g_base;     /* 只有根目录时的 fd 数 */

static void fresh(void)
{
    share_fresh();
    if (g_s)
        p9_server_free(g_s);
    CHECK_U64(hostdir_fds(), 0, "fds after free");
    g_s = p9_server_new(g_share, 0, "9p");
    if (!g_s)
        exit(2);
    g_base = hostdir_fds();
    g_room = 8192;
    if (version(1 << 20) < 0 || attach(ROOT, 0) < 0)
        exit(2);
}

/* ------------------------------------------------------------------ */

static void test_session(void)
{
    fresh();
    T_CASE("Tversion begins a session");
    CHECK_U64(walk(ROOT, 2, "file"), 1, "walk");
    CHECK_U64(rpc(LOPEN, "dd", 2u, 0u), 17, "open");
    CHECK_U64(hostdir_fds(), g_base + 2, "a node and an open file");
    CHECK_U64(version(65536), 4 + 2 + 8, "Rversion");
    CHECK_U64(BODY(0, 4), 65536, "msize as offered");
    CHECK(!memcmp(g_body + 4, "\x08\0" "9P2000.L", 10), "version");
    CHECK_U64(hostdir_fds(), g_base, "the fids of the old session are gone");
    CHECK_U64(-clunk(ROOT), EBADF, "the old root too");
    CHECK_U64(version(~0u), 14, "a client without a limit");
    CHECK_U64(BODY(0, 4), 1 << 20, "gets ours");
    CHECK_U64(-version(4095), EMSGSIZE, "too small to be useful");
    CHECK_U64(-attach(1, 0), EIO, "no session after that");
    version(8192);
    CHECK_U64(rpc(VERSION, "ds", 8192u, "9P2000.u"), 4 + 2 + 7, "another dialect");
    CHECK(!memcmp(g_body + 4, "\x07\0unknown", 9), "is unknown");
    CHECK(strstr(g_last_log, "9P2000.u"), "log: %s", g_last_log);
    CHECK_U64(-attach(1, 0), EIO, "and starts no session");
    p9_server_reset(g_s);
    CHECK_U64(-attach(1, 0), EIO, "nor does a reset");
    T_CASE("Tattach");
    version(8192);
    CHECK_U64(attach(1, 0), 13, "Rattach");
    CHECK_U64(g_body[0], 0x80, "a directory");
    CHECK_U64(BODY(5, 8), host(".").st_ino, "the shared one");
    CHECK_U64(-attach(1, 0), EINVAL, "the fid is in use");
    CHECK_U64(-attach(NOFID, 0), EINVAL, "no fid");
    CHECK_U64(-rpc(ATTACH, "ddssd", 2u, 1u, "", "", 0u), EOPNOTSUPP, "authentication");
    CHECK_U64(rpc(ATTACH, "ddssd", 2u, NOFID, "root", "/", 0u), 13, "aname /");
    CHECK_U64(-rpc(ATTACH, "ddssd", 3u, NOFID, "", "/etc", 0u), ENOENT, "another tree");
    CHECK(strstr(g_last_log, "/etc"), "log: %s", g_last_log);
    CHECK_U64(-clunk(3), EBADF, "gives no fid");
    CHECK_U64(rpc(FLUSH, "w", 5u), 0, "Tflush");
}

static void test_shapes(void)
{
    static const uint8_t other[] = { RENAME, XATTRWALK, AUTH, REMOVE, WSTAT, 0, LERROR, 112, 255 };
    unsigned i;

    fresh();
    T_CASE("nowhere to report an error");
    begin(CLUNK);
    memcpy(g_req, (uint32_t[]){ 6 }, 4);
    CHECK_U64(raw(6, 200) == -1, 1, "a truncated header");
    add_int(ROOT, 4);
    memcpy(g_req, (uint32_t[]){ 11 }, 4);
    CHECK_U64(raw(11, 10) == -1, 1, "10 bytes for the reply");
    T_CASE("malformed messages");
    memcpy(g_req, (uint32_t[]){ 12 }, 4);
    CHECK_U64(raw(11, 200), HDR + 4, "the header disagrees with the buffers");
    CHECK_U64(BODY(0, 4), EINVAL, "error");
    CHECK_U64(-rpc(CLUNK, "w", ROOT), EINVAL, "arguments missing");
    CHECK_U64(-rpc(CLUNK, "dd", ROOT, 0u), EINVAL, "too many arguments");
    CHECK_U64(-rpc(MKDIR, "dw", ROOT, 200u), EINVAL, "a string longer than the message");
    begin(MKDIR);
    add_int(ROOT, 4);
    add("\x03\0a\0b", 5);
    add_int(0755, 4);
    add_int(0, 4);
    CHECK_U64(-finish(), EINVAL, "a string with a zero in it");
    CHECK_U64(host("a").st_mode, 0, "nothing was created");
    CHECK_U64(-rpc(WALK, "ddwss", ROOT, 2u, 3u, "dir", "inner"), EINVAL, "3 names announced");
    CHECK_U64(-walk(ROOT, 2, "a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a"), EINVAL, "17 names");
    begin(SYMLINK);
    memset(g_req + HDR, 1, 60000);
    g_req_len += 60000;
    CHECK_U64(-finish(), EMSGSIZE, "a message longer than any valid one");
    T_CASE("the reply must fit before anything is done");
    g_room = HDR + 12;
    CHECK_U64(-rpc(MKDIR, "dsdd", ROOT, "short", 0755u, 0u), EMSGSIZE, "Tmkdir");
    CHECK_U64(host("short").st_mode, 0, "nothing was created");
    g_room = HDR + 2 + 2 * 13;
    CHECK_U64(walk(ROOT, 2, "dir/inner"), 2, "Twalk with room for two names");
    g_room--;
    CHECK_U64(-walk(ROOT, 3, "dir/inner"), EMSGSIZE, "one byte less");
    CHECK_U64(-clunk(3), EBADF, "gives no fid");
    g_room = 8192;
    T_CASE("messages that are not supported");
    for (i = 0; i < sizeof(other); i++)
        CHECK_U64(-rpc(other[i], "d", ROOT), EOPNOTSUPP, "type %u", other[i]);
    T_CASE("fids never given out");
    CHECK_U64(-rpc(GETATTR, "dq", 99u, Q(0)), EBADF, "Tgetattr");
    CHECK_U64(-rpc(GETATTR, "dq", NOFID, Q(0)), EBADF, "no fid");
    CHECK_U64(-rpc(LINK, "dds", ROOT, 99u, "l"), EBADF, "the second one of Tlink");
    CHECK_U64(-rpc(RENAMEAT, "dsds", ROOT, "file", 99u, "f"), EBADF, "and of Trenameat");
    CHECK_U64(-do_read(READ, 99, 0, 10), EBADF, "Tread");
    CHECK_U64(-do_write(99, 0, "x", 1), EBADF, "Twrite");
}

static void test_walk(void)
{
    unsigned i, bad = 0;

    fresh();
    T_CASE("Twalk");
    CHECK_U64(walk(ROOT, 2, "dir/inner"), 2, "two levels");
    CHECK_U64(g_body[2], 0x80, "the first is a directory");
    CHECK_U64(BODY(7, 8), host("dir").st_ino, "its inode");
    CHECK_U64(g_body[15], 0, "the second is a file");
    CHECK_U64(BODY(20, 8), host("dir/inner").st_ino, "its inode");
    CHECK_U64(walk(2, 3, ""), 0, "no names copy a fid");
    CHECK_U64(hostdir_fds(), g_base + 1, "both share the fd of the file");
    CHECK_U64(clunk(2), 0, "clunk the original");
    CHECK_U64(rpc(GETATTR, "dq", 3u, Q(~0ull)), 153, "the copy still works");
    CHECK_U64(BODY(13, 8), host("dir/inner").st_ino, "on the same file");
    CHECK_U64(walk(ROOT, 4, "dir"), 1, "dir");
    CHECK_U64(walk(4, 4, "inner"), 1, "a fid can move itself");
    rpc(GETATTR, "dq", 4u, Q(~0ull));
    CHECK_U64(BODY(13, 8), host("dir/inner").st_ino, "to the file");
    T_CASE("a walk that does not arrive");
    CHECK_U64(-walk(ROOT, 5, "none/inner"), ENOENT, "the first name");
    CHECK_U64(walk(ROOT, 5, "dir/none/x"), 1, "a later one reports how far it came");
    CHECK_U64(-clunk(5), EBADF, "and creates no fid");
    CHECK_U64(walk(ROOT, 5, "dir/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n"), 1, "16 names are allowed");
    CHECK_U64(-walk(3, 5, "x"), ENOTDIR, "below a file");
    CHECK_U64(walk(ROOT, ROOT, "dir/none"), 1, "in place");
    rpc(GETATTR, "dq", ROOT, Q(~0ull));
    CHECK_U64(BODY(13, 8), host(".").st_ino, "does not move the fid");
    CHECK_U64(-walk(ROOT, 3, "dir"), EINVAL, "onto a fid in use");
    CHECK_U64(-walk(ROOT, NOFID, "dir"), EINVAL, "onto no fid");
    CHECK_U64(rpc(LOPEN, "dd", 3u, 0u), 17, "open");
    CHECK_U64(-walk(3, 6, ""), EINVAL, "from an open fid");
    clunk(3);
    clunk(4);
    CHECK_U64(hostdir_fds(), g_base, "fds");
    T_CASE("names that leave the shared directory");
    CHECK_U64(-walk(ROOT, 5, ".."), EINVAL, "..");
    CHECK(strstr(g_last_log, "\"..\""), "log: %s", g_last_log);
    CHECK_U64(walk(ROOT, 5, "dir/.."), 1, "also from below");
    CHECK_U64(-walk(ROOT, 5, "."), EINVAL, ".");
    CHECK_U64(-walk_name(ROOT, 5, "/etc"), EINVAL, "an absolute path");
    CHECK_U64(-walk_name(ROOT, 5, "dir/inner"), EINVAL, "a path");
    CHECK_U64(-walk_name(ROOT, 5, ""), EINVAL, "an empty name");
    sh("ln -s /etc out");
    CHECK_U64(walk(ROOT, 5, "out"), 1, "a symbolic link");
    CHECK_U64(g_body[2], 0x02, "is not followed");
    CHECK_U64(-walk(5, 6, "passwd"), ENOTDIR, "nor used as a directory");
    clunk(5);
    T_CASE("many fids");
    walk(ROOT, 2, "file");
    for (i = 0; i < 5000; i++)
        bad += walk(2, 1000 + i * 7, "") != 0;
    for (i = 0; i < 5000; i += 100)
        bad += rpc(GETATTR, "dq", 1000 + i * 7, Q(0)) != 153 ||
               BODY(13, 8) != host("file").st_ino;
    CHECK_U64(hostdir_fds(), g_base + 1, "one fd for all of them");
    for (i = 0; i < 5000; i++)
        bad += clunk(1000 + i * 7) != 0;
    CHECK_U64(bad, 0, "failures");
    clunk(2);
    CHECK_U64(hostdir_fds(), g_base, "fds");
}

/* 到上限要一百多万个请求，所以不经过 rpc()，只改请求里的 newfid */
static void test_fid_limit(void)
{
    struct iovec in = { g_req, HDR + 10 }, out = { g_rep, 300 };
    uint32_t i;

    fresh();
    T_CASE("the number of fids is limited");
    walk(ROOT, 2, "");
    for (i = 3; i < (1u << 20) + 10; i++) {
        memcpy(g_req + HDR + 4, &i, 4);
        p9_server_handle(g_s, &in, 1, &out, 1, &g_slow);
        if (g_rep[4] == LERROR)
            break;
    }
    CHECK_U64(BODY(0, 4), ENFILE, "error");
    CHECK_U64(i, (1u << 20) + 1, "after a million");
    CHECK_U64(clunk(5), 0, "one less");
    CHECK_U64(walk(ROOT, 5, ""), 0, "makes room for another");
}

static void test_attributes(void)
{
    static const char fmt[] = "ddddd" "qqqqq";
    uint64_t v;
    struct stat st;

    fresh();
    T_CASE("Tgetattr");
    sh("ln file dir/hard; touch -d @1234.5 file; touch -a -d @99 file; chmod 640 file");
    st = host("file");
    walk(ROOT, 2, "file");
    CHECK_U64(rpc(GETATTR, "dq", 2u, Q(~0ull)), 153, "Rgetattr");
    CHECK_U64(BODY(0, 8), 0x7ff, "the valid fields");
    CHECK_U64(BODY(8, 1), 0, "qid type");
    CHECK_U64(BODY(13, 8), st.st_ino, "inode");
    CHECK_U64(BODY(21, 4), S_IFREG | 0640, "mode");
    CHECK_U64(BODY(25, 4), 0, "uid");
    CHECK_U64(BODY(29, 4), 0, "gid");
    CHECK_U64(BODY(33, 8), 2, "nlink");
    CHECK_U64(BODY(41, 8), 0, "rdev");
    CHECK_U64(BODY(49, 8), 6, "size");
    CHECK_U64(BODY(57, 8), st.st_blksize, "blksize");
    CHECK_U64(BODY(65, 8), st.st_blocks, "blocks");
    CHECK_U64(BODY(73, 8), 99, "atime");
    CHECK_U64(BODY(81, 8), 0, "atime nsec");
    CHECK_U64(BODY(89, 8), 1234, "mtime");
    CHECK_U64(BODY(97, 8), 500000000, "mtime nsec");
    CHECK_U64(BODY(105, 8), st.st_ctim.tv_sec, "ctime");
    CHECK_U64(BODY(113, 8), st.st_ctim.tv_nsec, "ctime nsec");

    T_CASE("qid.version follows the content");
    v = BODY(9, 4);
    CHECK(v != 0, "0 would forbid caching");
    rpc(GETATTR, "dq", 2u, Q(0));
    CHECK_U64(BODY(9, 4), v, "unchanged");
    sh("chmod 644 file");
    rpc(GETATTR, "dq", 2u, Q(0));
    CHECK_U64(BODY(9, 4), v, "the mode is not content");
    sh("echo more >> file; touch -d @1234.5 file");
    rpc(GETATTR, "dq", 2u, Q(0));
    CHECK(BODY(9, 4) != v, "another size at the same time");
    v = BODY(9, 4);
    sh("touch -d @1234.500000001 file");
    rpc(GETATTR, "dq", 2u, Q(0));
    CHECK(BODY(9, 4) != v, "another time at the same size");

    T_CASE("Tsetattr");
#define SET(valid, mode, uid, gid, size, as, an, ms, mn) \
    rpc(SETATTR, fmt, 2u, valid, mode, uid, gid, Q(size), Q(as), Q(an), Q(ms), Q(mn))
    CHECK_U64(SET(0x7u, 04755u, 0u, 0u, 0, 0, 0, 0, 0), 0, "mode and owner");
    CHECK_U64(host("file").st_mode, S_IFREG | 04755, "setuid survives the chown");
    CHECK_U64(-SET(0x2u, 0u, 9u, 0u, 0, 0, 0, 0, 0), EPERM, "another owner");
    CHECK_U64(-SET(0x4u, 0u, 0u, 9u, 0, 0, 0, 0, 0), EPERM, "another group");
    CHECK_U64(SET(0x1b8u, 0u, 9u, 9u, 100, 66, 5, 77, 8), 0, "size and times");
    st = host("file");
    CHECK_U64(st.st_size, 100, "size");
    CHECK_U64(st.st_atim.tv_sec, 66, "atime");
    CHECK_U64(st.st_atim.tv_nsec, 5, "atime nsec");
    CHECK_U64(st.st_mtim.tv_sec, 77, "mtime is what was asked for, not when the size changed");
    CHECK_U64(st.st_mtim.tv_nsec, 8, "mtime nsec");
    CHECK_U64(st.st_mode & 0777, 0755, "the permissions are left alone");
    CHECK_U64(SET(0x20u, 0u, 0u, 0u, 0, 0, 0, 5, 5), 0, "mtime without a value");
    st = host("file");
    CHECK(st.st_mtim.tv_sec > 1000000000, "is now, got %lld", (long long)st.st_mtim.tv_sec);
    CHECK_U64(st.st_atim.tv_sec, 66, "atime is left alone");
    CHECK_U64(-SET(0x120u, 0u, 0u, 0u, 0, 0, 0, 5, UTIME_OMIT), EINVAL, "a special nsec");
    CHECK_U64(-SET(0x8u, 0u, 0u, 0u, 1ull << 63, 0, 0, 0, 0), EINVAL, "a negative size");
    T_CASE("the size through an open file");
    walk(ROOT, 3, "");
    CHECK_U64(rpc(LCREATE, "dsddd", 3u, "ro", 1u, 0444u, 0u), 17, "create a read-only file");
    CHECK_U64(rpc(SETATTR, fmt, 3u, 8u, 0u, 0u, 0u, Q(5), Q(0), Q(0), Q(0), Q(0)), 0, "truncate");
    CHECK_U64(host("ro").st_size, 5, "size");
#undef SET
}

static void test_names(void)
{
    char target[PATH_MAX];

    fresh();
    walk(ROOT, 2, "dir");
    walk(ROOT, 3, "file");
    T_CASE("create, link, rename, remove");
    CHECK_U64(rpc(MKDIR, "dsdd", 2u, "sub", 0750u, 0u), 13, "Tmkdir");
    CHECK_U64(g_body[0], 0x80, "a directory");
    CHECK_U64(BODY(5, 8), host("dir/sub").st_ino, "on the host");
    CHECK_U64(host("dir/sub").st_mode, S_IFDIR | 0750, "mode");
    CHECK_U64(-rpc(MKDIR, "dsdd", 2u, "sub", 0750u, 0u), EEXIST, "again");
    CHECK_U64(rpc(MKNOD, "dsdddd", ROOT, "p", S_IFIFO | 0600u, 0u, 0u, 0u), 13, "Tmknod");
    CHECK_U64(host("p").st_mode, S_IFIFO | 0600, "a FIFO");
    CHECK_U64(-rpc(MKNOD, "dsdddd", ROOT, "b", S_IFBLK | 0600u, 8u, 0u, 0u), EPERM, "a disk");
    CHECK_U64(rpc(SYMLINK, "dssd", ROOT, "l", "/a/target", 0u), 13, "Tsymlink");
    CHECK_U64(g_body[0], 0x02, "a link");
    walk(ROOT, 4, "l");
    CHECK_U64(rpc(READLINK, "d", 4u), 2 + 9, "Treadlink");
    CHECK(!memcmp(g_body, "\x09\0/a/target", 11), "its target");
    g_room = HDR + 10;
    CHECK_U64(-rpc(READLINK, "d", 4u), ENAMETOOLONG, "no room for the target");
    g_room = 8192;
    CHECK_U64(-rpc(READLINK, "d", 3u), EINVAL, "Treadlink on a file");
    clunk(4);
    memset(target, 't', sizeof(target) - 1);
    target[4095] = 0;
    CHECK_U64(rpc(SYMLINK, "dssd", ROOT, "long", target, 0u), 13, "4095 bytes");
    walk(ROOT, 4, "long");
    CHECK_U64(rpc(READLINK, "d", 4u), 2 + 4095, "and back");
    CHECK(!memcmp(g_body + 2, target, 4095), "the same");
    clunk(4);
    CHECK_U64(rpc(LINK, "dds", 2u, 3u, "hard"), 0, "Tlink");
    CHECK_U64(host("dir/hard").st_ino, host("file").st_ino, "the same file");
    CHECK_U64(rpc(RENAMEAT, "dsds", ROOT, "file", 2u, "moved"), 0, "Trenameat");
    CHECK_U64(host("dir/moved").st_ino, host("dir/hard").st_ino, "moved");
    CHECK_U64(host("file").st_mode, 0, "not copied");
    CHECK_U64(rpc(RENAMEAT, "dsds", 2u, "moved", 2u, "inner"), 0, "onto another file");
    CHECK_U64(host("dir/inner").st_ino, host("dir/hard").st_ino, "replaces it");
    CHECK_U64(-rpc(UNLINKAT, "dsd", ROOT, "dir", 0x200u), ENOTEMPTY, "a directory in use");
    CHECK_U64(-rpc(UNLINKAT, "dsd", ROOT, "dir", 0u), EISDIR, "a directory as a file");
    CHECK_U64(-rpc(UNLINKAT, "dsd", 2u, "hard", 0x200u), ENOTDIR, "a file as a directory");
    CHECK_U64(-rpc(UNLINKAT, "dsd", 2u, "hard", 0x400u), EINVAL, "an unknown flag");
    CHECK_U64(rpc(UNLINKAT, "dsd", 2u, "sub", 0x200u), 0, "an empty directory");
    CHECK_U64(rpc(UNLINKAT, "dsd", 2u, "hard", 0u), 0, "a file");
    CHECK_U64(host("dir/hard").st_mode, 0, "gone");
    CHECK_U64(-rpc(UNLINKAT, "dsd", ROOT, "nothing", 0u), ENOENT, "nothing");
    CHECK_U64(-rpc(UNLINKAT, "dsd", 2u, "../p", 0u), EINVAL, "a path");
    CHECK_U64(hostdir_fds(), g_base + 2, "new files keep no fd");
    T_CASE("a file created by another guest user");
    attach(10, 7);
    CHECK_U64(-rpc(MKDIR, "dsdd", 10u, "u", 0755u, 0u), EPERM, "Tmkdir");
    CHECK_U64(-rpc(MKNOD, "dsdddd", 10u, "u", S_IFREG | 0644u, 0u, 0u, 0u), EPERM, "Tmknod");
    CHECK_U64(-rpc(SYMLINK, "dssd", 10u, "u", "x", 0u), EPERM, "Tsymlink");
    walk(10, 11, "dir");
    CHECK_U64(-rpc(LCREATE, "dsddd", 11u, "u", 1u, 0644u, 0u), EPERM, "the user goes with a walk");
    CHECK_U64(-rpc(MKDIR, "dsdd", ROOT, "u", 0755u, 7u), EPERM, "another group");
    CHECK_U64(host("u").st_mode, 0, "nothing was created");
    attach(12, ~0u);
    CHECK_U64(rpc(MKDIR, "dsdd", 12u, "any", 0755u, 0u), 13, "a client that does not say who");
}

/* 本进程里以同步写方式打开的 fd 数，flag 是 O_SYNC 或 O_DSYNC */
static unsigned sync_fds(int flag)
{
    unsigned n = 0;
    int fd, f;

    for (fd = 3; fd < 200; fd++) {
        f = fcntl(fd, F_GETFL);
        n += f >= 0 && (f & O_SYNC) == flag;
    }
    return n;
}

static void test_open(void)
{
    fresh();
    T_CASE("Tlopen and Tlcreate");
    walk(ROOT, 2, "");
    CHECK_U64(rpc(LCREATE, "dsddd", 2u, "io", 2u | 0100 | 0200, 0640u, 0u), 17, "Tlcreate");
    CHECK_U64(g_body[0], 0, "the qid of a file");
    CHECK_U64(BODY(5, 8), host("io").st_ino, "the new one");
    CHECK_U64(BODY(13, 4), 0, "iounit is up to the client");
    CHECK_U64(host("io").st_mode, S_IFREG | 0640, "mode");
    rpc(GETATTR, "dq", 2u, Q(0));
    CHECK_U64(BODY(13, 8), host("io").st_ino, "the fid is now the file");
    CHECK_U64(do_write(2, 0, "data", 4), 4, "open for writing");
    CHECK_U64(-rpc(LOPEN, "dd", 2u, 0u), EINVAL, "open twice");
    CHECK_U64(-rpc(LCREATE, "dsddd", 2u, "x", 2u, 0640u, 0u), EINVAL, "create in an open fid");
    walk(ROOT, 3, "");
    CHECK_U64(-rpc(LCREATE, "dsddd", 3u, "io", 2u | 0200, 0640u, 0u), EEXIST, "O_EXCL");
    rpc(GETATTR, "dq", 3u, Q(0));
    CHECK_U64(BODY(13, 8), host(".").st_ino, "a failure leaves the fid alone");
    CHECK_U64(rpc(LCREATE, "dsddd", 3u, "io", 0u, 0640u, 0u), 17, "without it, the old file");
    CHECK_U64(-do_write(3, 0, "x", 1), EBADF, "read only");
    CHECK_U64(host("io").st_size, 4, "not truncated");
    clunk(3);
    walk(ROOT, 3, "io");
    CHECK_U64(-do_read(READ, 3, 0, 4), EBADF, "a fid that is not open");
    CHECK_U64(-do_write(3, 0, "x", 1), EBADF, "cannot be written");
    CHECK_U64(-rpc(FSYNC, "dd", 3u, 0u), EBADF, "or synced");
    CHECK_U64(rpc(LOPEN, "dd", 3u, 1u | 01000), 17, "O_TRUNC");
    CHECK_U64(host("io").st_size, 0, "size");
    CHECK_U64(-do_read(READ, 3, 0, 4), EBADF, "write only");
    CHECK_U64(clunk(3), 0, "Tclunk");
    CHECK_U64(hostdir_fds(), g_base + 2, "closes the file");
    CHECK_U64(-walk(3, 4, ""), EBADF, "and gives the fid back");
    walk(ROOT, 3, "dir");
    CHECK_U64(-rpc(LOPEN, "dd", 3u, 2u), EISDIR, "a directory for writing");
    clunk(3);
    T_CASE("synchronous files");
    walk(ROOT, 3, "io");
    CHECK_U64(sync_fds(O_SYNC) + sync_fds(O_DSYNC), 0, "before");
    rpc(LOPEN, "dd", 3u, 1u | 04010000);
    CHECK_U64(sync_fds(O_SYNC), 1, "O_SYNC");
    clunk(3);
    walk(ROOT, 3, "io");
    rpc(LOPEN, "dd", 3u, 1u | 010000);
    CHECK_U64(sync_fds(O_DSYNC), 1, "O_DSYNC");
    clunk(3);
    CHECK_U64(rpc(FSYNC, "dd", 2u, 0u), 0, "Tfsync");
    CHECK(g_slow, "may take long");
    CHECK_U64(rpc(FSYNC, "dd", 2u, 1u), 0, "fdatasync");
    CHECK_U64(do_write(2, 0, "x", 1), 1, "Twrite");
    CHECK(!g_slow, "does not wait for the disk");
}

static void test_io(void)
{
    static uint8_t data[1 << 20], back[1 << 20];
    const uint32_t most = (1 << 20) - 24;
    unsigned i;
    char p[200];
    int fd;

    for (i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 31 + (i >> 9));
    fresh();
    T_CASE("Twrite and Tread");
    g_room = 1 << 20;
    walk(ROOT, 2, "");
    rpc(LCREATE, "dsddd", 2u, "io", 2u, 0644u, 0u);
    CHECK_U64(do_write(2, 0, data, most), most, "almost 1 MiB");
    snprintf(p, sizeof(p), "%s/io", g_share);
    fd = open(p, O_RDONLY);
    CHECK(read(fd, back, sizeof(back)) == most && !memcmp(back, data, most), "on the host");
    close(fd);
    CHECK_U64(do_read(READ, 2, 0, most), most, "read it back");
    CHECK(!memcmp(g_body + 4, data, most), "the same bytes");
    CHECK_U64(do_read(READ, 2, 12345, 777), 777, "from the middle");
    CHECK(!memcmp(g_body + 4, data + 12345, 777), "the right ones");
    CHECK_U64(do_read(READ, 2, most - 10, 100), 10, "across the end");
    CHECK_U64(do_read(READ, 2, most, 100), 0, "at the end");
    CHECK_U64(-do_read(READ, 2, 1ull << 63, 100), EINVAL, "a negative offset");
    CHECK_U64(-do_write(2, 1ull << 63, "x", 1), EINVAL, "when writing too");
    CHECK_U64(do_write(2, 5, "xyz", 3), 3, "in the middle");
    do_read(READ, 2, 4, 5);
    CHECK(g_body[4] == data[4] && !memcmp(g_body + 5, "xyz", 3) && g_body[8] == data[8],
          "only those bytes changed");
    CHECK_U64(do_write(2, 0, "", 0), 0, "nothing");
    CHECK_U64(-rpc(WRITE, "dqds", 2u, Q(0), 100u, "short"), EINVAL, "less data than count says");
    CHECK_U64(host("io").st_size, most, "size");
    T_CASE("a count larger than the reply");
    g_room = 1000;
    CHECK_U64(do_read(READ, 2, 0, 50000), 1000 - HDR - 4, "the buffer is the limit");
    CHECK_U64(do_read(READ, 2, 0, ~0u), 1000 - HDR - 4, "any count");
    version(8192);
    attach(ROOT, 0);
    walk(ROOT, 2, "io");
    rpc(LOPEN, "dd", 2u, 0u);
    g_room = 100000;
    CHECK_U64(do_read(READ, 2, 0, 50000), 8192 - HDR - 4, "msize is the limit");

    T_CASE("append");
    g_room = 8192;
    walk(ROOT, 3, "file");
    rpc(LOPEN, "dd", 3u, 1u | 02000);
    sh("printf HOST >> file");
    do_write(3, 6, "GUEST", 5);
    CHECK_U64(host("file").st_size, 6 + 4 + 5, "the guest did not overwrite the host");
    walk(ROOT, 4, "file");
    rpc(LOPEN, "dd", 4u, 2u | 02000);
    do_write(4, 0, "page", 4);
    CHECK_U64(host("file").st_size, 6 + 4 + 5, "a page written back is not appended");
    do_read(READ, 4, 0, 15);
    CHECK(!memcmp(g_body + 4, "pageo\nHOSTGUEST", 15), "it goes where it belongs");
}

static void test_directories(void)
{
    unsigned seen[600] = { 0 }, others = 0, bad = 0, i, at;
    uint64_t next = 0, ino, len;
    int r;

    fresh();
    sh("mkdir many && cd many && for i in $(seq 0 599); do : > e$i; done; mkdir d; ln -s x s");
    walk(ROOT, 2, "many");
    CHECK_U64(-do_read(READDIR, 2, 0, 100), EBADF, "not open");
    rpc(LOPEN, "dd", 2u, 0u);
    T_CASE("Treaddir");
    while ((r = do_read(READDIR, 2, next, 4096)) > 0) {
        for (at = 4; at < (unsigned)r + 4; at += 24 + (unsigned)len) {
            char name[64] = "", path[80];

            ino = BODY(at + 5, 8);
            next = BODY(at + 13, 8);
            len = BODY(at + 22, 2);
            memcpy(name, g_body + at + 24, len < 63 ? len : 63);
            snprintf(path, sizeof(path), "many/%s", name);
            if (name[0] == 'e')
                seen[strtoul(name + 1, NULL, 10) % 600]++;
            else
                others++;
            bad += strcmp(name, "..") && host(path).st_ino != ino;
            bad += g_body[at] != (name[0] == 'e' ? 0 : name[0] == 's' ? 0x02 : 0x80);
            bad += g_body[at + 21] !=
                   (name[0] == 'e' ? DT_REG : name[0] == 's' ? DT_LNK : DT_DIR);
        }
        CHECK_U64(at, r + 4, "whole records");
    }
    CHECK_U64(r, 0, "the end");
    CHECK_U64(others, 4, ". .. d s");
    CHECK_U64(bad, 0, "wrong inode numbers or types");
    for (i = 0; i < 600; i++)
        bad += seen[i] != 1;
    CHECK_U64(bad, 0, "names not listed exactly once");
    CHECK_U64(hostdir_fds(), g_base + 2, "listing creates no nodes");
    CHECK_U64(-do_read(READDIR, 2, 0, 24), EINVAL, "no room for one entry");
    CHECK(do_read(READDIR, 2, 0, 4096) > 0, "again from the start");
    g_room = 100;
    CHECK(do_read(READDIR, 2, 0, 4096) > 0, "a small buffer");
    g_room = 8192;
    CHECK_U64(-do_read(READ, 2, 0, 100), EISDIR, "Tread on a directory");
    CHECK_U64(rpc(FSYNC, "dd", 2u, 0u), 0, "Tfsync on a directory");
    walk(ROOT, 3, "file");
    rpc(LOPEN, "dd", 3u, 0u);
    CHECK_U64(-do_read(READDIR, 3, 0, 4096), EBADF, "Treaddir on a file");
    CHECK_U64(-rpc(LCREATE, "dsddd", 2u, "x", 1u, 0644u, 0u), EINVAL, "create in an open one");
    CHECK_U64(host("many/x").st_mode, 0, "does nothing");
}

static void test_misc(void)
{
    struct p9_server *was;

    fresh();
    T_CASE("Tstatfs");
    CHECK_U64(rpc(STATFS, "d", ROOT), 60, "Rstatfs");
    CHECK_U64(BODY(0, 4), 0x01021997, "type");
    CHECK(BODY(4, 4) >= 512, "block size");
    CHECK(BODY(8, 8) >= BODY(16, 8) && BODY(16, 8) >= BODY(24, 8), "blocks, free, available");
    CHECK_U64(BODY(56, 4), 255, "name length");
    T_CASE("locks are local to the guest");
    walk(ROOT, 2, "file");
    rpc(LOPEN, "dd", 2u, 2u);
    CHECK_U64(rpc(LOCK, "dbdqqds", 2u, 1u, 1u, Q(0), Q(0), 77u, "guest"), 1, "Tlock");
    CHECK_U64(g_body[0], 0, "success");
    CHECK_U64(rpc(GETLOCK, "dbqqds", 2u, 1u, Q(5), Q(6), 77u, "guest"), 28, "Tgetlock");
    CHECK_U64(g_body[0], 2, "nobody holds it");
    CHECK_U64(BODY(1, 8), 5, "start");
    CHECK_U64(BODY(9, 8), 6, "length");
    CHECK_U64(BODY(17, 4), 77, "process");
    CHECK(!memcmp(g_body + 21, "\x05\0guest", 7), "client");
    g_room = HDR + 27;
    CHECK_U64(-rpc(GETLOCK, "dbqqds", 2u, 1u, Q(5), Q(6), 77u, "guest"), EINVAL, "no room");
    g_room = 8192;

    T_CASE("device nodes are shown, not opened");
    was = g_s;
    g_s = p9_server_new("/dev", 0, "dev");
    if (!g_s || version(8192) < 0 || attach(ROOT, 0) < 0)
        exit(2);
    CHECK_U64(walk(ROOT, 2, "null"), 1, "null");
    rpc(GETATTR, "dq", 2u, Q(0));
    CHECK_U64(BODY(21, 4) & S_IFMT, S_IFCHR, "type");
    CHECK_U64(BODY(41, 8), 1 << 8 | 3, "1:3 in the kernel's encoding");
    CHECK_U64(-rpc(LOPEN, "dd", 2u, 2u), ENXIO, "Tlopen");
    CHECK_U64(-walk(ROOT, 3, "pts"), EXDEV, "another mount");
    p9_server_free(g_s);
    g_s = was;
}

/* 每种请求的参数，f 是一个 fid，D 是一段数据，其余同 add_args */
static const struct { uint8_t type; const char *fmt; } g_shape[] = {
    { STATFS, "f" }, { LOPEN, "fd" }, { LCREATE, "fsddd" }, { SYMLINK, "fssd" },
    { MKNOD, "fsdddd" }, { READLINK, "f" }, { GETATTR, "fq" }, { SETATTR, "fddddqqqqq" },
    { READDIR, "fqd" }, { FSYNC, "fd" }, { LOCK, "fbdqqds" }, { GETLOCK, "fbqqds" },
    { LINK, "ffs" }, { MKDIR, "fsdd" }, { RENAMEAT, "fsfs" }, { UNLINKAT, "fsd" },
    { ATTACH, "ddssd" }, { FLUSH, "w" }, { WALK, "ffws" }, { WALK, "ffwss" }, { WALK, "ffw" },
    { READ, "fqd" }, { WRITE, "fqD" }, { CLUNK, "f" },
};
#define SHAPES (sizeof(g_shape) / sizeof(g_shape[0]))

static const char *random_name(void)
{
    static const char *const names[] = { "file", "dir", "inner", "new", "file", "dir", "..", ".",
                                         "../canary", "/", "up", "", "link", "l", "d" };

    return names[rand() % 15];
}

static uint64_t random_int(void)
{
    static const uint64_t v[] = { 0, 1, 2, 0x200, S_IFREG | 0755, ~0ull, 1ull << 63, INT64_MAX,
                                  0xffffffff, 02000, 01000, 0x80000000 };

    return rand() % 3 ? v[(unsigned)rand() % 12] : (uint64_t)rand() % 5000;
}

/* 拼一条请求并发出，成功时返回 true。八分之一的形状是错的 */
static bool random_request(uint8_t type, const char *fmt)
{
    static const uint8_t zero[300];
    size_t room = rand() % 8 ? 4096 : (size_t)rand() % 300;
    uint32_t n;

    if (rand() % 8 == 0)
        fmt = g_shape[(unsigned)rand() % SHAPES].fmt;
    begin(type);
    for (; *fmt; fmt++) {
        switch (*fmt) {
        /* 1 是根目录，不被收回时总能用；fid 只有几个，撞上正在使用的也常见 */
        case 'f': add_int(rand() % 3 ? 1 + (unsigned)rand() % 8 : 1, 4); break;
        case 'b': add_int(random_int(), 1); break;
        case 'w': add_int(rand() % 4 ? strlen(fmt) - 1 : random_int(), 2); break;
        case 'd': add_int(rand() % 3 ? random_int() : NOFID, 4); break;
        case 'q': add_int(random_int(), 8); break;
        case 's': add_str(random_name()); break;
        case 'D':
            n = (uint32_t)rand() % 300;
            add_int(n + (rand() % 20 == 0), 4);
            add(zero, n);
            break;
        }
    }
    n = (uint32_t)g_req_len + (rand() % 50 == 0);
    memcpy(g_req, &n, 4);
    return raw(g_req_len, room) >= (int)HDR && g_rep[4] != LERROR;
}

/* 任何一条请求都不该碰到共享目录旁边的哨兵，也不该留下还不掉的 fd；内存错误由
 * sanitizer 报。每种请求至少成功过一次，说明随机请求没有全被挡在门口。请求会把目录改
 * 乱、把 fid 收回，所以每轮很短，用一个新的共享目录 */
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
        for (i = 0; i < 30 * SHAPES; i++) {
            /* 根目录可能被收回，或者改指了别的 */
            if (i % 100 == 0) {
                clunk(ROOT);
                attach(ROOT, 0);
                walk(ROOT, 2, "file");
                rpc(LOPEN, "dd", 2u, 2u);
                walk(ROOT, 3, "");
                rpc(LOPEN, "dd", 3u, 0u);
            }
            ok[i % SHAPES] += random_request(g_shape[i % SHAPES].type, g_shape[i % SHAPES].fmt);
        }
        CHECK(stat(p, &st) == 0 && st.st_size == 5 && st.st_nlink == 1 &&
              st.st_mode == (S_IFREG | 0644), "the canary changed");
        p9_server_reset(g_s);
        CHECK_U64(hostdir_fds(), g_base, "fds");
    }
    for (i = 0; i < SHAPES; i++)
        if (!ok[i]) {
            printf("       type %u (%s) never succeeded\n", g_shape[i].type, g_shape[i].fmt);
            missing++;
        }
    CHECK_U64(missing, 0, "messages the random requests never get through");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    srand(1);
    share_begin();
    test_session();
    test_shapes();
    test_walk();
    test_fid_limit();
    test_attributes();
    test_names();
    test_open();
    test_io();
    test_directories();
    test_misc();
    test_random();
    p9_server_free(g_s);
    share_end();
    return T_SUMMARY();
}
