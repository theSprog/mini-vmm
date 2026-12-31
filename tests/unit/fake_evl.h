/* 只轮询可读事件。表容量 EVL_CAP 和 fd 清理由用例决定。 */
#ifndef TEST_FAKE_EVL_H
#define TEST_FAKE_EVL_H

#include <poll.h>
#include <stdlib.h>

#include "vmm.h"
#include "io/event_loop.h"

static struct {
    struct event_loop *loop;
    int fd;
    evl_handler_fn fn;
    void *opaque;
} g_evl[EVL_CAP];
static unsigned g_nr_evl;

int evl_add(struct event_loop *loop, int fd, uint32_t events, evl_handler_fn fn, void *opaque)
{
    (void)events;
    g_evl[g_nr_evl].loop = loop;
    g_evl[g_nr_evl].fd = fd;
    g_evl[g_nr_evl].fn = fn;
    g_evl[g_nr_evl++].opaque = opaque;
    return VMM_OK;
}

/* 本地处理的队列始终监听 kick，整台设备交给后端时根本不登记 kick。
 * 两种情况下都不该有人中途修改监听事件。 */
int evl_mod(struct event_loop *loop, int fd, uint32_t events)
{
    (void)loop; (void)fd; (void)events;
    abort();
}

/* 按登记顺序即时检查：前一个回调可以让后一个 fd 在同一轮就绪。
 * 只跑一轮并返回回调次数，让用例能区分本轮处理和下一轮残留的 kick。 */
static unsigned io_run(void)
{
    unsigned i, n = 0;

    for (i = 0; i < g_nr_evl; i++) {
        struct pollfd p = { .fd = g_evl[i].fd, .events = POLLIN };

        if (poll(&p, 1, 0) == 1) {
            g_evl[i].fn(g_evl[i].opaque, p.fd, POLLIN);
            n++;
        }
    }
    return n;
}

#endif /* TEST_FAKE_EVL_H */
