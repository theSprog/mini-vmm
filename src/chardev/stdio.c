/* src/chardev/stdio.c — 本进程终端的 chardev：stdin 是输入，stdout 是输出
 *
 * stdin 是终端时切到 raw 模式，Ctrl-C 之类的按键原样送给 guest 而不是杀掉
 * VMM；退出 VMM 用 Ctrl-A x（和 QEMU 一致），Ctrl-A Ctrl-A 送一个 Ctrl-A。
 *
 * 和 socket 不同，前端放不下时这里照样读 stdin，读到的字节放进暂存，暂存
 * 满了就丢：停止读 stdin 的话 Ctrl-A x 也读不到了，guest 卡住时用户没法
 * 退出。终端前面是人，丢掉几个按键好过退不出去。
 *
 * 终端大小变化由 SIGWINCH 报告：信号处理函数写一个 eventfd，I/O 线程读到
 * 之后报 CHARDEV_RESIZED。信号可能落在任何线程上，处理函数用 SA_RESTART，
 * 被打断的 KVM_RUN 返回 EINTR 之后 vCPU 线程会重新进入 guest。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>

#include "vmm.h"
#include "opts.h"
#include "io/event_loop.h"
#include "chardev/chardev_impl.h"

#define CTRL_A 0x01

static struct termios g_saved_tio;
static bool g_tio_saved;
static bool g_esc;              /* 上一个字节是 Ctrl-A */
static bool g_stdin_watched;
static int  g_winch_fd = -1;
static void (*g_quit)(void *);
static void *g_quit_opaque;

static void restore_tty(void)
{
    if (g_tio_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_tio);
        g_tio_saved = false;
    }
}

static int stdio_parse(struct chardev *c, const struct opts *o)
{
    (void)c; (void)o;
    return VMM_OK;
}

/* 一个字节放进暂存，满了就丢 */
static void put(struct chardev *c, uint8_t b)
{
    if (c->off + c->len == sizeof(c->buf)) {
        if (!c->off) {
            c->stats.rx_dropped++;
            return;
        }
        memmove(c->buf, c->buf + c->off, c->len);
        c->off = 0;
    }
    c->buf[c->off + c->len++] = b;
}

/* 一个字节按 Ctrl-A 转义规则处理；返回 false 表示用户要求退出 */
static bool escape(struct chardev *c, uint8_t b)
{
    if (g_esc) {
        g_esc = false;
        if (b == 'x' || b == 'X')
            return false;
        /* Ctrl-A Ctrl-A 送一个 Ctrl-A，Ctrl-A 加其它字节两个都原样送 */
        if (b != CTRL_A)
            put(c, CTRL_A);
    } else if (b == CTRL_A) {
        g_esc = true;
        return true;
    }
    put(c, b);
    return true;
}

/*
 * stdin 保持阻塞模式：O_NONBLOCK 是打开文件描述的属性，在终端里启动时
 * stdin 和 stdout 通常是 dup 出来的同一个打开文件描述，设了它 guest 输出的
 * write 也会变成非阻塞，终端一忙就丢输出。水平触发报可读之后只 read 一次，
 * raw 模式下（VMIN=1, VTIME=0）和管道上这次 read 都会立即返回已有的字节。
 */
static void on_stdin(void *opaque, int fd, uint32_t events)
{
    struct chardev *c = opaque;
    uint8_t buf[64];
    ssize_t n, i;

    n = read(fd, buf, sizeof(buf));
    if (n < 0 && (errno == EINTR || errno == EAGAIN))
        return;
    if (n <= 0) {
        /* EOF（管道写端关闭）或 pty 主端关闭后的 EIO：不再有输入，但 guest
         * 继续跑。不摘掉的话水平触发会一直报这个事件 */
        vmm_dbg("chardev stdio: stdin %s (events 0x%x), input stops",
                n == 0 ? "EOF" : strerror(errno), events);
        evl_del(c->loop, fd);
        g_stdin_watched = false;
        return;
    }
    for (i = 0; i < n; i++) {
        if (!escape(c, buf[i])) {
            fprintf(stderr, "\r\n[vmm] Ctrl-A x, terminating\r\n");
            evl_del(c->loop, fd);
            g_stdin_watched = false;
            g_quit(g_quit_opaque);
            return;
        }
    }
    chardev_input(c);
}

static void on_winch_signal(int sig)
{
    static const uint64_t one = 1;
    int saved = errno;

    (void)sig;
    if (write(g_winch_fd, &one, sizeof(one)) < 0) {
        /* 计数满（EAGAIN）时 I/O 线程本来就会被唤醒 */
    }
    errno = saved;
}

static void on_winch(void *opaque, int fd, uint32_t events)
{
    struct chardev *c = opaque;
    uint64_t v;

    (void)events;
    if (read(fd, &v, sizeof(v)) < 0)
        return;
    chardev_event(c, CHARDEV_RESIZED);
}

static int watch_resize(struct chardev *c, struct event_loop *loop)
{
    struct sigaction sa = { .sa_handler = on_winch_signal, .sa_flags = SA_RESTART };
    int r;

    g_winch_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (g_winch_fd < 0) {
        vmm_err("chardev stdio: eventfd: %s", strerror(errno));
        return VMM_ERR_SYS;
    }
    r = evl_add(loop, g_winch_fd, EPOLLIN, on_winch, c);
    if (r != VMM_OK)
        return r;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGWINCH, &sa, NULL) != 0) {
        vmm_err("chardev stdio: sigaction(SIGWINCH): %s", strerror(errno));
        return VMM_ERR_SYS;
    }
    return VMM_OK;
}

static void enter_raw_mode(void)
{
    struct termios tio;

    if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &g_saved_tio) != 0)
        return;
    g_tio_saved = true;
    atexit(restore_tty);
    tio = g_saved_tio;
    cfmakeraw(&tio);
    /* 保留输出处理：guest 自己会发 \r\n，但 VMM 日志只有 \n */
    tio.c_oflag |= OPOST | ONLCR;
    tcsetattr(STDIN_FILENO, TCSANOW, &tio);
    vmm_info("console: raw mode, press Ctrl-A x to quit");
}

int chardev_stdio_open(struct event_loop *loop, void (*quit)(void *), void *opaque)
{
    struct chardev *c = chardev_stdio();
    int r;

    if (!c)
        return VMM_ERR_NOMEM;
    g_quit = quit;
    g_quit_opaque = opaque;
    r = chardev_stdio_open_common(c, loop);
    if (r != VMM_OK)
        return r;

    /* stdin 是终端、但我们不在前台进程组时（典型场景：被 `timeout` 包着跑，
     * 它会把子进程放进单独的进程组），碰终端就会被内核发 SIGTTOU/SIGTTIN
     * 停住：tcsetattr 触发前者，read 触发后者。表现为 VMM 静止不动、Ctrl-C
     * 也没反应。这种情况下既不切 raw 模式也不读输入，guest 照常运行。 */
    if (isatty(STDIN_FILENO) && tcgetpgrp(STDIN_FILENO) != getpgrp()) {
        vmm_warn("console: stdin is a terminal but vmm is not in the "
                 "foreground process group, guest input is disabled");
        vmm_warn("  (running under timeout? use 'timeout --foreground')");
        return VMM_OK;
    }

    /* 先确认 stdin 能被 epoll 监听，再切 raw 模式：监听不了时终端保持原样 */
    r = evl_add(loop, STDIN_FILENO, EPOLLIN, on_stdin, c);
    if (r == VMM_ERR_UNSUPPORTED) {
        vmm_info("console: stdin cannot be polled (regular file or "
                 "/dev/null), guest input is disabled");
        return VMM_OK;
    }
    if (r != VMM_OK)
        return r;
    g_stdin_watched = true;
    if (isatty(STDIN_FILENO) && (r = watch_resize(c, loop)) != VMM_OK)
        return r;
    enter_raw_mode();
    return VMM_OK;
}

static int stdio_open(struct chardev *c)
{
    (void)c;
    return VMM_OK;
}

/* stdout 是阻塞的，写完为止（和 COM1 的输出一致）：终端忙时让 guest 等，
 * 而不是丢掉它的输出 */
static ssize_t stdio_write(struct chardev *c, const void *buf, size_t len)
{
    size_t done = 0;

    (void)c;
    while (done < len) {
        ssize_t n = write(STDOUT_FILENO, (const uint8_t *)buf + done, len - done);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return (ssize_t)done;
}

/* 读 stdin 不受前端流控（见文件头），暂停什么都不用做 */
static void stdio_set_input(struct chardev *c, bool on)
{
    (void)c; (void)on;
}

static bool stdio_connected(const struct chardev *c)
{
    (void)c;
    return true;
}

static bool stdio_get_size(const struct chardev *c, uint16_t *cols, uint16_t *rows)
{
    struct winsize ws;

    (void)c;
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) != 0 &&
        ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0)
        return false;
    if (!ws.ws_col || !ws.ws_row)
        return false;
    *cols = ws.ws_col;
    *rows = ws.ws_row;
    return true;
}

static void stdio_close(struct chardev *c)
{
    if (g_stdin_watched) {
        evl_del(c->loop, STDIN_FILENO);
        g_stdin_watched = false;
    }
    if (g_winch_fd >= 0) {
        signal(SIGWINCH, SIG_DFL);
        evl_del(c->loop, g_winch_fd);
        close(g_winch_fd);
        g_winch_fd = -1;
    }
    restore_tty();
}

static const char *const stdio_props[] = { "backend", "id", NULL };

const struct chardev_ops chardev_stdio_ops = {
    .type      = "stdio",
    .help      = "the terminal the VMM runs in (by default it feeds COM1); properties: id",
    .props     = stdio_props,
    .parse     = stdio_parse,
    .open      = stdio_open,
    .write     = stdio_write,
    .set_input = stdio_set_input,
    .connected = stdio_connected,
    .get_size  = stdio_get_size,
    .close     = stdio_close,
};
