/* 忽略日志，连格式化也跳过。 */
#ifndef TEST_LOG_SILENT_H
#define TEST_LOG_SILENT_H

#include "vmm.h"

void vmm_log(int level, const char *file, int line, const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
}

#endif /* TEST_LOG_SILENT_H */
