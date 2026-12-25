/* include/virtio/balloon.h — virtio 内存气球：把 guest 不用的内存还给 host
 *
 * host 不知道 guest 的哪些页空闲：页一旦被 guest 碰过，在 host 看来就一直在用。这个设备
 * 让 guest 自己说出来，有两种方式：
 *
 *   气球   host 定一个目标（num_pages），驱动从 guest 的分配器里拿走这么多页，把页号
 *          放进 inflate 队列。这些页 guest 自己也不能用了，所以 guest 的可用内存变小。
 *          目标降低时驱动经 deflate 队列说明要拿回哪些页
 *   上报   驱动把分配器里此刻空闲的大块内存放进 reporting 队列，设备归还请求之后 guest
 *          随时可以用它们。guest 的可用内存不变，host 只是暂时省下这些页
 *
 * 设备对两者做的事相同：mem_discard。拿回来时什么都不用做，guest 一碰，host 就分配新页，
 * 所以 deflate 请求只需要归还，也不要求驱动等到归还之后才使用
 * （VIRTIO_BALLOON_F_MUST_TELL_HOST 不提供：它是给归还 inflate 请求之后还会去动那些页的
 * 设备用的）。
 *
 * 目标是请求不是命令：驱动拿不到页时停在半路，过一会再试；没有驱动时什么都不发生。
 * 实际的进度由驱动写在配置空间的 actual 里。目标属于 host，设备复位时保留，guest 重启后
 * 的驱动读到它，重新开始充气。
 *
 * 统计队列的方向和别的队列相反：驱动事先放一个装满数字的 buffer，设备留着它；host 想要
 * 新的数字时把旧 buffer 还回去，驱动收到通知后重新统计，再放一个进来。
 *
 * 不提供 VIRTIO_BALLOON_F_FREE_PAGE_HINT：它让迁移跳过空闲页，被提示的页内容可以丢，但
 * guest 不等设备归还就能重用，不能用来释放内存。
 *
 * 限制：
 *   - guest 里没有驱动、或者驱动不配合时，host 拿不回内存，这个设备不能当作内存上限。
 *   - 气球里的 4 KiB 页零散地落在 host 的透明大页里，还掉它们会把大页拆开；khugepaged
 *     之后可能把仍有页在用的那些 2 MiB 重新合成大页，还掉的页又被分配出来。整块的上报
 *     没有这两个问题。
 *   - 一个 VM 只能有一个：Linux 的空闲页上报只接受一个设备，第二个的驱动加载失败。
 *
 * 参考：OASIS VirtIO 1.4 第 5.5 节（Traditional Memory Balloon Device）；
 * linux/virtio_balloon.h。
 */
#ifndef VMM_VIRTIO_BALLOON_H
#define VMM_VIRTIO_BALLOON_H

#include <linux/virtio_balloon.h>

#include "devices/device.h"
#include "virtio/virtio.h"

struct monitor;

#define VIRTIO_BALLOON_QUEUE_SIZE  128
/* 一个 inflate/deflate 请求最多带的页号数。协议没有规定上限；一个请求在持 io_lock 时一
 * 次做完，不设上限的话 guest 用一个请求就能让整个 VMM 停很久 */
#define VIRTIO_BALLOON_MAX_PFNS    65536u

/* 队列号由 spec 固定，没有协商对应 feature 的队列空着。Linux 的驱动不是这样编号的：它跳过
 * 没有协商的队列，后面的依次前移，所以这里不提供 FREE_PAGE_HINT 时，它的上报队列是 3 号
 * 而不是 4 号（QEMU 的设备也这样排）。3 号因此没有别的用途，两个号都当上报队列。复查这一
 * 点看 Linux 各 transport 的 find_vqs：队列号是数组下标，还是只在队列有名字时才加一 */
enum virtio_balloon_queue {
    VIRTIO_BALLOON_VQ_INFLATE,
    VIRTIO_BALLOON_VQ_DEFLATE,
    VIRTIO_BALLOON_VQ_STATS,
    VIRTIO_BALLOON_VQ_REPORTING_COMPACT,
    VIRTIO_BALLOON_VQ_REPORTING,
    VIRTIO_BALLOON_NR_VQS,
};

/* 以下字段都在持 io_lock 时访问 */
struct virtio_balloon {
    struct virtio_dev            vd;
    struct virtio_balloon_config cfg;           /* 小端 */
    struct vq_seg                seg[VIRTIO_BALLOON_QUEUE_SIZE];

    /* 设备手里的统计 buffer，内容已经取到 stats 里 */
    bool                         stats_held;
    struct vq_ref                stats_ref;
    /* 驱动最近一次给的统计，下标是 VIRTIO_BALLOON_S_*；驱动没有给的项 have 里没有它 */
    uint64_t                     stats[VIRTIO_BALLOON_S_NR];
    uint32_t                     stats_have;
    /* 到了一份新的统计（fresh），或者设备复位、不会再到了。在持 io_lock 时调用 */
    void                       (*stats_done)(void *opaque, bool fresh);
    void                        *stats_opaque;

    /* 累计还给 host 的字节数，同一页还几次就算几次 */
    uint64_t                     inflated, reported;
};

/* 填好 b->vd，之后交给某个 transport 挂载。b 已清零，stats_done 由调用方填 */
void virtio_balloon_init(struct virtio_balloon *b, const char *name, bool deflate_on_oom,
                         bool free_page_reporting);

/* 要驱动在气球里放 pages 个 4 KiB 页 */
void     virtio_balloon_set_target(struct virtio_balloon *b, uint32_t pages);
uint32_t virtio_balloon_target(const struct virtio_balloon *b);
uint32_t virtio_balloon_actual(const struct virtio_balloon *b);

/* 要一份新的统计，到了之后调 stats_done。返回 false 表示驱动没有在工作，不会有结果；上一
 * 次的还没有到时，这次和它一起等 */
bool virtio_balloon_request_stats(struct virtio_balloon *b);

/* --device virtio-balloon-pci / virtio-balloon-mmio，属性：
 *   deflate-on-oom=on|off        默认 off。guest 内存耗尽时驱动可以自己把页拿回去，先于
 *                                杀进程；host 因此不能指望目标一直被满足
 *   free-page-reporting=on|off   默认 off。每块空闲内存 guest 再用时要重新缺页，换来
 *                                host 不必等到有人下命令就能拿回内存 */
extern const struct vmm_device_type virtio_balloon_pci_device_type;
extern const struct vmm_device_type virtio_balloon_mmio_device_type;

/* monitor 的 balloon 和 info balloon */
int  virtio_balloon_monitor_register(struct monitor *m);
/* I/O 线程停下之后、monitor_close 之前调用：结束还在等统计的 info balloon */
void virtio_balloon_stop(void);

#endif /* VMM_VIRTIO_BALLOON_H */
