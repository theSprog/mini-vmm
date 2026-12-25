/* tests/unit/iothread_test.c — --iothread 的解析、iothreads= 的引用和线程的启停
 *
 * 链接真实的 iothread.c 和 event_loop.c。引用规则的判据是 io/iothread.h 的说明：id 不
 * 重复、引用的都存在、一个设备的列表不重复；几个设备共用一个线程和没有人用的线程都合法。
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>

#include "vmm.h"
#include "devices/device.h"
#include "io/iothread.h"
#include "harness.h"

int vmm_log_level = -1;
static char g_errs[1024];

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    size_t n = strlen(g_errs);
    va_list ap;

    (void)file; (void)line;
    if (level > 0)
        return;
    va_start(ap, fmt);
    vsnprintf(g_errs + n, sizeof(g_errs) - n, fmt, ap);
    va_end(ap);
    n = strlen(g_errs);
    snprintf(g_errs + n, sizeof(g_errs) - n, "\n");
}

#define EXPECT_ERR(text) CHECK(strstr(g_errs, text), "'%s' not reported: %s", text, g_errs)

static struct iothread *parse(const char *arg)
{
    struct iothread *t = NULL;

    g_errs[0] = '\0';
    CHECK_U64(iothread_parse(arg, &t), VMM_OK, "%s", arg);
    if (!t)
        exit(1);
    return t;
}

static void case_parse(void)
{
    struct iothread *t;

    T_CASE("--iothread takes an id and nothing else");
    t = parse("id=io-a.1");
    CHECK(!strcmp(t->id, "io-a.1"), "id is %s", t->id);
    free(t);
    CHECK(iothread_parse("name=a", &t) != VMM_OK, "unknown property accepted");
    CHECK(iothread_parse("id=1a", &t) != VMM_OK, "id must start with a letter");
    CHECK(iothread_parse("id=a:b", &t) != VMM_OK, "':' separates ids in a list");
    CHECK(iothread_parse("id=a,id=b", &t) != VMM_OK, "two ids accepted");
}

/* 清空 n 个设备，连同上一次解析出的列表 */
static void clear(struct vmm_device *d, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++)
        free(d[i].iothreads);
    memset(d, 0, n * sizeof(*d));
}

/* 两个线程 a、bb，一个设备的 iothreads= 是 list */
static int link_one(const char *list, struct vmm_device *d, struct iothread **its)
{
    clear(d, 1);
    d->arg = "dev";
    d->iothread_ids = (char *)list;
    g_errs[0] = '\0';
    return iothread_link(d, 1, its, 2);
}

static void case_link(void)
{
    struct iothread *its[2] = { parse("id=a"), parse("id=bb") };
    struct vmm_device d[3] = { 0 };

    T_CASE("a list is resolved in the order it was written");
    CHECK_U64(link_one("bb:a", &d[0], its), VMM_OK, "bb:a");
    CHECK_U64(d[0].nr_iothreads, 2, "threads");
    CHECK(d[0].iothreads[0] == &its[1]->loop && d[0].iothreads[1] == &its[0]->loop, "order");

    T_CASE("bad references");
    CHECK(link_one("b", &d[0], its) != VMM_OK, "prefix of an id accepted");
    EXPECT_ERR("no --iothread with id 'b'");
    CHECK(link_one("bbb", &d[0], its) != VMM_OK, "longer than an id accepted");
    CHECK(link_one("", &d[0], its) != VMM_OK, "empty list accepted");
    CHECK(link_one("a:", &d[0], its) != VMM_OK, "trailing ':' accepted");
    CHECK(link_one("a:bb:a", &d[0], its) != VMM_OK, "repeated thread accepted");
    EXPECT_ERR("iothread 'a' is listed twice");

    T_CASE("devices may share a thread, a thread may stay unused");
    clear(d, 3);
    d[0].iothread_ids = d[2].iothread_ids = "a";
    g_errs[0] = '\0';
    CHECK_U64(iothread_link(d, 3, its, 2), VMM_OK, "shared: %s", g_errs);
    CHECK(d[0].iothreads[0] == d[2].iothreads[0], "the same loop");
    CHECK_U64(d[1].nr_iothreads, 0, "a device without the property");

    T_CASE("every mistake is reported in one run");
    clear(d, 3);
    d[0].arg = "d0"; d[0].iothread_ids = "x";
    d[1].arg = "d1"; d[1].iothread_ids = "y";
    free(its[1]);
    its[1] = parse("id=a");
    g_errs[0] = '\0';
    CHECK(iothread_link(d, 2, its, 2) != VMM_OK, "accepted");
    EXPECT_ERR("duplicate id 'a'");
    EXPECT_ERR("--device d0: no --iothread with id 'x'");
    EXPECT_ERR("--device d1: no --iothread with id 'y'");
    clear(d, 3);
    free(its[0]);
    free(its[1]);
}

struct probe {
    sem_t     done;
    pthread_t thread;
    char      name[16];
};

static void on_probe(void *opaque, int fd, uint32_t events)
{
    struct probe *p = opaque;
    char c;

    (void)events;
    if (read(fd, &c, 1) != 1)
        return;
    p->thread = pthread_self();
    pthread_getname_np(p->thread, p->name, sizeof(p->name));
    sem_post(&p->done);
}

static void case_threads(void)
{
    struct iothread *its[2] = { parse("id=a"), parse("id=a-rather-long-id") };
    struct probe p[2];
    int fds[2][2], i;

    T_CASE("each object is a thread of its own, named after the id");
    CHECK_U64(iothread_init_all(its, 2), VMM_OK, "init");
    for (i = 0; i < 2; i++) {
        sem_init(&p[i].done, 0, 0);
        if (pipe(fds[i]) != 0)
            exit(1);
        CHECK_U64(evl_add(&its[i]->loop, fds[i][0], EPOLLIN, on_probe, &p[i]), VMM_OK, "add");
    }
    CHECK_U64(iothread_start_all(its, 2), VMM_OK, "start");
    for (i = 0; i < 2; i++) {
        CHECK_U64(write(fds[i][1], "x", 1), 1, "write");
        sem_wait(&p[i].done);
    }
    CHECK(!pthread_equal(p[0].thread, p[1].thread), "both ran on one thread");
    CHECK(!strcmp(p[0].name, "io-a"), "name %s", p[0].name);
    CHECK(!strcmp(p[1].name, "io-a-rather-lon"), "name %s", p[1].name);

    T_CASE("stopping twice and destroying objects that were never started");
    iothread_stop_all(its, 2);
    CHECK(!its[0]->loop.started && !its[1]->loop.started, "still running");
    iothread_stop_all(its, 2);
    iothread_destroy_all(its, 2);
    for (i = 0; i < 2; i++) {
        close(fds[i][0]);
        close(fds[i][1]);
        free(its[i]);
        its[i] = parse("id=n");
    }
    iothread_stop_all(its, 2);
    iothread_destroy_all(its, 2);
    /* 描述符 0 还在：没有初始化过的对象不能去关它 */
    CHECK(dup2(0, 0) == 0, "descriptor 0 was closed");
    free(its[0]);
    free(its[1]);
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    T_HANG_GUARD(20);
    case_parse();
    case_link();
    case_threads();
    return T_SUMMARY();
}
