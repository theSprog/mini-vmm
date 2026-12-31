/* 从 GPA 0 开始连续映射的 guest 内存，大小和对齐由用例的 g_ram 数组决定。 */
#ifndef TEST_FLAT_RAM_H
#define TEST_FLAT_RAM_H

#include <stdlib.h>

#include "memory.h"

enum gpa_status gpa_to_hva(struct vmm_vm *vm, uint64_t gpa, uint64_t len, void **hva)
{
    (void)vm;
    if (len == 0)
        return GPA_ERR_ZERO_LEN;
    if (gpa > sizeof(g_ram) || len > sizeof(g_ram) - gpa)
        return GPA_ERR_PAST_END;
    *hva = g_ram + gpa;
    return GPA_OK;
}

const char *gpa_status_str(enum gpa_status st) { return st == GPA_OK ? "ok" : "rejected"; }

/* 队列通过映射访问或交给设备处理，进程内不应发生拷贝式 DMA */
int mem_read(struct vmm_vm *vm, uint64_t gpa, void *dst, size_t len)
{
    (void)vm; (void)gpa; (void)dst; (void)len;
    abort();
}

int mem_write(struct vmm_vm *vm, uint64_t gpa, const void *src, size_t len)
{
    (void)vm; (void)gpa; (void)src; (void)len;
    abort();
}

#endif /* TEST_FLAT_RAM_H */
