/* 同步 monitor：每张命令表只记最后一次登记，正文和错误分开保留。 */
#ifndef TEST_SYNC_MONITOR_H
#define TEST_SYNC_MONITOR_H

#include <stdarg.h>
#include <stdio.h>

#include "vmm.h"
#include "monitor.h"

struct mon_req { FILE *f; char *text; size_t len; char err[256]; };

static struct mon_cmd g_cmd, g_info;

FILE *mon_out(struct mon_req *r) { return r->f; }

int mon_err(struct mon_req *r, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(r->err, sizeof(r->err), fmt, ap);
    va_end(ap);
    return MON_ERR;
}

int monitor_register(struct monitor *m, enum mon_table t, const struct mon_cmd *c)
{
    (void)m;
    *(t == MON_TOP ? &g_cmd : &g_info) = *c;
    return VMM_OK;
}

#endif /* TEST_SYNC_MONITOR_H */
