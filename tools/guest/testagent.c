/* tools/guest/testagent.c — 在 guest 里替 host 上的测试执行命令，host 一侧是 tests/vmtest.py
 *
 * 用法：testagent TTY
 *
 * TTY 是专门留给它的串口，所以内核日志、登录 shell 的提示符和回显都混不进来。没有这个串口时什么也
 * 不做就退出，initramfs 因此可以总是启动它。
 *
 * 两个方向都是帧：1 字节类型、u32 编号、u32 长度（都是小端），随后是内容。
 *   host 发   'R' 用 /bin/sh -c 执行内容，stdin 是 /dev/null。编号由 host 选，正在执行的不重复
 *             'P' 听到 'H' 了
 *   guest 发  'H' 已经就绪。收到第一帧之前每隔 HELLO_MS 重发，因为 host 可能还没有连上这个串口
 *             'O' 'E' 这个编号的命令写到 stdout、stderr 的内容
 *             'X' 命令结束，内容是十进制的退出码，被信号杀掉时是 128 加信号编号
 * host 在听到 'H' 之前什么都不能发：串口还没有切到 raw 模式，发来的帧会丢掉一部分，后面的全部错位。
 * 'X' 在命令自己写的全部输出之后。命令留在后台的进程不影响它结束，它们之后的输出没有人收。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/signalfd.h>
#include <sys/wait.h>

#define MAX_JOBS  32
#define MAX_FRAME (1u << 20)
#define HEAD      9
#define HELLO_MS  200

struct job {
    uint32_t id;
    pid_t    pid;           /* 0 表示空闲 */
    int      out[2];        /* stdout、stderr 的读端 */
};

static struct job jobs[MAX_JOBS];
static int tty = -1;
static bool heard;              /* host 发来过帧 */

__attribute__((noreturn))
static void die(const char *what)
{
    fprintf(stderr, "testagent: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void write_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;

    while (n) {
        ssize_t w = write(fd, p, n);

        if (w < 0 && errno == EINTR)
            continue;
        if (w < 0)
            die("write to the host");
        p += w;
        n -= (size_t)w;
    }
}

static void send_frame(char type, uint32_t id, const void *data, uint32_t len)
{
    char head[HEAD] = { type };

    memcpy(head + 1, &id, 4);
    memcpy(head + 5, &len, 4);
    write_all(tty, head, sizeof(head));
    write_all(tty, data, len);
}

/* 从一路输出读一次，转给 host。没有更多了就返回 false，读到头时顺便关掉它 */
static bool relay(struct job *j, int i)
{
    char buf[4096];
    ssize_t n;

    if (j->out[i] < 0)
        return false;
    n = read(j->out[i], buf, sizeof(buf));
    if (n > 0) {
        send_frame(i ? 'E' : 'O', j->id, buf, (uint32_t)n);
        return true;
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return errno == EINTR;
    close(j->out[i]);
    j->out[i] = -1;
    return false;
}

static void finish(struct job *j, int status)
{
    char code[12];
    int i, len;

    for (i = 0; i < 2; i++) {
        while (relay(j, i))
            ;
        if (j->out[i] >= 0)
            close(j->out[i]);
    }
    len = snprintf(code, sizeof(code), "%d",
                   WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status));
    send_frame('X', j->id, code, (uint32_t)len);
    j->pid = 0;
}

static void reap(void)
{
    int status, i;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
        for (i = 0; i < MAX_JOBS; i++)
            if (jobs[i].pid == pid)
                finish(&jobs[i], status);
}

static void start(uint32_t id, char *command)
{
    static const char busy[] = "testagent: too many commands at the same time\n";
    int out[2], err[2], null;
    struct job *j = jobs;
    sigset_t none;

    while (j < jobs + MAX_JOBS && j->pid)
        j++;
    if (j == jobs + MAX_JOBS) {
        send_frame('E', id, busy, sizeof(busy) - 1);
        send_frame('X', id, "126", 3);
        return;
    }
    if (pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC))
        die("pipe");
    j->pid = fork();
    if (j->pid < 0)
        die("fork");
    if (!j->pid) {
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        setsid();
        null = open("/dev/null", O_RDONLY);
        dup2(null, 0);
        dup2(out[1], 1);
        dup2(err[1], 2);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    close(out[1]);
    close(err[1]);
    /* 只有读端不阻塞。写端是另一个打开的文件，命令看到的还是普通的管道 */
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    fcntl(err[0], F_SETFL, O_NONBLOCK);
    j->id = id;
    j->out[0] = out[0];
    j->out[1] = err[0];
}

/* 从 host 读一次，处理收齐了的帧 */
static void receive(void)
{
    static char buf[HEAD + MAX_FRAME + 1];
    static size_t have;
    uint32_t id, len;
    ssize_t n = read(tty, buf + have, HEAD + MAX_FRAME - have);
    char keep;

    if (n < 0 && errno == EINTR)
        return;
    if (n <= 0)
        die("read from the host");
    have += (size_t)n;
    while (have >= HEAD) {
        memcpy(&id, buf + 1, 4);
        memcpy(&len, buf + 5, 4);
        if (len > MAX_FRAME) {
            errno = EMSGSIZE;
            die("frame from the host");
        }
        if (have < HEAD + len)
            return;
        heard = true;
        keep = buf[HEAD + len];
        buf[HEAD + len] = 0;
        if (buf[0] == 'R')
            start(id, buf + HEAD);
        buf[HEAD + len] = keep;
        have -= HEAD + len;
        memmove(buf, buf + HEAD + len, have);
    }
}

/* 没有这个串口时返回 -1：设备节点总是有的，打开不存在的端口得到 EIO */
static int open_tty(const char *path)
{
    struct termios t;
    int fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);

    if (fd < 0 || tcgetattr(fd, &t))
        return -1;
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD;
    if (tcsetattr(fd, TCSANOW, &t))
        die("tcsetattr");
    return fd;
}

int main(int argc, char **argv)
{
    struct pollfd p[2 + 2 * MAX_JOBS];
    struct signalfd_siginfo si;
    sigset_t mask;
    int i, sig, ready;

    if (argc != 2) {
        fprintf(stderr, "usage: testagent TTY\n");
        return 2;
    }
    tty = open_tty(argv[1]);
    if (tty < 0)
        return 0;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    sig = signalfd(-1, &mask, SFD_CLOEXEC);
    if (sig < 0)
        die("signalfd");
    send_frame('H', 0, NULL, 0);
    for (;;) {
        p[0] = (struct pollfd){ .fd = tty, .events = POLLIN };
        p[1] = (struct pollfd){ .fd = sig, .events = POLLIN };
        for (i = 0; i < 2 * MAX_JOBS; i++)
            p[2 + i] = (struct pollfd){ .fd = jobs[i / 2].pid ? jobs[i / 2].out[i % 2] : -1,
                                        .events = POLLIN };
        ready = poll(p, 2 + 2 * MAX_JOBS, heard ? -1 : HELLO_MS);
        if (ready < 0 && errno != EINTR)
            die("poll");
        if (!ready)
            send_frame('H', 0, NULL, 0);
        for (i = 0; i < 2 * MAX_JOBS; i++)
            if (p[2 + i].revents)
                relay(&jobs[i / 2], i % 2);
        if (p[1].revents) {
            if (read(sig, &si, sizeof(si)) != sizeof(si))
                die("signalfd");
            reap();
        }
        if (p[0].revents)
            receive();
    }
}
