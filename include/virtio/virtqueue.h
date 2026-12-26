/* include/virtio/virtqueue.h — virtqueue 的设备侧，split 和 packed 两种格式
 *
 * 只管环在 guest 内存里的布局和读写顺序，不认识任何 transport 和设备。
 * 格式由 struct vq_config 的 packed 选（协商了 VIRTIO_F_RING_PACKED），
 * 下面的接口对两种格式完全一样，设备代码不知道自己用的是哪种：
 *   split   descriptor table、avail ring、used ring 三块，和驱动之间靠
 *           avail.idx / used.idx 同步
 *   packed  只有一个 descriptor ring，驱动和设备都在上面写，靠每个描述符
 *           flags 里的 AVAIL / USED 位和双方各自的 wrap counter 同步；另有
 *           driver / device 两个 event suppression 结构
 * 实现分在 virtqueue.c（split 和公共部分）和 virtqueue_packed.c。
 *
 * GPA 到 HVA 的转换由调用方
 * 经 struct vq_mem 提供，队列地址和协商结果经 struct vq_config 传进来，
 * 通知 guest（MSI-X / INTx）由调用方根据 vq_should_interrupt 自己做。
 * 这样单元测试和 fuzz 可以用一块合成的内存镜像扮演驱动。
 *
 * 线程模型：一个队列只由一个线程操作（处理它的 I/O 线程），这里没有锁。
 * 和 guest 之间的同步只靠环里的 idx 字段（split）或描述符的 flags（packed）
 * 加内存屏障，规则写在各函数旁。
 *
 * 处理一个队列的标准循环（漏掉最后的 vq_kick_enable 复查会丢通知：
 * 驱动在关通知期间放进来的 buffer 不会再有 kick）：
 *
 *     do {
 *         vq_kick_disable(q);
 *         while (vq_pop(q, &e) == VQ_GOT) {
 *             ...处理 e，written 是写进 in 段的字节数...
 *             vq_push(q, &e, written);
 *         }
 *         vq_flush(q);
 *         if (vq_should_interrupt(q))
 *             ...通知 guest...
 *     } while (vq_kick_enable(q));
 *
 * guest 违反 spec（越界、成环、方向错、idx 乱跳、chain 没有整条可用……）时
 * 整个队列进入 broken
 * 状态，只打一条诊断（queue、desc、flags、len、GPA），之后 vq_pop 一律返回
 * VQ_BROKEN，直到 vq_reset。不尝试跳过坏 chain 继续：坏 chain 没法完整地
 * push 回去（head 本身可能就越界），驱动永远等不到它；而写出坏 chain 的
 * 驱动，环里其余内容也不可信，继续处理只会把错误扩散成更难查的现象。
 * transport 看到 broken 后按 spec 置 DEVICE_NEEDS_RESET 并发配置变更中断。
 */
#ifndef VMM_VIRTIO_VIRTQUEUE_H
#define VMM_VIRTIO_VIRTQUEUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

/* spec 规定两种格式的 Queue Size 最大都是 32768。split 还要求是 2 的幂，
 * packed 不要求 */
#define VQ_MAX_SIZE 32768

/* 环里的 descriptor flags 和 avail/used flags，取值来自 spec */
#define VQ_DESC_F_NEXT          1
#define VQ_DESC_F_WRITE         2
#define VQ_DESC_F_INDIRECT      4
#define VQ_AVAIL_F_NO_INTERRUPT 1
#define VQ_USED_F_NO_NOTIFY     1

/* guest 内存访问。map 成功时返回 0 并写 *hva，保证 [gpa, gpa+len) 在 HVA
 * 上连续可访问，直到 vq_reset；失败返回非 0，*hva 不动。len 总是 > 0。
 * 跨 memory slot 的范围由 map 拒绝，virtqueue 不拆分：拆开后一个
 * descriptor 对应多个 seg，seg 和 descriptor 不再一一对应，cap 的含义和
 * 诊断里的 desc index 都会跟着变。 */
struct vq_mem {
    int  (*map)(void *opaque, uint64_t gpa, uint64_t len, void **hva);
    void  *opaque;
};

/* 驱动经 transport 写下的队列参数。event_idx、indirect、packed 是协商结果
 * （VIRTIO_F_EVENT_IDX、VIRTIO_F_INDIRECT_DESC、VIRTIO_F_RING_PACKED）。
 * 三个地址是 transport 的 descriptor / driver / device area：split 时分别是
 * descriptor table、avail ring、used ring，packed 时是 descriptor ring、
 * driver event suppression、device event suppression */
struct vq_config {
    uint16_t index;     /* 只用于诊断 */
    uint16_t num;       /* Queue Size，1..VQ_MAX_SIZE，split 时是 2 的幂 */
    uint64_t desc_gpa;  /* 16 字节对齐 */
    uint64_t avail_gpa; /* split 2 字节对齐，packed 4 字节对齐 */
    uint64_t used_gpa;  /* 4 字节对齐 */
    bool     event_idx;
    bool     indirect;
    bool     packed;
};

/* buffer 的一段。hva 指向 guest 内存，从 vq_pop 到 vq_push 或 vq_reset
 * 之间有效。gpa 只用于诊断 */
struct vq_seg {
    void     *hva;
    uint64_t  gpa;
    uint32_t  len;
};

/* 一个取出的 chain 的凭据：push 归还和 rewind 退回都只需要它，设备可以
 * 只留着它、丢掉 struct vq_elem 的其余部分。字段只由 virtqueue 解释 */
struct vq_ref {
    uint16_t id;        /* split：chain 头的 descriptor index；packed：buffer ID */
    uint16_t ndesc;     /* packed：chain 在 descriptor ring 里占的项数 */
    uint16_t cursor;    /* 取它之前设备在 avail 一侧的位置，vq_rewind 用 */
};

/* 一个 descriptor chain。seg 数组由调用方提供，容量 cap 是设备自己的上限
 * （例如 virtio-blk 的 seg_max），超过它算 guest 违规。前 n_out 段是设备
 * 读的（驱动写好的数据），后 n_in 段是设备写的；spec 要求设备可写的段全部
 * 排在只读段之后，顺序不对的 chain 在 vq_pop 里就被拒绝。长度为 0 的
 * descriptor 不占 seg：它不携带数据，gpa_to_hva 一类的接口也不接受 0 长度。
 * 每种设备对方向的要求（例如 virtio-rng 只要 in 段）由设备检查 n_out/n_in，
 * 不符时调 vq_fail_elem。 */
struct vq_elem {
    struct vq_ref  ref;
    uint16_t       n_out;
    uint16_t       n_in;
    struct vq_seg *seg;
    unsigned       cap;
};

enum vq_pop_result {
    VQ_EMPTY,   /* 没有新的 avail 条目 */
    VQ_GOT,     /* *e 填好了 */
    VQ_BROKEN,  /* 队列已 broken（可能就是这次发现的） */
};

struct vq_ring_desc;
struct vq_ring_avail;
struct vq_ring_used;
struct vq_packed_desc;
struct vq_event;

/* 完成的去向。装上之后 vq_push 和 vq_flush 不再碰环，只告诉它，由它决定什么时候、按什么
 * 次序用 vq_push_now 和 vq_flush_now 还给驱动。请求的数据在 vq_push 之前已经写好，推迟的只是
 * 驱动看到完成的时刻。两个回调和调用它们的函数持同一把锁 */
struct vq_sink {
    void (*push)(void *opaque, const struct vq_ref *ref, uint32_t written);
    void (*flush)(void *opaque);
};

/* 放在头文件里是为了让设备把它直接嵌进自己的结构体；字段只由
 * virtqueue.c 和 virtqueue_packed.c 读写 */
struct vq {
    struct vq_config cfg;
    struct vq_mem    mem;
    union {
        struct {
            struct vq_ring_desc  *desc;
            struct vq_ring_avail *avail;
            struct vq_ring_used  *used;
            uint16_t last_avail;     /* 下一个要取的 avail 条目，只由 vq_pop 推进 */
            uint16_t used_idx;       /* 下一个要写的 used 条目，只由 vq_push 推进 */
            uint16_t signalled_used; /* 上次判断要不要通知时的 used_idx */
        } split;
        struct {
            struct vq_packed_desc *desc;
            struct vq_event       *driver;   /* 驱动写：要不要 used buffer 通知 */
            struct vq_event       *device;   /* 设备写：要不要 kick */
            /* 位置都是 (项号, wrap counter)，wrap counter 从 1 开始，走过
             * 环尾翻转一次 */
            uint16_t next_avail;     /* 下一个要取的描述符，只由 vq_pop 推进 */
            bool     avail_wrap;
            uint16_t next_used;      /* 下一个 used 描述符写在哪，只由 vq_push 推进 */
            bool     used_wrap;
            /* 上次判断要不要通知时的 used 位置，按 used_lin() 线性化 */
            uint16_t signalled;
            /* 这一批里第一个 used 描述符的 flags 留到 vq_flush 才写，见
             * virtqueue_packed.c */
            uint16_t batch_slot;
            uint16_t batch_flags;
            bool     batch_open;
        } packed;
    };
    const struct vq_sink *sink;     /* NULL 表示直接写环 */
    void                 *sink_opaque;
    bool pushed;         /* 上次判断之后有没有 push 过 */
    bool enabled;
    bool broken;
};

/* 检查 cfg（Queue Size、三块环的对齐、完整落在 guest 内存里）并映射三块
 * 环。返回 0 成功；参数不合法时返回 VMM_ERR_GUEST，打一条诊断，队列进入
 * broken。 */
int  vq_enable(struct vq *q, const struct vq_config *cfg,
               const struct vq_mem *mem);

/* 已启用的 split 队列三块环映射到的 HVA，依次是 descriptor table、avail ring、
 * used ring。给要把队列转交给别人处理的调用方用，它们在 vq_reset 之前有效 */
void vq_split_rings(const struct vq *q, void *hva[3]);

/* split 队列下一个要取的 avail 条目，和 avail.idx 一样是不取模的计数。停下一个
 * 队列时用它告诉对方处理到了哪里 */
uint16_t vq_split_next_avail(const struct vq *q);

/* 让刚启用的 split 队列接着前一个设备进程停下的地方继续：从 used ring 里记的位置取下一个
 * buffer，也从那里写下一个完成。前一个进程取走而没有还的 buffer 会再做一遍。要求它按取的
 * 次序归还，并且重做没有害处；否则位置之前可能有没做的、之后可能有做过的 */
void vq_split_resume(struct vq *q);

/* 装上（sink 非 NULL）或去掉完成的去向。vq_enable 和 vq_reset 都会去掉它 */
void vq_set_sink(struct vq *q, const struct vq_sink *sink, void *opaque);

/* 回到未启用状态，清掉 broken。之前 pop 出来的 elem 全部作废 */
void vq_reset(struct vq *q);

bool vq_broken(const struct vq *q);

/* 取下一个 avail chain 填进 *e（e->seg、e->cap 由调用方事先设好） */
enum vq_pop_result vq_pop(struct vq *q, struct vq_elem *e);

/* 设备认定 e 不符合自己的要求（方向、长度……）时调用：打一条带全部段的
 * 诊断，队列进入 broken。why 是英文短语 */
void vq_fail_elem(struct vq *q, const struct vq_elem *e, const char *why);

/* 把 e 写进 used ring，written 是写进 in 段的总字节数。只写条目不发布：
 * 驱动要到 vq_flush 才看得到这一批，这样一批 push 只需一次屏障。只用到
 * e->ref，设备可以用留着的 ref 拼一个 elem 来 push */
void vq_push(struct vq *q, const struct vq_elem *e, uint32_t written);

/* ---- 按字节数处理 chain：驱动怎样切分描述符由它决定，设备只看字节 ---- */

/* n 段的总字节数 */
uint64_t vq_seg_len(const struct vq_seg *s, unsigned n);

/* 跳过 skip 字节之后的 len 字节，写成 iovec，返回 iovec 数（不超过 n）。
 * 段里不够这么多字节时只切到末尾 */
int vq_seg_slice(struct iovec *iov, const struct vq_seg *s, unsigned n, uint64_t skip,
                 uint64_t len);

/* 把 n 个 iovec 依次拷到 dst。拷出来的值要先检查再使用：之后编译器不会改回去
 * 重读 guest 内存，guest 在检查之后改它也不影响 */
void vq_iov_copy_out(void *dst, const struct iovec *iov, int n);

/* 退回 first 和它之后由 vq_pop 取出的所有 chain（都还没有 vq_push），下次
 * vq_pop 从 first 重新取。驱动看不到任何变化：设备取的时候只读不写，取没
 * 取过不留痕迹。用于“取够了才知道能不能用”的场合，例如 virtio-net 把一帧
 * 拆进多个接收 buffer，取到一半发现不够 */
void vq_rewind(struct vq *q, const struct vq_ref *first);

/* 发布到目前为止 push 的条目（release 写 used.idx） */
void vq_flush(struct vq *q);

/* 不经过 sink 的 vq_push 和 vq_flush，给 sink 用 */
void vq_push_now(struct vq *q, const struct vq_ref *ref, uint32_t written);
void vq_flush_now(struct vq *q);

/* vq_flush 之后调用：按 spec 的通知抑制规则判断要不要通知 guest（split：
 * EVENT_IDX 时看 used_event，否则看 avail.flags；packed：看 driver event
 * suppression 的 flags，DESC 模式时看 off_wrap）。上次判断之后没有 push 过
 * 时返回 false */
bool vq_should_interrupt(struct vq *q);

/* 请驱动不要再 kick（处理期间 kick 只会白白产生 exit） */
void vq_kick_disable(struct vq *q);

/* 重新请驱动为它之后放入的 buffer kick，然后复查环：返回 true 表示
 * 环里还有没取的 buffer（关通知期间来的，或者调用方自己留着没取的），
 * 驱动不会再为它们 kick。处理到环空为止的调用方必须再处理一轮；有意留着
 * buffer 的调用方（剩下的放不下要放的东西）可以停下，驱动下次放 buffer
 * 时会 kick */
bool vq_kick_enable(struct vq *q);

#endif /* VMM_VIRTIO_VIRTQUEUE_H */
