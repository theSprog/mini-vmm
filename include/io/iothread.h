/* include/io/iothread.h — 用户创建的 I/O 线程（--iothread），设备把队列分给它们
 *
 * 主循环是一个线程，它要照看全部后端、monitor 和没有另外安排的 virtio 队列，其中任何一个
 * 的一次慢 I/O 都会让别的等着。--iothread id=ID 多创建一个事件循环，--device 的
 * iothreads=ID1:ID2... 指定这个设备的队列由哪几个循环处理。队列怎样分组、第几组归哪个
 * 循环由设备类型决定（virtio/virtio.h 的 struct virtio_queue_group）。
 *
 * 和 netdev=、drive= 这类后端引用的规则不同：几个设备可以共用一个线程，因为线程不属于
 * 哪个设备，它们的回调只是排在同一个循环里；没有设备用的线程也允许，它只是一直睡着。
 *
 * 生命周期：
 *   解析阶段  iothread_parse 只分配对象；全部参数解析完之后，iothread_link 把每个设备的
 *            iothreads= 解析成循环的列表
 *   启动阶段  iothread_init_all 必须在设备 attach 之前（attach 往循环里登记 fd），
 *            iothread_start_all 在全部登记完之后
 *   结束      vCPU 都停下之后 iothread_stop_all，返回后不再有回调，之后才能关后端；
 *            iothread_destroy_all 释放循环
 */
#ifndef IO_IOTHREAD_H
#define IO_IOTHREAD_H

#include "backend.h"
#include "io/event_loop.h"

struct vmm_device;

struct iothread {
    BACKEND_HDR;                /* id、arg，见 backend.h；user 不用 */
    struct event_loop loop;
};

/* --iothread 的参数值，如 "id=io0"。失败时已打印原因 */
int  iothread_parse(const char *arg, struct iothread **out);

/* 解析每个设备的 iothreads=，填写它的 iothreads 和 nr_iothreads。要求引用的 id 存在、
 * 一个设备的列表里不重复。失败时已打印原因，一次报出所有错误 */
int  iothread_link(struct vmm_device *devs, int nr_devs, struct iothread *const *its, int nr);

int  iothread_init_all(struct iothread *const *its, int nr);
int  iothread_start_all(struct iothread *const *its, int nr);
void iothread_stop_all(struct iothread *const *its, int nr);
/* 没有初始化过的也可以传进来 */
void iothread_destroy_all(struct iothread *const *its, int nr);

#endif /* IO_IOTHREAD_H */
