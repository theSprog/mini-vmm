/* tests/unit/share_dir.h — 文件共享协议服务端的测试共用的部分
 *
 * 临时目录 g_tmp 只含本测试建的东西，其中每个用例有一个新的共享目录 g_share；还有把
 * 消息随意切成几段，guest 可以任意切分，服务端不能依赖边界。
 */
#ifndef TEST_SHARE_DIR_H
#define TEST_SHARE_DIR_H

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>

static char g_tmp[32];
static char g_share[48];
static char g_last_log[512];

int vmm_log_level = -1;

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

/* 在共享目录里执行一条 shell 命令，失败说明测试自己有问题 */
static void sh(const char *cmd)
{
    char full[700];

    snprintf(full, sizeof(full), "set -e; cd %s; %s", g_share, cmd);
    if (system(full) != 0) {
        fprintf(stderr, "failed: %s\n", full);
        exit(2);
    }
}

/* 共享目录里 name 的属性，不存在时全为 0 */
static inline struct stat host(const char *name)
{
    struct stat st = { 0 };
    char p[300];

    snprintf(p, sizeof(p), "%s/%s", g_share, name);
    if (lstat(p, &st) != 0)
        memset(&st, 0, sizeof(st));
    return st;
}

static void share_begin(void)
{
    strcpy(g_tmp, "/tmp/share_test.XXXXXX");
    if (!mkdtemp(g_tmp))
        exit(2);
}

/* 换一个新的共享目录 */
static void share_fresh(void)
{
    static unsigned nr;

    snprintf(g_share, sizeof(g_share), "%s/%u", g_tmp, nr++);
    if (mkdir(g_share, 0755) != 0)
        exit(2);
    sh("mkdir dir; echo hello > file; echo inner > dir/inner");
}

static void share_end(void)
{
    char cmd[100];

    snprintf(cmd, sizeof(cmd), "chmod -R u+rwx %s; rm -rf %s", g_tmp, g_tmp);
    if (system(cmd) != 0)
        exit(2);
}

/* 把 buf 随意切成最多 8 段，中间可能有空段。返回段数 */
static inline int split(struct iovec *iov, uint8_t *buf, size_t len)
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

#endif /* TEST_SHARE_DIR_H */
