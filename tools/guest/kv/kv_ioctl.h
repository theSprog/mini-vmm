/* tools/guest/kv/kv_ioctl.h — virtio-kv 驱动的字符设备接口，驱动和用户态程序共用
 *
 * /dev/kvN 上每个 ioctl 是一个完整的请求。ioctl 返回 0 说明设备作了回答，回答在 status 里，取
 * 值是 kv_abi.h 的 VIRTIO_KV_S_*；返回错误说明请求没有得到回答：
 *   ENODEV       设备已经拿走，或者正在复位
 *   EMSGSIZE     键或值超过设备的上限
 *   EOPNOTSUPP   设备没有提供这个请求需要的 feature
 *   EINTR        等待被信号打断。信号的处理函数带 SA_RESTART 时内核自动重新等待，看不到它
 */
#ifndef KV_IOCTL_H
#define KV_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#include "kv_abi.h"

struct kv_xfer {
	__u16 type;		/* VIRTIO_KV_T_*，不包括 CANCEL，它由驱动自己发 */
	__u16 flags;		/* VIRTIO_KV_REQ_F_* */
	__u32 status;		/* 输出 */
	__u64 version;		/* 输入：IF_VERSION 期望的，或 WAIT 已知的。输出：回答里的 */
	__u64 key;		/* 用户指针 */
	__u64 value;		/* 用户指针。SET 从这里取值，GET、WAIT、NEXT 把数据写到这里 */
	__u32 key_len;
	__u32 value_len;	/* 输入：值的长度，或 buffer 的大小。输出：数据的长度，
				 * status 是 TOOSMALL 时是需要的大小 */
};

struct kv_info {
	__u32 max_key_len;
	__u32 max_value_len;
	__u64 capacity;
	__u64 features;		/* 协商结果里属于这个设备类型的位 */
};

#define KV_IOC_XFER	_IOWR('K', 1, struct kv_xfer)
#define KV_IOC_INFO	_IOR('K', 2, struct kv_info)

#endif /* KV_IOCTL_H */
