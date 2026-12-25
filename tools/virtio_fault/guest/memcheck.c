/* memcheck — 不停地申请内存、写满、过一会儿核对再释放，直到收到 SIGTERM
 *
 *   memcheck MIB       同时占用的内存总量
 *
 * 用在会把 guest 内存拿走又还回来的设备上：正在使用的页无论如何都不能丢内容。
 * 退出码：0 内容都对，1 内容错误，2 用法错误或内存不够
 */
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHUNK  (1u << 20)

static volatile sig_atomic_t g_stop;

static void on_term(int sig) { (void)sig; g_stop = 1; }

static int check(const uint64_t *p, uint64_t tag)
{
    size_t i;

    for (i = 0; i < CHUNK / 8; i++)
        if (p[i] != tag + i) {
            printf("memcheck: offset %zu of a chunk holds %#llx, expected %#llx\n", i * 8,
                   (unsigned long long)p[i], (unsigned long long)(tag + i));
            return -1;
        }
    return 0;
}

int main(int argc, char **argv)
{
    struct sigaction sa = { .sa_handler = on_term };
    const size_t n = argc == 2 ? (size_t)atoi(argv[1]) : 0;
    struct { uint64_t *p, tag; } *slot = calloc(n, sizeof(*slot));
    uint64_t round;

    if (!n || !slot) {
        fprintf(stderr, "usage: memcheck MIB\n");
        return 2;
    }
    sigaction(SIGTERM, &sa, NULL);
    for (round = 0; !g_stop || round % n; round++) {
        size_t s = round % n, i;

        if (slot[s].p) {
            if (check(slot[s].p, slot[s].tag))
                return 1;
            munmap(slot[s].p, CHUNK);
        }
        slot[s].tag = (round + 1) << 32;
        slot[s].p = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (slot[s].p == MAP_FAILED) {
            perror("memcheck: mmap");
            return 2;
        }
        for (i = 0; i < CHUNK / 8; i++)
            slot[s].p[i] = slot[s].tag + i;
        if (round == n - 1)
            close(creat("/run/load.ready", 0600));
    }
    return 0;
}
