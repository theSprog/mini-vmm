/* tests/unit/hostdir_test.c — 代替 guest 访问一个 host 目录
 *
 * 链接真实的 hostdir.c，目录是现场建的临时目录。判据是 POSIX 的文件语义，用普通的
 * 系统调用从旁边核对；“出不去”的判据是共享目录旁边的哨兵：share/ 和 outside/ 是
 * 兄弟目录，任何用例都不该读到或改动 outside/。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

#include "vmm.h"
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

static char g_tmp[64];
static struct hostdir g_d;
static const struct hostcred ROOT;

static void sh(const char *fmt, ...)
{
    char cmd[600];
    va_list ap;
    int n = snprintf(cmd, sizeof(cmd), "set -e; cd %s; ", g_tmp);

    va_start(ap, fmt);
    vsnprintf(cmd + n, sizeof(cmd) - (size_t)n, fmt, ap);
    va_end(ap);
    if (system(cmd) != 0) {
        fprintf(stderr, "failed: %s\n", cmd);
        exit(2);
    }
}

static const char *path(const char *rel)
{
    static char p[2][400];
    static int i;

    i ^= 1;
    snprintf(p[i], sizeof(p[i]), "%s/%s", g_tmp, rel);
    return p[i];
}

static mode_t mode_of(const char *rel)
{
    struct stat st;

    return lstat(path(rel), &st) == 0 ? st.st_mode : 0;
}

static bool exists(const char *rel) { return mode_of(rel) != 0; }

static void fresh(void)
{
    if (g_d.root)
        hostdir_close(&g_d);
    sh("rm -rf share outside; mkdir -p share/dir outside; "
       "echo secret > outside/secret; echo hello > share/file");
    if (hostdir_open(&g_d, path("share"), 0, "fs") != VMM_OK)
        exit(2);
}

static struct hostnode *look(struct hostnode *dir, const char *name)
{
    struct hostnode *n = NULL;
    int r = hostdir_lookup(&g_d, dir, name, &n);

    CHECK(r == 0, "lookup %s: %s", name, strerror(-r));
    if (r != 0)
        exit(t_finish());
    return n;
}

/* ------------------------------------------------------------------ */

static void test_names(void)
{
    static char longname[300];
    const char *bad[] = { "", ".", "..", "a/b", "/etc", "../outside/secret", "dir/..", "file/" };
    struct hostnode *f, *n = NULL;
    unsigned i;

    fresh();
    f = look(g_d.root, "file");
    T_CASE("a name is one component");
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK_U64(-hostdir_lookup(&g_d, g_d.root, bad[i], &n), EINVAL, "lookup '%s'", bad[i]);
        CHECK_U64(-hostdir_create(&g_d, g_d.root, bad[i], O_RDWR, 0600, ROOT, &n), EINVAL,
                  "create '%s'", bad[i]);
        CHECK_U64(-hostdir_mkdir(&g_d, g_d.root, bad[i], 0700, ROOT, &n), EINVAL, "mkdir '%s'",
                  bad[i]);
        CHECK_U64(-hostdir_mknod(&g_d, g_d.root, bad[i], S_IFREG | 0600, ROOT, &n), EINVAL,
                  "mknod '%s'", bad[i]);
        CHECK_U64(-hostdir_symlink(&g_d, g_d.root, bad[i], "x", ROOT, &n), EINVAL, "symlink '%s'",
                  bad[i]);
        CHECK_U64(-hostdir_link(&g_d, f, g_d.root, bad[i]), EINVAL, "link '%s'", bad[i]);
        CHECK_U64(-hostdir_unlink(g_d.root, bad[i], false), EINVAL, "unlink '%s'", bad[i]);
        CHECK_U64(-hostdir_unlink(g_d.root, bad[i], true), EINVAL, "rmdir '%s'", bad[i]);
        CHECK_U64(-hostdir_rename(g_d.root, bad[i], g_d.root, "x", 0), EINVAL, "rename from '%s'",
                  bad[i]);
        CHECK_U64(-hostdir_rename(g_d.root, "file", g_d.root, bad[i], 0), EINVAL, "rename to '%s'",
                  bad[i]);
    }
    CHECK_U64(-hostdir_create(&g_d, g_d.root, "../outside/new", O_RDWR, 0600, ROOT, &n), EINVAL,
              "create outside");
    CHECK(!exists("outside/new") && exists("outside/secret"), "outside changed");
    memset(longname, 'n', 256);
    CHECK_U64(-hostdir_lookup(&g_d, g_d.root, longname, &n), ENAMETOOLONG, "256 bytes");
    longname[255] = 0;
    CHECK_U64(-hostdir_lookup(&g_d, g_d.root, longname, &n), ENOENT, "255 bytes");
    hostdir_put(&g_d, f);
}

static void test_symlinks(void)
{
    struct hostnode *l, *n;
    char buf[64];

    fresh();
    sh("ln -s ../outside share/out; ln -s ../outside/secret share/key; ln -s nowhere share/new");
    T_CASE("a symbolic link is handed over, not followed");
    l = look(g_d.root, "out");
    CHECK_U64(l->type, S_IFLNK, "the link itself");
    CHECK_U64(hostdir_readlink(l, buf, sizeof(buf)), 10, "its length");
    CHECK(!memcmp(buf, "../outside", 10), "its target");
    CHECK_U64(-hostdir_lookup(&g_d, l, "secret", &n), ENOTDIR, "walking through it");
    CHECK_U64(-hostdir_open_fd(&g_d, l, O_RDONLY), ELOOP, "opening it");
    CHECK_U64(-hostdir_mkdir(&g_d, l, "x", 0700, ROOT, &n), ENOTDIR, "mkdir in it");
    hostdir_put(&g_d, l);
    l = look(g_d.root, "key");
    CHECK_U64(-hostdir_open_fd(&g_d, l, O_RDONLY), ELOOP, "opening the link to a file");
    CHECK_U64(-hostdir_truncate(&g_d, l, 0), EINVAL, "truncating it");
    CHECK_U64(-hostdir_chmod(&g_d, l, 0777), EOPNOTSUPP, "chmod");
    CHECK_U64(hostdir_link(&g_d, l, g_d.root, "key2"), 0, "a hard link to it");
    CHECK_U64(mode_of("share/key2") & S_IFMT, S_IFLNK, "links the link");
    hostdir_put(&g_d, l);
    T_CASE("creating through a dangling link");
    CHECK_U64(-hostdir_create(&g_d, g_d.root, "new", O_RDWR | O_EXCL, 0600, ROOT, &n), EEXIST,
              "O_EXCL");
    CHECK_U64(-hostdir_create(&g_d, g_d.root, "new", O_RDWR, 0600, ROOT, &n), ELOOP, "no O_EXCL");
    CHECK(!exists("share/nowhere"), "the target was created");
}

static void test_mounts(void)
{
    struct hostnode *n;
    struct hostdir d;
    struct stat st;

    T_CASE("another mount is refused");
    if (hostdir_open(&d, "/", 0, "fs") != VMM_OK)
        exit(2);
    CHECK_U64(-hostdir_lookup(&d, d.root, "proc", &n), EXDEV, "/proc");
    T_CASE("owners the guest does not have show as nobody");
    CHECK_U64(hostdir_stat(&d, d.root, &st), 0, "stat /");
    CHECK_U64(st.st_uid, geteuid() == 0 ? 0 : HOSTDIR_NOBODY, "uid of /");
    CHECK_U64(st.st_gid, getegid() == 0 ? 0 : HOSTDIR_NOBODY, "gid of /");
    hostdir_close(&d);

    T_CASE("device nodes are not opened");
    if (hostdir_open(&d, "/dev", 0, "fs") != VMM_OK || hostdir_lookup(&d, d.root, "null", &n) != 0)
        exit(2);
    CHECK_U64(-hostdir_open_fd(&d, n, O_RDWR), ENXIO, "/dev/null");
    hostdir_close(&d);
    T_CASE("what cannot be shared");
    CHECK(hostdir_open(&d, path("share/file"), 0, "fs") != VMM_OK, "a file");
    CHECK(hostdir_open(&d, path("none"), 0, "fs") != VMM_OK, "a missing directory");
    CHECK(strstr(g_last_log, "cannot share") && strstr(g_last_log, "No such file"), "log: %s",
          g_last_log);
}

static void test_nodes(void)
{
    unsigned base, i;
    struct hostnode *a, *b, *many[300];
    char name[16];

    fresh();
    base = hostdir_fds();
    T_CASE("one node per inode");
    sh("ln share/file share/dir/hard");
    a = look(g_d.root, "file");
    b = look(g_d.root, "dir");
    CHECK(a != b, "two inodes");
    CHECK_U64(b->type, S_IFDIR, "type");
    CHECK_U64(hostdir_fds(), base + 2, "fds");
    many[0] = look(b, "hard");
    CHECK_PTR(many[0], a, "a hard link is the same node");
    CHECK_U64(hostdir_fds(), base + 2, "without another fd");
    hostdir_put(&g_d, a);
    CHECK_U64(hostdir_fds(), base + 2, "still referenced");
    T_CASE("a node follows its inode, not its name");
    sh("mv share/file outside/gone; rm share/dir/hard; echo impostor > share/file");
    i = (unsigned)hostdir_open_fd(&g_d, a, O_RDONLY);
    CHECK(read((int)i, name, 5) == 5 && !memcmp(name, "hello", 5), "reads the old file");
    hostdir_close_fd((int)i);
    sh("mv share/dir share/elsewhere; echo x > share/elsewhere/x");
    many[0] = look(b, "x");
    hostdir_put(&g_d, many[0]);
    hostdir_put(&g_d, a);
    hostdir_put(&g_d, b);
    CHECK_U64(hostdir_fds(), base, "all released");
    T_CASE("many nodes stay apart");
    sh("cd share && for i in $(seq 0 299); do : > n$i; done");
    for (i = 0; i < 300; i++) {
        snprintf(name, sizeof(name), "n%u", i);
        many[i] = look(g_d.root, name);
    }
    for (i = 0; i < 300; i++) {
        snprintf(name, sizeof(name), "n%u", i);
        a = look(g_d.root, name);
        CHECK_PTR(a, many[i], "%s", name);
        hostdir_put(&g_d, a);
    }
    CHECK_U64(hostdir_fds(), base + 300, "one fd each");
    hostdir_close(&g_d);
    g_d.root = NULL;
    CHECK_U64(hostdir_fds(), 0, "close releases nodes still referenced");
}

static void test_open(void)
{
    struct hostnode *n, *f;
    int fd;

    fresh();
    T_CASE("open flags");
    f = look(g_d.root, "file");
    fd = hostdir_open_fd(&g_d, f, O_RDWR | O_APPEND | O_DIRECT | O_NONBLOCK | O_CREAT | O_EXCL);
    CHECK(fd >= 0, "open: %s", strerror(-fd));
    CHECK_U64(fcntl(fd, F_GETFL) & (O_ACCMODE | O_APPEND | O_DIRECT | O_NONBLOCK), O_RDWR,
              "only the access mode is kept");
    CHECK_U64(fcntl(fd, F_GETFD), FD_CLOEXEC, "close on exec");
    hostdir_close_fd(fd);
    fd = hostdir_open_fd(&g_d, f, O_WRONLY | O_TRUNC | O_SYNC);
    CHECK((fcntl(fd, F_GETFL) & O_SYNC) == O_SYNC, "O_SYNC");
    CHECK_U64(lseek(fd, 0, SEEK_END), 0, "O_TRUNC");
    hostdir_close_fd(fd);
    hostdir_put(&g_d, f);

    T_CASE("a FIFO is never opened");
    if (mkfifo(path("share/fifo"), 0600) != 0)
        exit(2);
    n = look(g_d.root, "fifo");
    CHECK_U64(-hostdir_open_fd(&g_d, n, O_RDONLY), ENXIO, "open");
    CHECK_U64(-hostdir_create(&g_d, g_d.root, "fifo", O_RDWR, 0600, ROOT, &f), ENXIO, "create");
    CHECK_U64(-hostdir_truncate(&g_d, n, 0), EINVAL, "truncate");
    hostdir_put(&g_d, n);
}

static void test_create(void)
{
    struct hostcred user = { 7, 0 }, group = { 0, 8 };
    struct hostnode *n = NULL, *m;
    unsigned base;
    int fd;

    fresh();
    base = hostdir_fds();
    umask(077);
    T_CASE("the mode is the guest's, whatever the VMM's umask");
    fd = hostdir_create(&g_d, g_d.root, "new", O_WRONLY, 0666, ROOT, &n);
    CHECK(fd >= 0, "create: %s", strerror(-fd));
    CHECK_U64(mode_of("share/new"), S_IFREG | 0666, "file");
    m = look(g_d.root, "new");
    CHECK_PTR(m, n, "the node of the new file");
    hostdir_put(&g_d, m);
    hostdir_put(&g_d, n);
    CHECK_U64(hostdir_mkdir(&g_d, g_d.root, "d", 01777, ROOT, &n), 0, "mkdir");
    CHECK_U64(mode_of("share/d"), S_IFDIR | 01777, "directory");
    hostdir_put(&g_d, n);
    CHECK_U64(hostdir_mknod(&g_d, g_d.root, "p", S_IFIFO | 0622, ROOT, &n), 0, "mknod");
    CHECK_U64(mode_of("share/p"), S_IFIFO | 0622, "FIFO");
    hostdir_put(&g_d, n);
    CHECK_U64(hostdir_symlink(&g_d, g_d.root, "l", "/etc/passwd", ROOT, &n), 0, "symlink");
    CHECK_U64(mode_of("share/l") & S_IFMT, S_IFLNK, "link");
    hostdir_put(&g_d, n);
    CHECK_U64(umask(022), 077, "the umask is restored");

    T_CASE("create on an existing file");
    CHECK_U64(-hostdir_create(&g_d, g_d.root, "new", O_RDWR | O_EXCL, 0600, ROOT, &n), EEXIST,
              "O_EXCL");
    CHECK_U64(-hostdir_create(&g_d, g_d.root, "d", O_RDWR, 0600, ROOT, &n), EISDIR, "a directory");
    if (write(fd, "data", 4) != 4)
        exit(2);
    hostdir_close_fd(fd);
    fd = hostdir_create(&g_d, g_d.root, "new", O_RDWR, 0600, ROOT, &n);
    CHECK_U64(lseek(fd, 0, SEEK_END), 4, "opens it");
    CHECK_U64(mode_of("share/new"), S_IFREG | 0666, "and keeps its mode");
    hostdir_close_fd(fd);
    hostdir_put(&g_d, n);

    T_CASE("owners that do not exist on the host are refused");
    CHECK_U64(-hostdir_create(&g_d, g_d.root, "u", O_RDWR, 0600, user, &n), EPERM, "create");
    CHECK_U64(-hostdir_mkdir(&g_d, g_d.root, "u", 0700, group, &n), EPERM, "mkdir");
    CHECK_U64(-hostdir_mknod(&g_d, g_d.root, "u", S_IFREG | 0600, user, &n), EPERM, "mknod");
    CHECK_U64(-hostdir_symlink(&g_d, g_d.root, "u", "x", group, &n), EPERM, "symlink");
    CHECK(!exists("share/u"), "nothing was created");
    T_CASE("no device nodes");
    CHECK_U64(-hostdir_mknod(&g_d, g_d.root, "u", S_IFCHR | 0600, ROOT, &n), EPERM, "character");
    CHECK_U64(-hostdir_mknod(&g_d, g_d.root, "u", S_IFBLK | 0600, ROOT, &n), EPERM, "block");
    CHECK(!exists("share/u"), "nothing was created");
    CHECK_U64(hostdir_fds(), base, "no fd is left");
}

/* 别的线程同时新建的文件不受 begin_new 里那次 umask(0) 影响 */
static volatile bool g_stop;

static void *creator(void *arg)
{
    struct hostnode *n;

    (void)arg;
    while (!g_stop) {
        if (hostdir_mkdir(&g_d, g_d.root, "race", 0777, ROOT, &n) == 0)
            hostdir_put(&g_d, n);
        hostdir_unlink(g_d.root, "race", true);
    }
    return NULL;
}

static void test_umask_is_private(void)
{
    pthread_t t;
    unsigned i, wrong = 0;

    fresh();
    T_CASE("other threads keep their umask");
    umask(022);
    g_stop = false;
    pthread_create(&t, NULL, creator, NULL);
    while (!exists("share/race"))
        ;
    for (i = 0; i < 20000; i++) {
        mode_t m = umask(022);

        wrong += m != 022;
    }
    g_stop = true;
    pthread_join(t, NULL);
    CHECK_U64(wrong, 0, "times the umask of this thread was not its own");
}

static void test_attributes(void)
{
    struct timespec ts[2] = { { 1000, 5 }, { .tv_nsec = UTIME_OMIT } };
    struct hostnode *f;
    struct stat st, was;

    fresh();
    f = look(g_d.root, "file");
    T_CASE("the VMM's user is root in the guest");
    CHECK_U64(hostdir_stat(&g_d, f, &st), 0, "stat");
    CHECK_U64(st.st_uid, 0, "uid");
    CHECK_U64(st.st_gid, 0, "gid");
    CHECK_U64(st.st_size, 6, "size");
    CHECK_U64(hostdir_chown(&g_d, f, 0, 0), 0, "chown to root");
    CHECK_U64(hostdir_chown(&g_d, f, -1, -1), 0, "chown to nothing");
    CHECK_U64(-hostdir_chown(&g_d, f, 5, -1), EPERM, "chown to another user");
    CHECK_U64(-hostdir_chown(&g_d, f, -1, 5), EPERM, "chown to another group");
    lstat(path("share/file"), &st);
    CHECK_U64(st.st_uid, geteuid(), "the owner on the host");
    T_CASE("mode, times and size");
    CHECK_U64(hostdir_chmod(&g_d, f, S_IFDIR | 04751), 0, "chmod");
    CHECK_U64(mode_of("share/file"), S_IFREG | 04751, "mode");
    lstat(path("share/file"), &was);
    CHECK_U64(hostdir_utimens(f, ts), 0, "utimens");
    lstat(path("share/file"), &st);
    CHECK_U64(st.st_atim.tv_sec, 1000, "atime");
    CHECK_U64(st.st_atim.tv_nsec, 5, "atime, nanoseconds");
    CHECK_U64(st.st_mtim.tv_nsec, was.st_mtim.tv_nsec, "mtime is left alone");
    CHECK_U64(hostdir_truncate(&g_d, f, 3), 0, "shrink");
    lstat(path("share/file"), &st);
    CHECK_U64(st.st_size, 3, "size");
    CHECK_U64(-hostdir_truncate(&g_d, f, 1ull << 63), EINVAL, "a negative size");
    CHECK_U64(-hostdir_truncate(&g_d, g_d.root, 0), EISDIR, "a directory");
    hostdir_put(&g_d, f);
}

static void test_owner(void)
{
    struct hostnode *n = NULL;
    struct hostdir d;
    struct stat st;
    int fd;

    fresh();
    if (hostdir_open(&d, path("share"), 1000, "fs") != VMM_OK)
        exit(2);
    T_CASE("the VMM's user is user 1000 in the guest");
    CHECK_U64(hostdir_stat(&d, d.root, &st), 0, "stat");
    CHECK_U64(st.st_uid, 1000, "uid");
    CHECK_U64(st.st_gid, 1000, "gid");
    CHECK_U64(hostdir_chown(&d, d.root, 1000, 1000), 0, "chown to 1000");
    lstat(path("share"), &st);
    CHECK_U64(st.st_uid, geteuid(), "the owner on the host");
    CHECK_U64(-hostdir_chown(&d, d.root, 0, -1), EPERM, "chown to root");
    CHECK_U64(-hostdir_chown(&d, d.root, -1, 0), EPERM, "chown to the group of root");
    T_CASE("user 1000 and root can create files, nobody else");
    fd = hostdir_create(&d, d.root, "u", O_RDWR | O_EXCL, 0600, (struct hostcred){ 1000, 1000 }, &n);
    CHECK(fd >= 0, "create as 1000: %s", strerror(-fd));
    if (fd >= 0) {
        hostdir_close_fd(fd);
        hostdir_put(&d, n);
    }
    CHECK_U64(hostdir_mkdir(&d, d.root, "r", 0700, (struct hostcred){ 0, 0 }, &n), 0, "as root");
    CHECK_U64(hostdir_stat(&d, n, &st), 0, "stat");
    CHECK_U64(st.st_uid, 1000, "a directory made by root belongs to 1000");
    hostdir_put(&d, n);
    CHECK_U64(-hostdir_mkdir(&d, d.root, "x", 0700, (struct hostcred){ 7, 1000 }, &n), EPERM, "uid 7");
    CHECK_U64(-hostdir_mkdir(&d, d.root, "x", 0700, (struct hostcred){ 1000, 7 }, &n), EPERM, "gid 7");
    hostdir_close(&d);
}

static void test_rename(void)
{
    struct hostnode *dir;

    fresh();
    sh("echo other > share/dir/other");
    dir = look(g_d.root, "dir");
    T_CASE("rename and unlink");
    CHECK_U64(-hostdir_rename(g_d.root, "file", dir, "other", 1), EEXIST, "RENAME_NOREPLACE");
    CHECK_U64(hostdir_rename(g_d.root, "file", dir, "other", 2), 0, "RENAME_EXCHANGE");
    sh("grep -q other share/file && grep -q hello share/dir/other");
    CHECK_U64(-hostdir_rename(g_d.root, "file", dir, "w", 4), EINVAL, "RENAME_WHITEOUT");
    CHECK_U64(hostdir_rename(dir, "other", g_d.root, "file", 0), 0, "replace");
    CHECK(!exists("share/dir/other"), "moved away");
    CHECK_U64(-hostdir_unlink(g_d.root, "dir", false), EISDIR, "unlink a directory");
    CHECK_U64(-hostdir_unlink(g_d.root, "file", true), ENOTDIR, "rmdir a file");
    CHECK_U64(hostdir_unlink(g_d.root, "dir", true), 0, "rmdir");
    CHECK_U64(hostdir_unlink(g_d.root, "file", false), 0, "unlink");
    CHECK(!exists("share/dir") && !exists("share/file"), "both are gone");
    hostdir_put(&g_d, dir);
}

/* 硬限制降下去就升不回来，所以在子进程里做，断言失败用退出码带回来 */
static int fd_limit_child(void)
{
    struct rlimit rl = { 300, 600 };
    struct hostnode *n;
    char name[16];
    int i, r = 0, fd;

    if (setrlimit(RLIMIT_NOFILE, &rl) != 0 || hostdir_open(&g_d, path("share"), 0, "fs") != VMM_OK)
        return 10;
    getrlimit(RLIMIT_NOFILE, &rl);
    if (rl.rlim_cur != 600)
        return 11;
    for (i = 0; i < 600 && r == 0; i++) {
        snprintf(name, sizeof(name), "n%d", i);
        r = hostdir_lookup(&g_d, g_d.root, name, &n);
    }
    if (r != -ENFILE || i < 300)
        return 12;
    fd = open("/dev/null", O_RDONLY);
    if (fd < 0)
        return 13;
    close(fd);
    hostdir_put(&g_d, n);
    return hostdir_lookup(&g_d, g_d.root, "n599", &n) == 0 ? 0 : 14;
}

static void test_fd_limit(void)
{
    int st = 0;
    pid_t pid;

    fresh();
    sh("cd share && for i in $(seq 0 599); do : > n$i; done");
    hostdir_close(&g_d);
    g_d.root = NULL;
    T_CASE("nodes leave fds for the rest of the VMM");
    fflush(stdout);
    pid = fork();
    if (pid == 0)
        _exit(fd_limit_child());
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child status %#x", st);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(60);
    strcpy(g_tmp, "/tmp/hostdir_test.XXXXXX");
    if (!mkdtemp(g_tmp))
        return 2;
    test_names();
    test_symlinks();
    test_mounts();
    test_nodes();
    test_open();
    test_create();
    test_umask_is_private();
    test_attributes();
    test_owner();
    test_rename();
    test_fd_limit();
    sh("rm -rf share outside");
    rmdir(g_tmp);
    return T_SUMMARY();
}
