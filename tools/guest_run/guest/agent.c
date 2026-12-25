/* grun-agent — guest 里的 PID 1：挂好环境，运行测试命令，把输出和结果交给 host，关机
 *
 * 由内核命令行 rdinit= 指定。静态链接，所以不依赖 rootfs 里有什么。任何一步失败都经
 * 控制连接（还没连上时经控制台）报告原因然后关机，让 host 立刻知道是运行器没做成，
 * 而不是等超时。PID 1 退出会让内核 panic，所以每条路径都以关机结束。
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "proto.h"

#define MAX_JOB   (1u << 20)
#define MAX_ARGS  4096

#define RECONNECT_SECONDS 60

static int ctl = -1;

static void power_off(void)
{
    sync();
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}

static int send_frame(char type, const void *data, uint32_t len)
{
    char head[5] = { type };

    memcpy(head + 1, &len, sizeof(len));
    return write_all(ctl, head, sizeof(head)) || write_all(ctl, data, len);
}

/* guest 挂起、或者 vsock 驱动被解绑时，内核会断开所有 vsock 连接，而测试还在继续。驱动什么时候
 * 重新绑上没有可以等的信号，只能重试；时限兜住驱动再也不回来的情况 */
static int reconnect(void)
{
    int tenths;

    close(ctl);
    for (tenths = 0; tenths < RECONNECT_SECONDS * 10; tenths++) {
        ctl = host_connect(PORT_CTL);
        if (ctl >= 0)
            return 0;
        usleep(100000);
    }
    return -1;
}

/* 发到成功为止，连接断了就重连再发一遍。断开时已经写进 socket、还没离开 guest 的帧会丢 */
static int send_frame_again(char type, const void *data, uint32_t len)
{
    while (send_frame(type, data, len))
        if (reconnect())
            return -1;
    return 0;
}

/* host 确认收到之后才返回 */
static int wait_bye(void)
{
    char c;

    return read_all(ctl, &c, 1);
}

__attribute__((noreturn, format(printf, 1, 2)))
static void die(const char *fmt, ...)
{
    char msg[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    fprintf(stderr, "grun-agent: error: %s\n", msg);
    if (ctl >= 0 && !send_frame('F', msg, (uint32_t)strlen(msg)) && wait_bye())
        fprintf(stderr, "grun-agent: error: host closed the control connection\n");
    power_off();
    abort();
}

static void mount_on(const char *src, const char *dir, const char *type,
                     unsigned long flags, const char *opts)
{
    mkdir(dir, 0755);
    if (mount(src, dir, type, flags, opts) && errno != EBUSY)
        die("cannot mount %s on %s: %s", type, dir, strerror(errno));
}

/* 内核没配这个文件系统时测试照常运行，需要它的测试自己会发现 */
static void mount_optional(const char *dir, const char *type)
{
    mkdir(dir, 0755);
    if (mount(type, dir, type, 0, NULL) && errno != EBUSY && errno != ENODEV && errno != ENOENT)
        fprintf(stderr, "grun-agent: cannot mount %s: %s\n", type, strerror(errno));
}

static void copy_file(const char *from, const char *to)
{
    char buf[65536];
    int in = open(from, O_RDONLY | O_CLOEXEC);
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    ssize_t n = -1;

    if (in >= 0 && out >= 0)
        while ((n = read(in, buf, sizeof(buf))) > 0)
            if (write_all(out, buf, (size_t)n))
                break;
    if (n)
        die("cannot copy %s to %s: %s", from, to, strerror(errno));
    close(in);
    close(out);
}

/* /run 上是 tmpfs，grun-sync 放进去：换到 rootfs 之后 initramfs 里的文件就够不着了 */
static void install_sync_tool(const char *root)
{
    char run[64], dir[64], dst[80];

    snprintf(run, sizeof(run), "%s/run", root);
    snprintf(dir, sizeof(dir), "%s/run/grun", root);
    snprintf(dst, sizeof(dst), "%s/run/grun/grun-sync", root);
    mount_on("tmpfs", run, "tmpfs", 0, "mode=0755");
    mkdir(dir, 0755);
    copy_file("/sbin/grun-sync", dst);
}

static void switch_root(void)
{
    static const char *const moved[] = { "proc", "sys", "dev" };
    char from[16], to[32];
    unsigned i;

    mount_on("/dev/vda", "/newroot", "ext4", 0, NULL);
    for (i = 0; i < sizeof(moved) / sizeof(moved[0]); i++) {
        snprintf(from, sizeof(from), "/%s", moved[i]);
        snprintf(to, sizeof(to), "/newroot/%s", moved[i]);
        mount_on(from, to, NULL, MS_MOVE, NULL);
    }
    install_sync_tool("/newroot");
    if (chroot("/newroot") || chdir("/"))
        die("cannot switch to the root filesystem: %s", strerror(errno));
}

static void setup_filesystems(int rootfs)
{
    static const char *const links[][2] = {
        { "/proc/self/fd", "/dev/fd" }, { "/proc/self/fd/0", "/dev/stdin" },
        { "/proc/self/fd/1", "/dev/stdout" }, { "/proc/self/fd/2", "/dev/stderr" },
    };
    unsigned i;

    if (rootfs)
        switch_root();
    else
        install_sync_tool("");
    mount_on("devpts", "/dev/pts", "devpts", 0, NULL);
    mount_on("tmpfs", "/dev/shm", "tmpfs", 0, NULL);
    mount_on("tmpfs", "/tmp", "tmpfs", 0, "mode=1777");
    mount_optional("/sys/fs/cgroup", "cgroup2");
    mount_optional("/sys/kernel/debug", "debugfs");
    for (i = 0; i < sizeof(links) / sizeof(links[0]); i++)
        if (symlink(links[i][0], links[i][1]) && errno != EEXIST)
            die("cannot create %s: %s", links[i][1], strerror(errno));
}

static void mount_share(const char *tag, const char *dir, unsigned long flags)
{
    mount_on(tag, dir, "9p", flags, "trans=virtio,version=9p2000.L,msize=524288,cache=mmap");
}

/* 任务里的字符串按顺序放进 argv，返回个数 */
static int receive_job(char **argv, int max)
{
    uint32_t len;
    char *blob, *p;
    int n = 0;

    if (read_all(ctl, &len, sizeof(len)) || !len || len > MAX_JOB)
        die("cannot read the job from the host");
    blob = malloc(len);
    if (!blob || read_all(ctl, blob, len) || blob[len - 1])
        die("cannot read the job from the host");
    for (p = blob; p < blob + len && n < max - 1; p += strlen(p) + 1)
        argv[n++] = p;
    argv[n] = NULL;
    if (p < blob + len || n < 3)
        die("malformed job from the host");
    return n;
}

static unsigned long long tainted(void)
{
    char buf[32];
    int fd = open("/proc/sys/kernel/tainted", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);

    if (n <= 0)
        die("cannot read /proc/sys/kernel/tainted");
    close(fd);
    buf[n] = 0;
    return strtoull(buf, NULL, 10);
}

static void run_child(char **argv, int out, const sigset_t *old, int programs)
{
    int null = open("/dev/null", O_RDONLY);

    setsid();
    sigprocmask(SIG_SETMASK, old, NULL);
    dup2(null, 0);
    dup2(out, 1);
    dup2(out, 2);
    if (chdir(programs ? "/programs" : "/tmp"))
        perror("grun-agent: chdir");
    setenv("PATH", "/run/grun:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
    setenv("HOME", "/root", 1);
    setenv("TERM", "dumb", 1);
    setenv("RESULTS", "/results", 1);
    execvp(argv[0], argv);
    fprintf(stderr, "grun-agent: cannot run %s: %s\n", argv[0], strerror(errno));
    _exit(127);
}

/* 回收所有已经退出的子进程（PID 1 还要收养孤儿）。main 退出时记下它的状态 */
static int reap(pid_t main_pid, int *status)
{
    pid_t pid;
    int st, done = 0;

    while ((pid = waitpid(-1, &st, WNOHANG)) > 0)
        if (pid == main_pid) {
            *status = WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st);
            done = 1;
        }
    return done;
}

/* 把输出转给 host 直到测试结束并且管道读尽，返回测试的退出状态 */
static int relay(pid_t main_pid, int out, int sigfd)
{
    struct pollfd p[2] = { { .fd = out, .events = POLLIN }, { .fd = sigfd, .events = POLLIN } };
    char buf[65536];
    int status = -1;

    while (p[0].fd >= 0 || status < 0) {
        if (poll(p, 2, -1) < 0 && errno != EINTR)
            die("poll: %s", strerror(errno));
        if (p[0].revents) {
            ssize_t n = read(out, buf, sizeof(buf));

            if (n <= 0)
                p[0].fd = -1;
            else if (send_frame_again('O', buf, (uint32_t)n))
                die("cannot send the test output: %s", strerror(errno));
        }
        if (p[1].revents) {
            struct signalfd_siginfo si;

            if (read(sigfd, &si, sizeof(si)) != sizeof(si))
                die("signalfd: %s", strerror(errno));
            if (reap(main_pid, &status))
                kill(-1, SIGKILL);      /* 留在后台的进程会让管道一直开着 */
        }
    }
    return status;
}

static int run_test(char **argv, int programs)
{
    sigset_t mask, old;
    int fds[2], sigfd, status;
    pid_t pid;

    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &mask, &old);
    sigfd = signalfd(-1, &mask, SFD_CLOEXEC);
    if (sigfd < 0 || pipe2(fds, O_CLOEXEC))
        die("cannot set up the test process: %s", strerror(errno));
    pid = fork();
    if (pid < 0)
        die("fork: %s", strerror(errno));
    if (!pid)
        run_child(argv, fds[1], &old, programs);
    close(fds[1]);
    status = relay(pid, fds[0], sigfd);
    reap(pid, &status);
    return status;
}

int main(void)
{
    static char *job[MAX_ARGS];
    unsigned long long before;
    char result[96];
    int programs, status, len;

    mount_on("proc", "/proc", "proc", 0, NULL);
    mount_on("sysfs", "/sys", "sysfs", 0, NULL);
    mount_on("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    ctl = host_connect(PORT_CTL);
    if (ctl < 0)
        die("cannot reach the host over vsock: %s", strerror(errno));
    receive_job(job, MAX_ARGS);
    programs = !strcmp(job[1], "1");
    setup_filesystems(!strcmp(job[0], "1"));
    if (programs)
        mount_share("programs", "/programs", MS_RDONLY);
    mount_share("results", "/results", 0);

    before = tainted();
    status = run_test(job + 2, programs);
    len = snprintf(result, sizeof(result), "%d %llu %llu", status, before, tainted());

    umount2("/results", MNT_DETACH);
    sync();
    do {
        if (send_frame_again('S', result, (uint32_t)len))
            die("cannot send the result: %s", strerror(errno));
    } while (wait_bye() && !reconnect());
    power_off();
}
