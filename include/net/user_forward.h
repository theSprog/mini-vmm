/* include/net/user_forward.h — 从 host 的端口转进 guest（hostfwd）
 *
 * 用户态网络里的 guest 没有外面能到达的地址，要从外面连进来，只能在 host 上替它开一个端口：TCP 的
 * 每个连接、UDP 的每个数据报，都由协议栈转给 guest 的一个端口。
 *
 * 规则写成 PROTO:[HOSTADDR]:HOSTPORT-[GUESTADDR]:GUESTPORT，和 QEMU 一样，例如 tcp::2222-:22。
 * GUESTADDR 不写时是 DHCP 分出的第一个地址。HOSTADDR 不写时是 127.0.0.1，而 QEMU 是所有地址：
 * guest 里的服务常常没有认真设过密码，默认不该让同一个网络里的别人连得上。要开放给外面，写明 0.0.0.0
 * 或者某一个地址。
 */
#ifndef NET_USER_FORWARD_H
#define NET_USER_FORWARD_H

#include <stdint.h>
#include <stdio.h>

struct user_sockets;
struct user_forward;            /* 一条生效的规则，见 user_forward.c */

/* 只有 IPv4：guest 的 IPv6 地址是它自己定的，这里不知道该连哪一个 */
struct user_forward_rule {
    int      protocol;          /* IPPROTO_TCP 或 IPPROTO_UDP */
    uint32_t addr;              /* host 上监听的地址和端口 */
    uint16_t port;
    uint32_t guest;             /* 删除一条规则时，这两项没有意义 */
    uint16_t guest_port;
};

/* 解析一条规则。what 出现在错误里，说明它来自哪里。失败时已打印原因 */
int  user_forward_parse(const char *what, const char *s, struct user_forward_rule *r);
/* 同上，但是只有减号之前的部分 */
int  user_forward_parse_host(const char *what, const char *s, struct user_forward_rule *r);

/* 开始监听。失败时已打印原因 */
int  user_forward_open(struct user_sockets *us, const struct user_forward_rule *r);
/* 停止监听 r 里的 host 端口，已经连上的 TCP 连接继续。没有这条规则时返回 VMM_ERR_INVAL */
int  user_forward_remove(struct user_sockets *us, const struct user_forward_rule *r);
void user_forward_close_all(struct user_sockets *us);
/* 每行一条 */
void user_forward_report(const struct user_sockets *us, FILE *f);

/* 有一个 fd 刚刚关闭：因为 fd 用完而停下的监听可以继续了 */
void user_forward_resume(struct user_sockets *us);

#endif /* NET_USER_FORWARD_H */
