// SPDX-License-Identifier: GPL-2.0
/* tools/guest/kv/virtio_kv.c — virtio-kv 设备的 Linux 驱动
 *
 * 设备的行为由 kv_abi.h 规定，字符设备接口由 kv_ioctl.h 规定。寄存器、环和中断都由 virtio 核心
 * 处理，驱动因此不知道设备挂在 PCI 还是 MMIO 上、环是 split 还是 packed。它自己负责的是：
 *
 *   请求的内存   struct kv_cmd 从放进队列起属于设备，直到设备归还，或者设备复位之后由驱动收
 *                回。睡在 done 上的线程是它的所有者，醒来之后才能释放。它必须来自 kmalloc：
 *                内核栈可能在 vmalloc 区里，不能给设备 DMA。
 *   队列满       不报错，睡到有 buffer 归还。
 *   等待         可以被信号打断。交给设备的 buffer 拿不回来，所以打断的办法是请设备结束它
 *                （CANCEL），再等它真的被归还。取消要用的内存和等待一起分配，保证到时候一定能
 *                发出去。
 *   设备消失     解绑、热拔出、休眠时线程可能正睡在各处，文件也可能还开着，见 kv_stop。
 *                struct kv_dev 有引用计数，活到最后一个文件关闭。
 *
 * 锁的次序是先 kv->state 后 q->lock。
 *   kv->state    读者是正在使用队列的人，写者是启动和停止设备的人。通知设备要访问队列，又不该
 *                在自旋锁里做，因为它可能引起一次 VM exit，所以靠它保证那时队列还在。
 *   q->lock      virtio 核心要求同一个队列的 add、kick_prepare、get_buf 串行。中断里也要拿。
 */
#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/rwsem.h>
#include <linux/scatterlist.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "kv_abi.h"
#include "kv_ioctl.h"

#define KV_MAX_VQS 2
/* 设备允许更长的键和值时也只用到这么长：一个请求的内存要 kmalloc 能给，长度相加也不能溢出 */
#define KV_MAX_LEN SZ_1M

static DEFINE_IDA(kv_ida);

struct kv_queue {
	spinlock_t         lock;
	struct virtqueue  *vq;
	wait_queue_head_t  room;	/* 睡着的线程在等队列空出位置 */
};

struct kv_dev {
	struct kref           ref;
	struct virtio_device *vdev;
	struct rw_semaphore   state;
	bool                  running;	/* 队列存在，设备在工作 */
	unsigned int          nr_vqs;
	struct kv_queue       q[KV_MAX_VQS];
	atomic64_t            tags;
	struct work_struct    config_work;

	u32                   max_key_len, max_value_len;
	u64                   capacity;
	u64                   features;

	int                   id;
	char                  name[16];
	struct miscdevice     misc;
};

struct kv_cmd {
	struct completion     done;
	int                   err;	/* 非 0：设备没有回答 */
	u32                   written;	/* 设备写了多少字节 */
	void                 *out;	/* 键和值 */
	void                 *in;	/* 返回的数据 */
	u32                   out_len, in_len;
	struct scatterlist    sg[4];
	struct virtio_kv_req  req;
	/* 设备写的部分独占 cacheline：DMA 不和 CPU 缓存一致的机器上，作废这一行不会丢掉 CPU 写
	 * 在旁边的字段 */
	struct virtio_kv_resp resp ____cacheline_aligned;
};

/* ------------------------------------------------------------------ */
/* 一个请求                                                            */
/* ------------------------------------------------------------------ */

static void kv_cmd_free(struct kv_cmd *cmd)
{
	if (!cmd)
		return;
	kfree(cmd->out);
	kfree(cmd->in);
	kfree(cmd);
}

static struct kv_cmd *kv_cmd_alloc(u16 type, u16 flags, u32 key_len, u32 value_len, u32 in_len)
{
	struct kv_cmd *cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);

	if (!cmd)
		return NULL;
	init_completion(&cmd->done);
	cmd->req.type    = cpu_to_le16(type);
	cmd->req.flags   = cpu_to_le16(flags);
	cmd->req.key_len = cpu_to_le32(key_len);
	cmd->out_len     = key_len + value_len;
	cmd->in_len      = in_len;
	if (cmd->out_len)
		cmd->out = kmalloc(cmd->out_len, GFP_KERNEL);
	if (cmd->in_len)
		cmd->in = kmalloc(cmd->in_len, GFP_KERNEL);
	if ((cmd->out_len && !cmd->out) || (cmd->in_len && !cmd->in)) {
		kv_cmd_free(cmd);
		return NULL;
	}
	return cmd;
}

/* 放进队列并通知设备。-ENOSPC 表示队列此刻放不下 */
static int kv_try_submit(struct kv_dev *kv, struct kv_queue *q, struct kv_cmd *cmd)
{
	struct scatterlist *sgs[4];
	unsigned int out = 0, in = 0;
	bool notify = false;
	unsigned long flags;
	int r = -ENODEV;

	sg_init_one(&cmd->sg[0], &cmd->req, sizeof(cmd->req));
	sgs[out++] = &cmd->sg[0];
	if (cmd->out_len) {
		sg_init_one(&cmd->sg[1], cmd->out, cmd->out_len);
		sgs[out++] = &cmd->sg[1];
	}
	sg_init_one(&cmd->sg[2], &cmd->resp, sizeof(cmd->resp));
	sgs[out + in++] = &cmd->sg[2];
	if (cmd->in_len) {
		sg_init_one(&cmd->sg[3], cmd->in, cmd->in_len);
		sgs[out + in++] = &cmd->sg[3];
	}

	down_read(&kv->state);
	if (kv->running) {
		spin_lock_irqsave(&q->lock, flags);
		r = virtqueue_add_sgs(q->vq, sgs, out, in, cmd, GFP_ATOMIC);
		if (!r)
			notify = virtqueue_kick_prepare(q->vq);
		spin_unlock_irqrestore(&q->lock, flags);
		if (notify)
			virtqueue_notify(q->vq);
	}
	up_read(&kv->state);
	return r;
}

/* 同上，队列满时睡到放得下为止。成功之后 cmd 属于设备。
 * 提交要拿信号量，不能放在 wait_event 的条件里：那时线程已经标成睡眠，再睡一次会把标记弄丢。
 * wait_woken 把唤醒记在 wait 里，两次尝试之间来的唤醒不会漏 */
static int kv_submit(struct kv_dev *kv, struct kv_queue *q, struct kv_cmd *cmd, unsigned int mode)
{
	DEFINE_WAIT_FUNC(wait, woken_wake_function);
	int r;

	add_wait_queue(&q->room, &wait);
	while ((r = kv_try_submit(kv, q, cmd)) == -ENOSPC) {
		if (signal_pending_state(mode, current)) {
			r = -ERESTARTSYS;
			break;
		}
		wait_woken(&wait, mode, MAX_SCHEDULE_TIMEOUT);
	}
	remove_wait_queue(&q->room, &wait);
	return r;
}

/* 设备归还了 cmd，或者不会再归还了。之后 cmd 随时可能被它的所有者释放 */
static void kv_complete(struct kv_cmd *cmd, u32 written, int err)
{
	cmd->written = written;
	cmd->err = err;
	complete(&cmd->done);
}

static void kv_vq_callback(struct virtqueue *vq)
{
	struct kv_dev *kv = vq->vdev->priv;
	struct kv_queue *q = &kv->q[vq->index];
	unsigned long flags;
	struct kv_cmd *cmd;
	unsigned int len;

	spin_lock_irqsave(&q->lock, flags);
	do {
		virtqueue_disable_cb(vq);
		while ((cmd = virtqueue_get_buf(vq, &len)))
			kv_complete(cmd, len, 0);
	} while (!virtqueue_enable_cb(vq));
	spin_unlock_irqrestore(&q->lock, flags);
	wake_up(&q->room);
}

/* 设备的回答是否完整。设备写的内容只从这里取，长度核对过之后才会用来拷贝数据 */
static int kv_answer(const struct kv_cmd *cmd, u32 *status, u32 *value_len, u64 *version)
{
	if (cmd->err)
		return cmd->err;
	if (cmd->written < sizeof(cmd->resp))
		return -EIO;
	*status    = le32_to_cpu(cmd->resp.status);
	*value_len = le32_to_cpu(cmd->resp.value_len);
	*version   = le64_to_cpu(cmd->resp.version);
	if (*status == VIRTIO_KV_S_OK &&
	    (*value_len > cmd->in_len || *value_len > cmd->written - sizeof(cmd->resp)))
		return -EIO;
	return 0;
}

/* ------------------------------------------------------------------ */
/* 等待和取消                                                          */
/* ------------------------------------------------------------------ */

/* 返回 0 表示 wait 已经回到驱动手里，内容见 kv_answer */
static int kv_wait(struct kv_dev *kv, struct kv_cmd *wait, struct kv_cmd *cancel)
{
	int r;

	wait->req.tag = cpu_to_le64(atomic64_inc_return(&kv->tags));
	cancel->req.tag = wait->req.tag;
	r = kv_submit(kv, &kv->q[VIRTIO_KV_VQ_WAITS], wait, TASK_INTERRUPTIBLE);
	if (r)
		return r;
	if (!wait_for_completion_interruptible(&wait->done))
		return 0;
	/* 取消发不出去说明设备已经停了，那时 kv_stop 会归还 wait。取消的结果不用看：无论是设备
	 * 结束了它还是它恰好自己完成，都要等到它回来 */
	if (!kv_submit(kv, &kv->q[VIRTIO_KV_VQ_REQUESTS], cancel, TASK_UNINTERRUPTIBLE))
		wait_for_completion(&cancel->done);
	wait_for_completion(&wait->done);
	return 0;
}

static int kv_execute(struct kv_dev *kv, struct kv_cmd *cmd)
{
	int r = kv_submit(kv, &kv->q[VIRTIO_KV_VQ_REQUESTS], cmd, TASK_UNINTERRUPTIBLE);

	if (!r)
		wait_for_completion(&cmd->done);
	return r;
}

/* ------------------------------------------------------------------ */
/* 字符设备                                                            */
/* ------------------------------------------------------------------ */

static int kv_check(const struct kv_dev *kv, const struct kv_xfer *x)
{
	if (x->type < VIRTIO_KV_T_GET || x->type > VIRTIO_KV_T_WAIT ||
	    x->type == VIRTIO_KV_T_CANCEL)
		return -EINVAL;
	if (x->type == VIRTIO_KV_T_WAIT && !(kv->features & BIT_ULL(VIRTIO_KV_F_WAIT)))
		return -EOPNOTSUPP;
	if ((x->flags & VIRTIO_KV_REQ_F_IF_VERSION) && !(kv->features & BIT_ULL(VIRTIO_KV_F_CAS)))
		return -EOPNOTSUPP;
	if (x->key_len > kv->max_key_len ||
	    (x->type == VIRTIO_KV_T_SET && x->value_len > kv->max_value_len))
		return -EMSGSIZE;
	return 0;
}

static int kv_xfer(struct kv_dev *kv, struct kv_xfer *x)
{
	bool set = x->type == VIRTIO_KV_T_SET, wait = x->type == VIRTIO_KV_T_WAIT;
	/* 数据是一个值，NEXT 时是一个键 */
	u32 room = set || x->type == VIRTIO_KV_T_DEL ? 0 :
		   min(x->value_len, max(kv->max_value_len, kv->max_key_len));
	struct kv_cmd *cmd, *cancel = NULL;
	int r = -ENOMEM;

	cmd = kv_cmd_alloc(x->type, x->flags, x->key_len, set ? x->value_len : 0, room);
	if (wait)
		cancel = kv_cmd_alloc(VIRTIO_KV_T_CANCEL, 0, 0, 0, 0);
	if (!cmd || (wait && !cancel))
		goto out;
	cmd->req.version = cpu_to_le64(x->version);
	r = -EFAULT;
	if (copy_from_user(cmd->out, u64_to_user_ptr(x->key), x->key_len) ||
	    (set && copy_from_user(cmd->out + x->key_len, u64_to_user_ptr(x->value), x->value_len)))
		goto out;

	r = wait ? kv_wait(kv, cmd, cancel) : kv_execute(kv, cmd);
	if (!r)
		r = kv_answer(cmd, &x->status, &x->value_len, &x->version);
	if (r)
		goto out;
	/* 只有自己会取消它，所以是信号打断的。参数没有动过，内核可以原样重新执行这个 ioctl */
	if (x->status == VIRTIO_KV_S_CANCELED)
		r = -ERESTARTSYS;
	else if (x->status == VIRTIO_KV_S_OK &&
		 copy_to_user(u64_to_user_ptr(x->value), cmd->in, x->value_len))
		r = -EFAULT;
out:
	kv_cmd_free(cmd);
	kv_cmd_free(cancel);
	return r;
}

static long kv_ioctl(struct file *f, unsigned int nr, unsigned long arg)
{
	struct kv_dev *kv = container_of(f->private_data, struct kv_dev, misc);
	void __user *uarg = (void __user *)arg;
	struct kv_xfer x;
	int r;

	if (nr == KV_IOC_INFO) {
		const struct kv_info info = {
			.max_key_len = kv->max_key_len, .max_value_len = kv->max_value_len,
			.capacity = READ_ONCE(kv->capacity), .features = kv->features,
		};

		return copy_to_user(uarg, &info, sizeof(info)) ? -EFAULT : 0;
	}
	if (nr != KV_IOC_XFER)
		return -ENOTTY;
	if (copy_from_user(&x, uarg, sizeof(x)))
		return -EFAULT;
	r = kv_check(kv, &x);
	if (!r)
		r = kv_xfer(kv, &x);
	if (!r && copy_to_user(uarg, &x, sizeof(x)))
		r = -EFAULT;
	return r;
}

static void kv_release_dev(struct kref *ref)
{
	kfree(container_of(ref, struct kv_dev, ref));
}

/* misc 设备的 open 和 misc_deregister 用同一把锁，所以这时 kv 一定还在 */
static int kv_open(struct inode *inode, struct file *f)
{
	kref_get(&container_of(f->private_data, struct kv_dev, misc)->ref);
	return 0;
}

static int kv_release(struct inode *inode, struct file *f)
{
	kref_put(&container_of(f->private_data, struct kv_dev, misc)->ref, kv_release_dev);
	return 0;
}

static const struct file_operations kv_fops = {
	.owner          = THIS_MODULE,
	.open           = kv_open,
	.release        = kv_release,
	.unlocked_ioctl = kv_ioctl,
	.compat_ioctl   = compat_ptr_ioctl,
};

/* ------------------------------------------------------------------ */
/* 设备的启动和停止                                                    */
/* ------------------------------------------------------------------ */

/* 配置变更通知在中断里到达，而读配置空间可能睡眠 */
static void kv_config_work(struct work_struct *work)
{
	struct kv_dev *kv = container_of(work, struct kv_dev, config_work);
	u64 capacity;

	/* 64 位的字段分两次读，virtio_cread_le 用 config generation 保证两半是同一个值 */
	virtio_cread_le(kv->vdev, struct virtio_kv_config, capacity, &capacity);
	if (capacity != kv->capacity)
		dev_info(&kv->vdev->dev, "capacity changed to %llu bytes\n", capacity);
	WRITE_ONCE(kv->capacity, capacity);
}

static void kv_config_changed(struct virtio_device *vdev)
{
	struct kv_dev *kv = vdev->priv;

	schedule_work(&kv->config_work);
}

static int kv_start(struct kv_dev *kv)
{
	struct virtqueue_info info[KV_MAX_VQS] = {
		[VIRTIO_KV_VQ_REQUESTS] = { "requests", kv_vq_callback },
		[VIRTIO_KV_VQ_WAITS]    = { "waits", kv_vq_callback },
	};
	struct virtio_device *vdev = kv->vdev;
	struct virtqueue *vqs[KV_MAX_VQS];
	unsigned int i, n;
	int r;

	n = virtio_has_feature(vdev, VIRTIO_KV_F_WAIT) ? 2 : 1;
	r = virtio_find_vqs(vdev, n, vqs, info, NULL);
	if (r)
		return r;
	for (i = 0; i < n; i++)
		kv->q[i].vq = vqs[i];
	kv->nr_vqs = n;
	virtio_device_ready(vdev);
	/* 在 DRIVER_OK 之后读：设备从这时起才发变更通知，先读的话中间的那次变化就漏掉了 */
	virtio_cread_le(vdev, struct virtio_kv_config, max_key_len, &kv->max_key_len);
	virtio_cread_le(vdev, struct virtio_kv_config, max_value_len, &kv->max_value_len);
	virtio_cread_le(vdev, struct virtio_kv_config, capacity, &kv->capacity);
	kv->max_key_len = min(kv->max_key_len, KV_MAX_LEN);
	kv->max_value_len = min(kv->max_value_len, KV_MAX_LEN);

	down_write(&kv->state);
	kv->running = true;
	up_write(&kv->state);
	return 0;
}

/* 返回时设备不再碰内存，队列已经拆掉，每个还没有回答的请求都以 -ENODEV 结束，之后的提交也是。
 * 没有启动成功或者已经停下时什么都不做 */
static void kv_stop(struct kv_dev *kv)
{
	unsigned int i;

	/* 拿到写锁时没有人在用队列，之后也不会再有 */
	down_write(&kv->state);
	kv->running = false;
	up_write(&kv->state);
	if (!kv->nr_vqs)
		return;
	/* 核心已经不再转来配置变更 */
	cancel_work_sync(&kv->config_work);
	/* 复位之后请求的内存才归驱动。回调可能还在别的 CPU 上，它和下面用同一把锁 */
	virtio_reset_device(kv->vdev);
	for (i = 0; i < kv->nr_vqs; i++) {
		struct kv_queue *q = &kv->q[i];
		struct kv_cmd *cmd;

		spin_lock_irq(&q->lock);
		while ((cmd = virtqueue_detach_unused_buf(q->vq)))
			kv_complete(cmd, 0, -ENODEV);
		spin_unlock_irq(&q->lock);
		wake_up_all(&q->room);
	}
	/* 释放中断时等还在执行的回调结束 */
	kv->vdev->config->del_vqs(kv->vdev);
	kv->nr_vqs = 0;
}

static int kv_register(struct kv_dev *kv)
{
	int r;

	kv->id = ida_alloc(&kv_ida, GFP_KERNEL);
	if (kv->id < 0)
		return kv->id;
	snprintf(kv->name, sizeof(kv->name), "kv%d", kv->id);
	kv->misc.minor  = MISC_DYNAMIC_MINOR;
	kv->misc.name   = kv->name;
	kv->misc.fops   = &kv_fops;
	kv->misc.parent = &kv->vdev->dev;
	r = misc_register(&kv->misc);
	if (r)
		ida_free(&kv_ida, kv->id);
	return r;
}

static int kv_probe(struct virtio_device *vdev)
{
	struct kv_dev *kv = kzalloc(sizeof(*kv), GFP_KERNEL);
	unsigned int i;
	int r;

	if (!kv)
		return -ENOMEM;
	kref_init(&kv->ref);
	init_rwsem(&kv->state);
	INIT_WORK(&kv->config_work, kv_config_work);
	for (i = 0; i < KV_MAX_VQS; i++) {
		spin_lock_init(&kv->q[i].lock);
		init_waitqueue_head(&kv->q[i].room);
	}
	kv->vdev = vdev;
	vdev->priv = kv;
	kv->features = (virtio_has_feature(vdev, VIRTIO_KV_F_WAIT) ? BIT_ULL(VIRTIO_KV_F_WAIT) : 0) |
		       (virtio_has_feature(vdev, VIRTIO_KV_F_CAS) ? BIT_ULL(VIRTIO_KV_F_CAS) : 0);

	r = kv_start(kv);
	if (!r)
		r = kv_register(kv);
	if (r) {
		kv_stop(kv);
		kref_put(&kv->ref, kv_release_dev);
		return r;
	}
	dev_info(&vdev->dev, "/dev/%s, capacity %llu bytes, features %#llx\n", kv->name,
		 kv->capacity, kv->features);
	return 0;
}

static void kv_remove(struct virtio_device *vdev)
{
	struct kv_dev *kv = vdev->priv;

	/* 之后没有新的 open，已经打开的文件还可以用，得到 -ENODEV */
	misc_deregister(&kv->misc);
	ida_free(&kv_ida, kv->id);
	kv_stop(kv);
	kref_put(&kv->ref, kv_release_dev);
}

/* 用户态线程在驱动的 freeze 之前就已冻结。冻结靠一个假信号，所以睡在 WAIT 里的线程取消了自己
 * 的等待，恢复之后内核重新执行它们的 ioctl，驱动不需要保存什么。表在 host 上，也不受影响 */
static int kv_freeze(struct virtio_device *vdev)
{
	kv_stop(vdev->priv);
	return 0;
}

static int kv_restore(struct virtio_device *vdev)
{
	return kv_start(vdev->priv);
}

static const struct virtio_device_id kv_ids[] = {
	{ VIRTIO_ID_KV, VIRTIO_DEV_ANY_ID },
	{ }
};
MODULE_DEVICE_TABLE(virtio, kv_ids);

static const unsigned int kv_features[] = { VIRTIO_KV_F_WAIT, VIRTIO_KV_F_CAS };

static struct virtio_driver kv_driver = {
	.driver.name        = "virtio_kv",
	.id_table           = kv_ids,
	.feature_table      = kv_features,
	.feature_table_size = ARRAY_SIZE(kv_features),
	.probe              = kv_probe,
	.remove             = kv_remove,
	.config_changed     = kv_config_changed,
	.freeze             = pm_sleep_ptr(kv_freeze),
	.restore            = pm_sleep_ptr(kv_restore),
};
module_virtio_driver(kv_driver);

MODULE_DESCRIPTION("mini-vmm virtio-kv shared table");
MODULE_LICENSE("GPL");
