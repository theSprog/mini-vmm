/* blkcheck — 并发读写一个块设备或文件，每个块都能认出是不是自己最后写进去的内容
 *
 *   blkcheck load DEVICE STATE     几个线程不停写了再读，不时落盘，直到收到 SIGTERM 或设备报错
 *   blkcheck verify DEVICE STATE   把写过的块全部读一遍核对
 *
 * 每个 4 KiB 块写满（块号, 第几次写）。STATE 记着每块已经完成的和正在写的是第几次：设备在
 * 写到一半时被拿走，这一块可以是新的也可以是旧的，但已经完成的写不能丢，任何块都不能出现
 * 别的块的内容或半新半旧。STATE 放在内存文件系统里，跨过设备的拆除和重建。
 *
 * 退出码：0 内容都对，1 内容错误，2 用法或环境错误，3 设备报错（内容没有发现错误）
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define BLOCK     4096u
#define THREADS   8u
#define PER       128u          /* 每个线程独占的块数 */
#define MAX_RUN   16u           /* 一次读写最多几块 */

struct state { uint32_t done, writing; };

static struct state *g_state;
static int g_fd;
static volatile sig_atomic_t g_stop;
static atomic_int g_bad, g_error, g_ready;

static void on_term(int sig) { (void)sig; g_stop = 1; }

static void fill(uint64_t *p, uint32_t block, uint32_t gen)
{
    unsigned i;

    for (i = 0; i < BLOCK / 8; i++)
        p[i] = (uint64_t)block << 32 | gen;
}

static int check(const uint64_t *p, uint32_t block)
{
    const struct state s = g_state[block];
    const uint64_t v = p[0];
    unsigned i;

    /* 从没写成过的块可以是任何旧内容 */
    if (!s.done)
        return 0;
    for (i = 1; i < BLOCK / 8 && p[i] == v; i++)
        ;
    if (i == BLOCK / 8 && v >> 32 == block && ((uint32_t)v == s.done || (uint32_t)v == s.writing))
        return 0;
    printf("blkcheck: block %u holds block %u write %u%s, expected write %u or %u\n", block,
           (unsigned)(v >> 32), (unsigned)v, i == BLOCK / 8 ? "" : " (mixed)", s.done, s.writing);
    g_bad = 1;
    return -1;
}

static int transfer(int write, void *buf, uint32_t block, unsigned n)
{
    const size_t len = (size_t)n * BLOCK;
    const off_t off = (off_t)block * BLOCK;
    ssize_t r = write ? pwrite(g_fd, buf, len, off) : pread(g_fd, buf, len, off);

    if (r == (ssize_t)len)
        return 0;
    if (!atomic_exchange(&g_error, 1))
        printf("blkcheck: %s of block %u: %s\n", write ? "write" : "read", block,
               r < 0 ? strerror(errno) : "short");
    return -1;
}

static void *worker(void *arg)
{
    const uint32_t base = (uint32_t)(uintptr_t)arg * PER;
    unsigned seed = base + 1, i;
    uint64_t *buf;

    if (posix_memalign((void **)&buf, BLOCK, MAX_RUN * BLOCK))
        exit(2);
    while (!g_stop && !g_bad && !g_error) {
        unsigned n = 1 + (unsigned)rand_r(&seed) % MAX_RUN;
        uint32_t block = base + (unsigned)rand_r(&seed) % (PER - n + 1);

        for (i = 0; i < n; i++) {
            struct state *s = &g_state[block + i];

            /* 上次写到一半的，块里可能是它：再写一次同样的内容，可能的取值就始终只有两个 */
            if (s->writing <= s->done)
                s->writing = s->done + 1;
            fill(buf + i * BLOCK / 8, block + i, s->writing);
        }
        if (transfer(1, buf, block, n))
            break;
        for (i = 0; i < n; i++)
            g_state[block + i].done = g_state[block + i].writing;
        if (rand_r(&seed) % 8 == 0 && fdatasync(g_fd)) {
            g_error = 1;
            break;
        }
        memset(buf, 0, n * BLOCK);
        if (transfer(0, buf, block, n))
            break;
        for (i = 0; i < n; i++)
            check(buf + i * BLOCK / 8, block + i);
        if (!atomic_exchange(&g_ready, 1))
            close(creat("/run/load.ready", 0600));
    }
    free(buf);
    return NULL;
}

static void verify(void)
{
    static uint64_t buf[BLOCK / 8] __attribute__((aligned(4096)));
    uint32_t b;

    for (b = 0; b < THREADS * PER && !g_error; b++)
        if (g_state[b].done && !transfer(0, buf, b, 1))
            check(buf, b);
}

int main(int argc, char **argv)
{
    const size_t size = THREADS * PER * sizeof(struct state);
    struct sigaction sa = { .sa_handler = on_term };
    pthread_t t[THREADS];
    uintptr_t i;
    int sfd;

    if (argc != 4 || (strcmp(argv[1], "load") && strcmp(argv[1], "verify"))) {
        fprintf(stderr, "usage: blkcheck load|verify DEVICE STATE\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    sigaction(SIGTERM, &sa, NULL);
    sfd = open(argv[3], O_RDWR | O_CREAT, 0600);
    if (sfd < 0 || ftruncate(sfd, (off_t)size)) {
        perror(argv[3]);
        return 2;
    }
    g_state = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    g_fd = open(argv[2], O_RDWR | O_DIRECT);
    if (g_state == MAP_FAILED || g_fd < 0) {
        perror(argv[2]);
        return g_fd < 0 ? 3 : 2;
    }
    if (!strcmp(argv[1], "verify")) {
        verify();
    } else {
        for (i = 0; i < THREADS; i++)
            pthread_create(&t[i], NULL, worker, (void *)i);
        for (i = 0; i < THREADS; i++)
            pthread_join(t[i], NULL);
    }
    return g_bad ? 1 : g_error ? 3 : 0;
}
