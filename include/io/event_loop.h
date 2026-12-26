/* include/io/event_loop.h — 独立于 vCPU 的 I/O 线程
 *
 * 一个事件循环是一个 epoll 线程。主循环（线程名 "io"）照看所有后端 fd：终端、
 * TAP、socket；用户可以再创建几个，让设备把队列分过去（io/iothread.h）。fd 可读/可写时
 * 线程调用注册时给的回调，回调在这个线程里更新设备状态、注入中断。vCPU 线程只处理 guest 的 exit，不阻塞在后端
 * I/O 上：guest 访问设备寄存器时，数据要么已经在设备模型里，要么由回调
 * 稍后送进来，KVM_RUN 不会因为 host 侧没有数据而停住。
 *
 * 线程模型
 *   evl_add / evl_del 只能在 evl_start 之前或者在回调里（即 I/O 线程上）调用，
 *   从别的线程调用返回 VMM_ERR_INVAL。这样派发时读处理器表不用加锁，槽位
 *   也不会在派发中途换主人；别的线程需要 I/O 线程做事时，应当写一个由 I/O
 *   线程监听的 eventfd，而不是直接改表。
 *   evl_mod 任意线程都可以调用：它不改表，只在 table_lock 下找到槽位。从别的
 *   线程关掉一个 fd 的事件时，已经取出的那一批里可能还有它，回调会再来一次，
 *   所以回调要自己判断这时还该不该处理。
 *
 * 加锁
 *   调用回调时不持任何锁。回调更新没有自己锁的设备时先拿 vm->io_lock，和 vCPU
 *   线程的 exit 分发串行；设备有自己的锁时只拿那把锁即可。锁的层级见 lock.h。
 *   table_lock 只在 evl_* 内部持有，里面不拿别的锁。
 *
 * 回调约定
 *   epoll 用水平触发：回调一次只需要处理它能处理的部分，剩下的数据下一轮
 *   还会再报。收到 EPOLLHUP / EPOLLERR 或读到 EOF 时，回调负责 evl_del
 *   自己的 fd，否则水平触发会让同一个事件无限重报。
 */
#ifndef IO_EVENT_LOOP_H
#define IO_EVENT_LOOP_H

#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>

/* virtio 设备每个队列占一个 fd，最多 31 个设备 x 32 个队列；用户态网络的每条流和每条连接
 * 也各占一个，上限由它自己规定。2048 放得下任何配置。用定长表是为了让处理器槽位的地址在整个生命周期里不变
 * （见 slot 的注释） */
#define EVL_MAX_HANDLERS 2048

/* events 是 epoll_wait 报上来的 EPOLLIN / EPOLLOUT / EPOLLHUP / EPOLLERR 组合 */
typedef void (*evl_handler_fn)(void *opaque, int fd, uint32_t events);

struct evl_slot {
    int             fd;
    evl_handler_fn  fn;         /* NULL 表示空闲或已删除 */
    void           *opaque;
    /* 本轮 epoll_wait 结果处理完之前被删掉的槽位暂不复用：同一批结果里可能
     * 还有它的事件，epoll_event.data 指向的是槽位，复用的话这个陈旧事件会
     * 被派发给新注册的 fd */
    bool            retired;
};

struct event_loop {
    int             epfd;
    int             stop_fd;    /* eventfd，evl_stop 写它把 I/O 线程从 epoll_wait 唤醒 */
    pthread_t       thread;
    char            name[16];
    bool            started;
    bool            dispatching;    /* I/O 线程正在派发一批事件 */
    bool            any_retired;    /* 有槽位 retired，派发完要扫一遍表 */
    /* 改表的一方只有一个线程；锁挡的是别的线程上的 evl_mod 同时在查表 */
    pthread_mutex_t table_lock;
    struct evl_slot slots[EVL_MAX_HANDLERS];
};

int  evl_init(struct event_loop *l);

/* 注册 fd。fd 不支持 poll（普通文件、/dev/null）时 epoll_ctl 报 EPERM，
 * 返回 VMM_ERR_UNSUPPORTED 且不打日志，由调用方决定这算不算错误 */
int  evl_add(struct event_loop *l, int fd, uint32_t events,
             evl_handler_fn fn, void *opaque);
int  evl_del(struct event_loop *l, int fd);
/* 改变已注册 fd 关心的事件，例如暂时传 0 停止接收 EPOLLIN（流控），之后
 * 再改回来。和 evl_del + evl_add 相比不占用新槽位，也不会让同一批结果里
 * 的陈旧事件指向别的 fd。任意线程，见文件头“线程模型” */
int  evl_mod(struct event_loop *l, int fd, uint32_t events);

/* name 是线程名，用 ps -L 和 /proc 能看到。内核只存 15 个字符，更长的截断 */
int  evl_start(struct event_loop *l, const char *name);
/* 唤醒并 join I/O 线程；返回后不会再有回调在运行，可以再次 evl_start。未启动时直接返回 */
void evl_stop(struct event_loop *l);
void evl_destroy(struct event_loop *l);

#endif /* IO_EVENT_LOOP_H */
