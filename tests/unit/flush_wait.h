/* 等待 I/O 线程在 flush 时报告的状态变化。 */
#ifndef TEST_FLUSH_WAIT_H
#define TEST_FLUSH_WAIT_H

#include <pthread.h>
#include <semaphore.h>
#include <stdbool.h>
#include <time.h>

#include "harness.h"

/* flush 后由 I/O 线程通知。主线程可能在通知前就读到一半的结果，
 * 所以条件检查和更新必须持同一把锁，信号量只用来唤醒。 */
static sem_t g_changed;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCKED(stmt)                                                            \
    do {                                                                        \
        pthread_mutex_lock(&g_lock);                                            \
        stmt;                                                                   \
        pthread_mutex_unlock(&g_lock);                                          \
    } while (0)

/* 等到 cond 成立，每次 flush 之后看一次。上限只兜它永远不来的情况 */
#define WAIT_UNTIL(cond)                                                        \
    do {                                                                        \
        struct timespec limit_;                                                 \
                                                                                \
        clock_gettime(CLOCK_REALTIME, &limit_);                                 \
        limit_.tv_sec += 10;                                                    \
        for (;;) {                                                              \
            bool met_;                                                          \
                                                                                \
            LOCKED(met_ = (cond));                                              \
            if (met_)                                                           \
                break;                                                          \
            if (sem_timedwait(&g_changed, &limit_) < 0) {                       \
                CHECK(false, "%s did not happen", #cond);                       \
                break;                                                          \
            }                                                                   \
        }                                                                       \
    } while (0)

#endif /* TEST_FLUSH_WAIT_H */
