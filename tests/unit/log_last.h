/* 无论级别都保留最后一条日志，便于用例断言诊断内容。 */
#ifndef TEST_LOG_LAST_H
#define TEST_LOG_LAST_H

#include <stdarg.h>
#include <stdio.h>

#include "vmm.h"

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    (void)level; (void)file; (void)line;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

#endif /* TEST_LOG_LAST_H */
