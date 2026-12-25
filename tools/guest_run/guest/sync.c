/* grun-sync NAME — 告诉 host 测试到达了名为 NAME 的同步点，等 host 做完事件才返回
 *
 * 任何进程在任何时候都能调用，每次一条独立连接。host 要确认改内存的事件在 guest 里
 * 生效时，经这条连接查询和等待 MemTotal。
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto.h"

#define POLL_US 20000   /* 两次读 MemTotal 之间；内存上线没有可以等待的通知 */

static unsigned long long mem_total_kb(void)
{
    FILE *f = fopen("/proc/meminfo", "re");
    unsigned long long kb = 0;
    char line[128];

    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "MemTotal: %llu", &kb) == 1)
            break;
    if (f)
        fclose(f);
    return kb;
}

static int read_line(int fd, char *line, size_t size)
{
    size_t n = 0;

    while (n < size - 1) {
        if (read_all(fd, line + n, 1))
            return -1;
        if (line[n] == '\n')
            break;
        n++;
    }
    line[n] = 0;
    return 0;
}

static int reply(int fd, const char *text)
{
    return write_all(fd, text, strlen(text));
}

/* 执行 host 发来的一行。返回 1 表示放行，-1 表示出错 */
static int serve(int fd, const char *line)
{
    unsigned long long want;
    char out[64];

    if (!strcmp(line, "GO"))
        return 1;
    if (!strcmp(line, "MEM")) {
        snprintf(out, sizeof(out), "MEM %llu\n", mem_total_kb());
        return reply(fd, out);
    }
    if (sscanf(line, "WAIT %llu", &want) == 1) {
        while (mem_total_kb() < want)
            usleep(POLL_US);
        return reply(fd, "OK\n");
    }
    return -1;
}

int main(int argc, char **argv)
{
    char line[256];
    const char *p;
    int fd, rc = 0;

    if (argc != 2 || !*argv[1] || strlen(argv[1]) > 200) {
        fprintf(stderr, "usage: grun-sync NAME\n");
        return 2;
    }
    for (p = argv[1]; *p; p++)
        if (isspace((unsigned char)*p)) {
            fprintf(stderr, "grun-sync: NAME must not contain whitespace\n");
            return 2;
        }
    fd = host_connect(PORT_SYNC);
    snprintf(line, sizeof(line), "SYNC %s\n", argv[1]);
    if (fd < 0 || reply(fd, line)) {
        perror("grun-sync: cannot reach the host");
        return 1;
    }
    while (!rc) {
        if (read_line(fd, line, sizeof(line))) {
            fprintf(stderr, "grun-sync: the host closed the connection at '%s'\n", argv[1]);
            return 1;
        }
        rc = serve(fd, line);
    }
    return rc == 1 ? 0 : 1;
}
