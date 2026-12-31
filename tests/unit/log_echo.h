/* 先保存最后一条日志，级别只控制是否额外写入 stderr。 */
#ifndef TEST_LOG_ECHO_H
#define TEST_LOG_ECHO_H

#include <stdarg.h>
#include <stdio.h>

#include "vmm.h"

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
    if (level <= vmm_log_level)
        fprintf(stderr, "       [vmm] %s\n", g_last_log);
}

#endif /* TEST_LOG_ECHO_H */
