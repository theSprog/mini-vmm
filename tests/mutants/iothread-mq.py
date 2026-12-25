# tests/mutants/iothread-mq.py — 里程碑 iothread-mq 的源码变异体，由 tests/mutate.py
# 读取。判据见 tests/TEST_DESIGN.md 的 E63。

LOCK = "src/lock.c"


def m(name, breaks, file, old, new, tests):
    return dict(name=name, breaks=breaks, file=file, old=old, new=new, tests=[tests])


MUTANTS = [
    # ---- 锁 ----
    m("order-not-checked", "an outer lock must not be taken while holding an inner one", LOCK,
      "    if (top && l->rank <= top->rank) {", "    if (0) {", "lock_test"),
    m("same-rank-allowed", "two locks of one rank must not nest", LOCK,
      "l->rank <= top->rank", "l->rank < top->rank", "lock_test"),
    m("forget-pops-the-top", "releasing an outer lock first keeps the inner one", LOCK,
      "    for (; i < t_nr_held; i++)\n        t_held[i - 1] = t_held[i];\n", "", "lock_test"),
    m("release-unchecked", "only the holder releases a lock", LOCK,
      "    if (i == 0) {", "    if (0) {", "lock_test"),
    m("yield-noop", "a waiting thread uses the lock before lock_yield returns", LOCK,
      "    if (atomic_load(&l->waiting) == 0)\n", "    if (1)\n", "lock_test"),
    m("yield-without-waiter", "lock_yield does not sleep when nobody waits", LOCK,
      "    if (atomic_load(&l->waiting) == 0)\n        return;\n", "", "lock_test"),
    m("release-wakes-nobody", "a release wakes the threads that yielded", LOCK,
      "        pthread_cond_broadcast(&l->served_cond);\n", "        ;\n", "lock_test"),
]
