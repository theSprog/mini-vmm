/* tests/unit/fake_mem.h — 内核后端的单元测试里的内存模型：有哪些 slot、此刻能访问哪些范围
 *
 * 代替 mem.c 和 mem_plug.c 里后端用到的那几个函数。g_slots 和 g_nr_slots 说明布局；能访问的
 * 范围平时就是每个 slot 整个，g_nr_ranges 非 0 时改由 g_ranges 说明，扮演插拔到一半的状态。
 * 用例改了 g_ranges 之后自己调用 g_listeners 里登记的监听者。
 */
#ifndef TEST_FAKE_MEM_H
#define TEST_FAKE_MEM_H

#include "memory.h"
#include "mem_plug.h"
#include "harness.h"

static struct vmm_mem_slot  g_slots[9];
static unsigned             g_nr_slots;
static struct mem_range     g_ranges[8];
static unsigned             g_nr_ranges;
static struct mem_listener *g_listeners;
static const char          *g_shared_with;      /* 内存布局交给过谁 */

void mem_share_layout(struct vmm_vm *vm, const char *who) { (void)vm; g_shared_with = who; }

struct vmm_mem_slot *mem_find_slot(struct vmm_vm *vm, uint64_t gpa)
{
    unsigned i;

    (void)vm;
    for (i = 0; i < g_nr_slots; i++)
        if (gpa >= g_slots[i].gpa && gpa - g_slots[i].gpa < g_slots[i].size)
            return &g_slots[i];
    return NULL;
}

const struct vmm_mem_slot *mem_next_slot(struct vmm_vm *vm, uint64_t gpa)
{
    unsigned i;

    (void)vm;
    for (i = 0; i < g_nr_slots; i++)
        if (g_slots[i].gpa >= gpa)
            return &g_slots[i];
    return NULL;
}

/* 告诉所有监听者 [gpa, gpa+len) 变了，返回第一个拒绝的结果 */
static inline int fake_mem_changed(uint64_t gpa, uint64_t len, uint64_t block, bool plugged)
{
    struct mem_listener *l;
    int r;

    for (l = g_listeners; l; l = l->next) {
        r = l->changed(l->opaque, gpa, len, block, plugged);
        if (r != VMM_OK)
            return r;
    }
    return VMM_OK;
}

bool mem_next_range(struct vmm_vm *vm, uint64_t gpa, struct mem_range *r)
{
    uint64_t skip;
    unsigned i;

    (void)vm;
    for (i = 0; i < (g_nr_ranges ? g_nr_ranges : g_nr_slots); i++) {
        const struct vmm_mem_slot *s = &g_slots[i];

        *r = g_nr_ranges ? g_ranges[i]
                         : (struct mem_range){ .gpa = s->gpa, .len = s->size, .hva = s->hva };
        if (gpa >= r->gpa + r->len)
            continue;
        skip = gpa > r->gpa ? gpa - r->gpa : 0;
        r->gpa += skip;
        r->len -= skip;
        r->hva = (uint8_t *)r->hva + skip;
        return true;
    }
    return false;
}

void mem_add_listener(struct vmm_vm *vm, struct mem_listener *l)
{
    const struct mem_listener *o;

    (void)vm;
    for (o = g_listeners; o && o != l; o = o->next)
        ;
    CHECK(!o, "this listener is already registered, the list would become a loop");
    if (o)
        return;
    l->next = g_listeners;
    g_listeners = l;
}

#endif /* TEST_FAKE_MEM_H */
