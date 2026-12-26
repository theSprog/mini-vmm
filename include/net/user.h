/* include/net/user.h — 运行中查看和改变 --netdev user
 *
 * 协议栈只在它自己的 I/O 线程上运行，里面没有锁；那个线程可能不是主循环（设备的 iothreads=）。所以
 * 别的线程要用它时，把要做的事交给那个线程去做。
 */
#ifndef NET_USER_H
#define NET_USER_H

#include <stdio.h>

#include "net/user_forward.h"

struct monitor;
struct netdev_user;

struct user_job {
    struct user_job *next;
    /* 在 u 的线程上调用一次，可以释放 j。u 只在调用期间能用 */
    void (*run)(struct user_job *j, struct netdev_user *u);
};

/* id 是 NULL 时是唯一的那一个。没有、或者有几个却没有说是哪个时返回 NULL */
struct netdev_user *netdev_user_find(const char *id);
/* 主循环的线程上调用 */
void netdev_user_submit(struct netdev_user *u, struct user_job *j);
/* 所有 I/O 线程都停止之后调用：还没有轮到的在这里做完，提交的人总能等到 */
void netdev_user_finish_jobs(void);

/* 只能在 user_job 里调用。前两个失败时已打印原因 */
int  netdev_user_forward_add(struct netdev_user *u, const struct user_forward_rule *r);
int  netdev_user_forward_remove(struct netdev_user *u, const struct user_forward_rule *r);
/* 转发的规则、现在的流和连接、不为 0 的计数 */
void netdev_user_report(struct netdev_user *u, FILE *f);

/* 命令 hostfwd_add、hostfwd_remove、info usernet，见 user_monitor.c */
int  user_monitor_register(struct monitor *m);

#endif /* NET_USER_H */
