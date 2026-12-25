/* tests/unit/virtio_faults_test.c — 故障注入只改变完成和通知的时机，不改变内容
 *
 * 链接真实的 virtio/faults.c、virtio.c 和 virtqueue，设备是一个玩具：把请求的序号写进
 * buffer。用例扮演驱动，见 virtio_driver.h，时间由替换掉的 clock_gettime 和
 * timerfd_settime 控制，所以“推迟了多久”是精确的，不靠睡眠。
 *
 * 判据取自 VirtIO 1.4：每个 buffer 恰好还一次，used 的 len 不变；DRIVER_OK 之前不发通知；
 * 设备复位之后不再碰队列；网卡一个包的几个 buffer 一起可见（5.1.9.4）。
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <sys/timerfd.h>

#include "virtio/faults.h"
#include "virtio_driver.h"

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

int evl_del(struct event_loop *loop, int fd)
{
    unsigned i;

    (void)loop;
    for (i = 0; g_evl[i].fd != fd; i++)
        ;
    g_evl[i] = g_evl[--g_nr_evl];
    return VMM_OK;
}

/* ------------------------------------------------------------------ */
/* 时间                                                                */
/* ------------------------------------------------------------------ */

/* 真的 timerfd 只用来产生“可读”：到期时把它设成早已过去的时刻 */
static uint64_t g_now = 1000000;        /* 微秒 */
static struct { int fd; uint64_t due; } g_timer[16];
static unsigned g_nr_timers;

int __wrap_clock_gettime(clockid_t id, struct timespec *ts);
int __wrap_timerfd_settime(int fd, int flags, const struct itimerspec *ts,
                           struct itimerspec *old);
int __real_timerfd_settime(int fd, int flags, const struct itimerspec *ts,
                           struct itimerspec *old);

int __wrap_clock_gettime(clockid_t id, struct timespec *ts)
{
    (void)id;
    ts->tv_sec = (time_t)(g_now / 1000000);
    ts->tv_nsec = (long)(g_now % 1000000 * 1000);
    return 0;
}

static void timer_fire(int fd, bool on)
{
    struct itimerspec ts;

    memset(&ts, 0, sizeof(ts));
    ts.it_value.tv_nsec = on;
    __real_timerfd_settime(fd, TFD_TIMER_ABSTIME, &ts, NULL);
}

int __wrap_timerfd_settime(int fd, int flags, const struct itimerspec *ts, struct itimerspec *old)
{
    unsigned i;

    CHECK(flags == TFD_TIMER_ABSTIME && !old, "timers are absolute");
    for (i = 0; i < g_nr_timers && g_timer[i].fd != fd; i++)
        ;
    if (i == g_nr_timers)
        g_timer[g_nr_timers++].fd = fd;
    g_timer[i].due = ts->it_value.tv_sec || ts->it_value.tv_nsec
                   ? (uint64_t)ts->it_value.tv_sec * 1000000 + (uint64_t)ts->it_value.tv_nsec / 1000
                   : UINT64_MAX;
    timer_fire(fd, g_timer[i].due <= g_now);
    return 0;
}

/* 下一个定时器的时刻，没有时为 UINT64_MAX */
static uint64_t next_timer(void)
{
    uint64_t t = UINT64_MAX;
    unsigned i;

    for (i = 0; i < g_nr_timers; i++)
        if (g_timer[i].due < t)
            t = g_timer[i].due;
    return t;
}

/* 走到时刻 t，途中到期的定时器都执行 */
static void run_until(uint64_t t)
{
    unsigned i;

    while (next_timer() <= t) {
        if (next_timer() > g_now)
            g_now = next_timer();
        for (i = 0; i < g_nr_timers; i++)
            if (g_timer[i].due <= g_now) {
                g_timer[i].due = UINT64_MAX;
                timer_fire(g_timer[i].fd, true);
            }
        while (drv_io_run())
            ;
    }
    g_now = t;
}

/* ------------------------------------------------------------------ */
/* 玩具设备                                                            */
/* ------------------------------------------------------------------ */

/* 队列 0 的请求互不依赖；队列 1 按次序，两个请求一次 vq_flush；队列 2 是独占的控制队列 */
enum { QU, QO, QC, NQ };

static struct virtio_dev g_vd;
static uint32_t g_served[NQ];

static bool toy_handle(struct virtio_dev *vd, unsigned qi)
{
    struct vq_seg seg[2];
    struct vq_elem e = { .seg = seg, .cap = 2 };
    struct vq *q = &vd->queues[qi].vq;
    unsigned n = 0;

    while (vq_pop(q, &e) == VQ_GOT) {
        g_served[qi]++;
        memcpy(seg[0].hva, &g_served[qi], 4);
        vq_push(q, &e, 4 + g_served[qi]);
        if (qi != QO || ++n % 2 == 0) {
            vq_flush(q);
            virtio_queue_notify(vd, qi);
        }
    }
    return false;
}

static bool toy_exclusive(struct virtio_dev *vd, unsigned qi) { (void)vd; return qi == QC; }

static const struct virtio_dev_ops toy_ops = {
    .handle_queue = toy_handle, .exclusive = toy_exclusive,
};

static void setup(const struct virtio_fault_config *c)
{
    virtio_faults_stop(&g_vd);
    g_nr_timers = 0;
    memset(g_served, 0, sizeof(g_served));
    drv_start(&g_vd, 0);
    while (drv_io_run())        /* DRIVER_OK 之后每个队列都会被看一遍 */
        ;
    CHECK_U64(virtio_faults_start(&g_vd, c), VMM_OK, "start: %s", g_last_log);
}

static struct chain g_req[64];

static void submit(unsigned qi, unsigned n)
{
    unsigned i;

    for (i = 0; i < n; i++)
        g_req[i] = drv_post(qi, "i512");
    drv_run(&g_vd, qi);
}

/* used ring 第 i 项的 id。这里每条 chain 一个描述符，id 就是第几个提交的 */
static uint32_t used_id(unsigned qi, unsigned i)
{
    return ((uint32_t *)(g_ram + DRV_RING(qi, 2) + 4))[2 * i];
}

/* 前 n 个请求恰好各还一次，数据和长度是它们自己的。返回和提交次序不同的个数 */
static unsigned check_all(unsigned qi, unsigned n)
{
    unsigned seen[64] = {0}, i, moved = 0;

    CHECK_U64(drv_used(qi), n, "every request is used");
    for (i = 0; i < n; i++) {
        uint32_t id = used_id(qi, i), v = 0;

        CHECK(id < n, "id %u", id);
        if (id >= n)
            return 0;
        seen[id]++;
        memcpy(&v, g_req[id].in, 4);
        CHECK_U64(v, id + 1, "data of request %u", id);
        CHECK_U64(drv_used_len(qi, i), 4 + id + 1, "length of request %u", id);
        moved += id != i;
    }
    for (i = 0; i < n; i++)
        CHECK_U64(seen[i], 1, "request %u is used once", i);
    return moved;
}

static uint64_t delayed_run(uint32_t seed, unsigned qi, uint32_t *order, unsigned n)
{
    const struct virtio_fault_config c = { .seed = seed, .delay_us = 5000, .reorder = true };
    const uint64_t t0 = g_now;
    uint64_t last;
    unsigned i;

    setup(&c);
    submit(qi, n);
    for (last = next_timer(); next_timer() != UINT64_MAX; last = g_now)
        run_until(next_timer());
    for (i = 0; order && i < n; i++)
        order[i] = used_id(qi, i);
    return last - t0;
}

/* ------------------------------------------------------------------ */
/* 用例                                                                */
/* ------------------------------------------------------------------ */

static void test_delay(void)
{
    const struct virtio_fault_config c = { .seed = 1, .delay_us = 5000 };
    uint64_t t0;

    T_CASE("a held completion is invisible until its time, then notified");
    setup(&c);
    t0 = g_now;
    submit(QU, 1);
    CHECK_U64(g_served[QU], 1, "the request was executed at once");
    CHECK_U64(drv_used(QU), 0, "not visible yet");
    CHECK_U64(g_notify[QU], 0, "not notified yet");
    CHECK(next_timer() > t0 && next_timer() <= t0 + 5000, "due in %llu us",
          (unsigned long long)(next_timer() - t0));
    run_until(next_timer() - 1);
    CHECK_U64(drv_used(QU), 0, "one microsecond early");
    run_until(g_now + 1);
    CHECK_U64(g_notify[QU], 1, "notified with the completion");
    check_all(QU, 1);
    CHECK(next_timer() == UINT64_MAX, "no timer left");
}

static void test_order(void)
{
    uint32_t a[32], b[32], c[32];

    T_CASE("reorder changes the order of independent requests, the seed decides how");
    delayed_run(7, QU, a, 32);
    CHECK(check_all(QU, 32) > 8, "out of order");
    delayed_run(7, QU, b, 32);
    CHECK(!memcmp(a, b, sizeof(a)), "same seed, same order");
    delayed_run(8, QU, c, 32);
    CHECK(memcmp(a, c, sizeof(a)), "another seed, another order");

    T_CASE("a queue whose order has a meaning keeps it");
    delayed_run(7, QO, NULL, 32);
    CHECK_U64(check_all(QO, 32), 0, "in order");
}

static void test_flush_group(void)
{
    const struct virtio_fault_config c = { .seed = 3, .delay_us = 5000, .reorder = true };

    T_CASE("completions of one vq_flush become visible together");
    setup(&c);
    submit(QO, 16);
    while (next_timer() != UINT64_MAX) {
        run_until(next_timer());
        CHECK_U64(drv_used(QO) % 2, 0, "half of a group is visible (%u)", drv_used(QO));
    }
    CHECK_U64(check_all(QO, 16), 0, "in order");
}

static void test_batch(void)
{
    const struct virtio_fault_config c = { .seed = 1, .batch = 4, .delay_us = 900 };

    T_CASE("a batch waits for its last completion, or for the longest wait");
    setup(&c);
    submit(QU, 3);
    CHECK_U64(drv_used(QU), 0, "three of four");
    submit(QU, 1);
    CHECK_U64(drv_used(QU), 4, "the fourth releases all");
    CHECK_U64(g_notify[QU], 1, "one notification");
    submit(QU, 1);
    run_until(g_now + 899);
    CHECK_U64(drv_used(QU), 4, "still waiting");
    run_until(g_now + 1);
    CHECK_U64(drv_used(QU), 5, "the longest wait is over");
}

static void test_notifications(void)
{
    struct virtio_fault_config c = { .seed = 5, .irq_delay_us = 5000 };
    unsigned merged;

    T_CASE("a late notification covers the completions in between");
    setup(&c);
    submit(QU, 8);
    CHECK_U64(drv_used(QU), 8, "visible at once");
    merged = g_notify[QU];
    CHECK(merged == 0, "%u notifications already", merged);
    run_until(g_now + 5000);
    CHECK_U64(g_notify[QU], 1, "one for all");

    T_CASE("extra notifications come before the completion is visible");
    c = (struct virtio_fault_config){ .seed = 5, .delay_us = 5000, .irq_extra = 100 };
    setup(&c);
    submit(QU, 1);
    CHECK_U64(drv_used(QU), 0, "nothing to see");
    CHECK_U64(g_notify[QU], 1, "yet notified");
    run_until(g_now + 5000);
    CHECK_U64(g_notify[QU], 2, "and again with the completion");

    T_CASE("configuration changes");
    c = (struct virtio_fault_config){ .seed = 5, .config = 100 };
    setup(&c);
    submit(QU, 1);
    run_until(g_now);
    CHECK_U64(g_notify_config, 1, "one for the flush");
    CHECK_U64(drv_used(QU), 1, "the completion is not held");
}

static void test_reset(void)
{
    const struct virtio_fault_config c = { .seed = 1, .delay_us = 5000, .irq_delay_us = 5000 };

    T_CASE("after a reset the device does not touch the queue");
    setup(&c);
    submit(QU, 4);
    virtio_set_status(&g_vd, 0);
    memset(g_ram + DRV_RING(QU, 2), 0xEE, 4096);
    memset(g_notify, 0, sizeof(g_notify));
    run_until(g_now + 100000);
    CHECK_U64(drv_used(QU), 0xEEEE, "used idx untouched");
    CHECK_U64(g_notify[QU], 0, "no notification");
    drv_start(&g_vd, 0);
    while (drv_io_run())
        ;
    memset(g_served, 0, sizeof(g_served));
    submit(QU, 4);
    CHECK(drv_used(QU) < 4, "faults apply to the queue enabled again");
    run_until(g_now + 100000);
    check_all(QU, 4);

    T_CASE("completions held at a reset do not reach the queue set up after it");
    setup(&c);
    submit(QU, 4);
    virtio_set_status(&g_vd, 0);
    drv_start(&g_vd, 0);
    memset(g_notify, 0, sizeof(g_notify));
    run_until(g_now + 100000);
    CHECK_U64(drv_used(QU), 0, "no request, no completion");
    CHECK_U64(g_notify[QU], 0, "no notification");
}

static void test_settle_and_stop(void)
{
    const struct virtio_fault_config c = { .seed = 1, .batch = 60, .delay_us = 1000000 };

    T_CASE("a control request sees the earlier requests completed");
    setup(&c);
    submit(QU, 4);
    CHECK_U64(drv_used(QU), 0, "held");
    submit(QC, 1);
    CHECK_U64(drv_used(QU), 4, "completed before the control request");
    CHECK(g_notify[QU] >= 1, "and notified");
    CHECK_U64(drv_used(QC), 0, "the control request itself is held");

    T_CASE("stopping hands everything over");
    setup(&c);
    submit(QU, 4);
    virtio_faults_stop(&g_vd);
    check_all(QU, 4);
    CHECK_U64(g_notify[QU], 1, "notified");
    submit(QU, 1);
    CHECK_U64(drv_used(QU), 5, "back to normal");
    CHECK_U64(g_notify[QU], 2, "back to normal");
}

static void access_reg(unsigned n)
{
    const uint8_t v = 0;

    while (n--)
        virtio_accessed(&g_vd, false, 0x14, 1, &v);
}

static void test_at(void)
{
    struct virtio_fault_config c = { .seed = 1, .at = 3, .action = VIRTIO_FAULT_IRQ,
                                     .stall_us = 77 };

    T_CASE("a step acts once, at the register access with its number");
    setup(&c);
    access_reg(2);
    CHECK_U64(g_notify[QU], 0, "too early");
    CHECK_U64(g_vm.access_stall_us, 0, "too early");
    access_reg(1);
    CHECK_U64(g_notify[QU] + g_notify[QO] + g_notify[QC], NQ, "one per queue");
    CHECK_U64(g_vm.access_stall_us, 77, "the access is slow");
    g_vm.access_stall_us = 0;
    access_reg(9);
    CHECK_U64(g_notify[QU], 1, "only once");
    CHECK_U64(g_vm.access_stall_us, 0, "only once");

    c.action = VIRTIO_FAULT_CONFIG;
    setup(&c);
    access_reg(3);
    CHECK_U64(g_notify_config, 1, "configuration change");

    c = (struct virtio_fault_config){ .at = 1, .action = VIRTIO_FAULT_RELEASE, .batch = 60,
                                      .delay_us = 1000000 };
    setup(&c);
    submit(QU, 4);
    CHECK_U64(drv_used(QU), 0, "held");
    access_reg(1);
    check_all(QU, 4);

    T_CASE("before DRIVER_OK a step can only be slow");
    c = (struct virtio_fault_config){ .at = 1, .action = VIRTIO_FAULT_IRQ, .stall_us = 5 };
    setup(&c);
    virtio_set_status(&g_vd, 0);
    memset(g_notify, 0, sizeof(g_notify));
    access_reg(1);
    CHECK_U64(g_notify[QU], 0, "a device must not notify yet");
    CHECK_U64(g_vm.access_stall_us, 5, "slow");
    g_vm.access_stall_us = 0;
}

static void test_wrong(void)
{
    struct virtio_fault_config c = { .seed = 1, .wrong = VIRTIO_FAULT_WRONG_LEN };

    T_CASE("wrong= spoils the first completion only");
    setup(&c);
    submit(QU, 3);
    CHECK_U64(drv_used(QU), 3, "len: every request is used");
    CHECK(drv_used_len(QU, 0) > 512, "len: longer than the buffer");
    CHECK_U64(drv_used_len(QU, 1), 6, "len: the next one is right");
    c.wrong = VIRTIO_FAULT_WRONG_ID;
    setup(&c);
    submit(QU, 3);
    CHECK(used_id(QU, 0) >= 32768, "id: outside any queue");
    CHECK_U64(used_id(QU, 1), 1, "id: the next one is right");
    c.wrong = VIRTIO_FAULT_WRONG_REPEAT;
    setup(&c);
    submit(QU, 3);
    CHECK_U64(drv_used(QU), 4, "repeat: one entry too many");
    CHECK_U64(used_id(QU, 1), used_id(QU, 0), "repeat: the same buffer");
}

static void test_refused(void)
{
    struct virtio_fault_config c = { .reorder = true };

    T_CASE("settings that the device cannot honour are refused");
    virtio_faults_stop(&g_vd);
    g_vd.unordered_queues = 0;
    CHECK(virtio_faults_start(&g_vd, &c) != VMM_OK, "reorder without independent requests");
    CHECK(strstr(g_last_log, "reorder"), "reason: %s", g_last_log);
    g_vd.unordered_queues = 1u << QU | 1u << QC;
    c = (struct virtio_fault_config){ .delay_us = 5 };
    g_vd.offloaded = true;
    CHECK(virtio_faults_start(&g_vd, &c) != VMM_OK, "queues processed elsewhere");
    g_vd.offloaded = false;
    CHECK(!g_vd.hooks, "nothing was installed");
}

static void test_log(void)
{
    struct virtio_fault_config c = { .seed = 9, .delay_us = 5000, .irq_extra = 50, .config = 50 };
    char path[] = "/tmp/faults-test-XXXXXX", text[2][8192];
    unsigned i, lines = 0;
    int fd = mkstemp(path);

    T_CASE("the log tells every step, and repeats for the same seed");
    close(fd);
    c.log = path;
    for (i = 0; i < 2; i++) {
        char *out = text[i], line[256];
        FILE *f;

        setup(&c);
        submit(QU, 16);
        access_reg(1);
        run_until(g_now + 5000);
        virtio_faults_stop(&g_vd);
        f = fopen(path, "r");
        for (lines = 0; fgets(line, sizeof(line), f); lines++)
            out = stpcpy(out, strchr(line, ' '));   /* 去掉时刻 */
        fclose(f);
    }
    unlink(path);
    CHECK(lines > 16, "%u lines", lines);
    CHECK(strstr(text[0], " q0 completion 16 written 20 held "), "text: %s", text[0]);
    CHECK(strstr(text[0], " access 1 R1 offset 0x14 value 0x0\n"), "text: %s", text[0]);
    CHECK(!strcmp(text[0], text[1]), "the same steps");
}

int main(int argc, char **argv)
{
    T_MAIN_BEGIN();
    g_vd = (struct virtio_dev){
        .name = "toy", .device_id = 4, .ops = &toy_ops, .nr_queues = NQ, .queue_size = 64,
        .unordered_queues = 1u << QU | 1u << QC,
    };
    drv_attach(&g_vd);
    lock_take(&g_vm.io_lock);
    lock_release(&g_vm.io_lock);
    test_delay();
    test_order();
    test_flush_group();
    test_batch();
    test_notifications();
    test_reset();
    test_settle_and_stop();
    test_at();
    test_wrong();
    test_refused();
    test_log();
    return t_finish();
}
