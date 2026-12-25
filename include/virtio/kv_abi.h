/* include/virtio/kv_abi.h — virtio-kv 设备的规范
 *
 * 这份文件就是设备的规范：设备（src/virtio/kv.c）和 guest 的驱动只依据这里的定义。它只用
 * linux/types.h 的类型，内核模块和用户态程序都能包含。写法仿照 OASIS VirtIO 规范第 5 章的
 * 各个设备：编号、队列、feature、配置空间、操作，“必须”是对某一方的要求。所有字段都是小端。
 *
 * ---- 设备做什么 ----
 *
 * 一张由 host 保管的表，键和值都是任意字节串，host 和 guest 都能读写，任何一方改动之后另一
 * 方可以立刻得知。真实的虚拟化平台用这样的表传配置和状态，例如 Xen 的 xenstore、云平台的
 * guest attributes。
 *
 * 表里每个键带一个版本号。整张表共用一个计数器，每次写入加一，写入的键得到这个新值，所以版
 * 本号从 1 开始、不会重复：键删掉再建起来，版本号也和从前不同。0 表示键不存在。
 *
 * ---- Device ID ----
 *
 * 63。VirtIO 规范建议实验性的设备从 65535 往下取，但 PCI transport 把 device ID 编进 PCI
 * Device ID 的 0x1040 到 0x107F，只放得下 64 个，63 是在每种 transport 上都能用的最大值。
 *
 * ---- 队列 ----
 *
 *   0   requests   VIRTIO_KV_T_GET、SET、DEL、NEXT、CANCEL，设备收到就处理
 *   1   waits      VIRTIO_KV_T_WAIT，只在协商了 VIRTIO_KV_F_WAIT 时存在
 *
 * WAIT 单独一个队列，因为设备要拿着它直到键变化，可以是任意久。放在 requests 里，等待的请
 * 求多到占满队列时，能让它们结束的 SET 就放不进去了。
 *
 * ---- Feature ----
 *
 *   VIRTIO_KV_F_WAIT  (0)   有 waits 队列
 *   VIRTIO_KV_F_CAS   (1)   SET 和 DEL 接受 VIRTIO_KV_REQ_F_IF_VERSION
 *
 * 两位互相独立，驱动可以只接受其中一位。
 *
 * ---- 配置空间 ----
 *
 * struct virtio_kv_config，驱动只读。capacity 随时可能变，变化时设备发配置变更通知；它有 64
 * 位，驱动必须用 config generation 确认高低两半属于同一个值。另外两个字段在设备的一生里不变。
 *
 * ---- 请求 ----
 *
 * 一个请求依次是：
 *
 *   设备可读   struct virtio_kv_req，key_len 字节的键，其余全部是值
 *   设备可写   struct virtio_kv_resp，其余全部用来放返回的数据
 *
 * 值的长度由描述符给出，没有单独的字段，也就不会有两个长度对不上的情况。除了规定长度的部
 * 分，怎样切成描述符由驱动决定。设备可读的部分不足以放下请求头和键、可写的部分放不下响应
 * 头时，设备可以认为驱动已经出错并置 DEVICE_NEEDS_RESET。其他错误都用 status 报告。
 *
 * 设备按放进 requests 队列的次序执行请求，但归还的次序不作保证，驱动不能拿归还的次序推断什么。
 *
 * 用不到的字段驱动必须填 0。键的长度必须是 1 到 max_key_len，只有 NEXT 的键可以是空的；值的
 * 长度不超过 max_value_len。
 *
 *   type     键            值      version               成功时返回
 *   GET      要读的键      无      0                     值，version
 *   SET      要写的键      新的值  0，或期望的版本号     新的 version
 *   DEL      要删的键      无      0，或期望的版本号     version 为 0
 *   NEXT     上一个键      无      0                     按字节序比它大的第一个键，以及它的 version
 *   CANCEL   无            无      0                     见“等待”
 *   WAIT     要等的键      无      已经知道的版本号      值，version
 *
 * SET 和 DEL 的 flags 里有 VIRTIO_KV_REQ_F_IF_VERSION 时，只有键此刻的版本号等于请求里的
 * version 才执行，0 表示键必须不存在；不相等时返回 MISMATCH，version 是此刻的版本号，表不
 * 变。它使“读出来，改一改，写回去”不会盖掉别人在中间写的内容。
 *
 * NEXT 从空键开始，每次把上次返回的键送回来，直到返回 NOENT，就遍历了整张表。它只比较大
 * 小，不要求上一个键还在，所以遍历途中表可以改动：从头到尾都在的键恰好出现一次。
 *
 * ---- 响应 ----
 *
 * 除了下面单独说明的，status 不是 OK 时 version 和 value_len 都是 0，也没有数据。
 *
 *   OK          执行了。value_len 是数据的长度
 *   NOENT       键不存在；NEXT 没有更大的键；CANCEL 没有找到
 *   MISMATCH    版本号不符
 *   NOSPC       写入之后会超过 capacity
 *   TOOSMALL    可写的部分放不下数据。value_len 是需要的长度，version 有效，数据没有写。驱
 *               动换一个更大的 buffer 再试，这期间键可能又变了，所以要能重复
 *   INVAL       长度、flags 不符合上面的规定
 *   UNSUPP      type 不认识，或者不属于这个队列
 *   CANCELED    WAIT 被 CANCEL 结束
 *
 * ---- 容量 ----
 *
 * 每个键占用 VIRTIO_KV_ENTRY_COST 加上键和值的长度。host 可以把 capacity 改到已占用的以下，
 * 已有的键保留；超过 capacity 时，使占用减少或不变的 SET 仍然成功，否则返回 NOSPC。
 *
 * ---- 等待 ----
 *
 * 键的版本号和请求里的 version 不同时，WAIT 立刻完成，结果和此刻的 GET 相同（包括 NOENT 和
 * TOOSMALL）；相同时设备留着它，等到不同的那一刻。先 GET 得到内容和版本号，再拿这个版本号
 * WAIT，两步之间发生的改动因此不会漏掉。两次 WAIT 之间键变了几次，驱动只看到最后一次。
 *
 * 驱动用 CANCEL 要求设备结束 tag 相同的全部 WAIT，它们以 CANCELED 完成。tag 由驱动选，设备
 * 不解释它。至少有一个时 CANCEL 返回 OK，没有时返回 NOENT，后者说明 WAIT 已经完成，或者正在
 * 完成。
 *
 *   设备执行 CANCEL 之前，必须先取出 waits 队列里此刻已有的请求。两个队列之间没有次序，否则
 *   CANCEL 可能先于它要取消的 WAIT 被处理，找不到目标，WAIT 从此没有人取消。
 *
 *   驱动在 WAIT 自己被归还之前必须保留它的 buffer，CANCEL 返回什么都不改变这一点：设备可能
 *   正在往里面写。
 *
 * ---- 复位 ----
 *
 * 设备复位丢掉所有没有归还的请求。表属于 host，不受复位影响，版本号也接着往下数。
 */
#ifndef VIRTIO_KV_ABI_H
#define VIRTIO_KV_ABI_H

#include <linux/types.h>

#define VIRTIO_ID_KV                63

#define VIRTIO_KV_VQ_REQUESTS       0
#define VIRTIO_KV_VQ_WAITS          1

#define VIRTIO_KV_F_WAIT            0
#define VIRTIO_KV_F_CAS             1

#define VIRTIO_KV_ENTRY_COST        64

struct virtio_kv_config {
	__le32 max_key_len;
	__le32 max_value_len;
	__le64 capacity;
};

#define VIRTIO_KV_T_GET             1
#define VIRTIO_KV_T_SET             2
#define VIRTIO_KV_T_DEL             3
#define VIRTIO_KV_T_NEXT            4
#define VIRTIO_KV_T_CANCEL          5
#define VIRTIO_KV_T_WAIT            6

#define VIRTIO_KV_REQ_F_IF_VERSION  1

struct virtio_kv_req {
	__le16 type;
	__le16 flags;
	__le32 key_len;
	__le64 version;
	__le64 tag;		/* CANCEL、WAIT */
};

#define VIRTIO_KV_S_OK              0
#define VIRTIO_KV_S_NOENT           1
#define VIRTIO_KV_S_MISMATCH        2
#define VIRTIO_KV_S_NOSPC           3
#define VIRTIO_KV_S_TOOSMALL        4
#define VIRTIO_KV_S_INVAL           5
#define VIRTIO_KV_S_UNSUPP          6
#define VIRTIO_KV_S_CANCELED        7

struct virtio_kv_resp {
	__le32 status;
	__le32 value_len;
	__le64 version;
};

#endif /* VIRTIO_KV_ABI_H */
