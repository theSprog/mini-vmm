/* 转发也会一起链接。地址检查放行，拒绝新连接，忽略转发通知。 */
#ifndef TEST_IGNORE_FORWARD_H
#define TEST_IGNORE_FORWARD_H

#include "usernet/usernet.h"

bool usernet_is_guest(struct in6_addr addr)
{
    (void)addr;
    return true;
}

struct usernet_conn *usernet_conn_accept(struct usernet *un, struct usernet_stream *s,
                                         struct in6_addr from, uint16_t from_port,
                                         struct in6_addr guest, uint16_t port)
{
    (void)un; (void)s; (void)from; (void)from_port; (void)guest; (void)port;
    return NULL;
}

void usernet_forward_input(struct usernet *un, struct usernet_socket *s, struct in6_addr guest,
                           uint16_t port, const struct usernet_dgram *d)
{
    (void)un; (void)s; (void)guest; (void)port; (void)d;
}

void usernet_forward_error(struct usernet *un, struct usernet_socket *s,
                           const struct usernet_error *e)
{
    (void)un; (void)s; (void)e;
}

void usernet_forward_closed(struct usernet *un, struct usernet_socket *s)
{
    (void)un; (void)s;
}

#endif /* TEST_IGNORE_FORWARD_H */
