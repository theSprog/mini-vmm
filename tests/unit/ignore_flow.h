/* 只满足链接需要，忽略出站数据报的回复和错误。 */
#ifndef TEST_IGNORE_FLOW_H
#define TEST_IGNORE_FLOW_H

#include "usernet/usernet.h"

void usernet_flow_input(struct usernet *un, struct usernet_flow *f, const struct usernet_dgram *d)
{
    (void)un; (void)f; (void)d;
}

void usernet_flow_error(struct usernet *un, struct usernet_flow *f, const struct usernet_error *e)
{
    (void)un; (void)f; (void)e;
}

#endif /* TEST_IGNORE_FLOW_H */
