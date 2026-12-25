# tests/mutants/mem-backend.py — 里程碑 mem-backend 的源码变异体，由
# tests/mutate.py 读取
#
# 属性解析、共享、封口、大页预留、预分配由 mem_backend_test 挡住，承载文件
# 的偏移和关闭由 mem_test 挡住。判据是 include/mem_backend.h 的契约，以及
# memfd_create(2)、fcntl(2) 的 File Sealing、mmap(2) 的 MAP_NORESERVE、
# madvise(2) 的 MADV_POPULATE_WRITE。
#
# lock=on 只能在不带 ASan 的 VMM 上观察（ASan 把 mlock 换成空操作），这个
# 是 e2e mutant（suite=），只在点名运行或带 --e2e 时跑：
#   tests/mutate.py mem-backend

BACKEND = "src/mem_backend.c"
MEM = "src/mem.c"

MUTANTS = [
    dict(
        name="memfd-private",
        breaks="memfd backend is shared: another mapping of the file sees guest writes",
        file=BACKEND,
        old="PROT_READ | PROT_WRITE, MAP_SHARED | flags, fd, 0);",
        new="PROT_READ | PROT_WRITE, MAP_PRIVATE | flags, fd, 0);",
        tests=["mem_backend_test"],
    ),
    dict(
        name="memfd-unsealed",
        breaks="a peer must not be able to shrink the file under the guest (SIGBUS in the VMM)",
        file=BACKEND,
        old="F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0",
        new="F_SEAL_GROW) < 0",
        tests=["mem_backend_test"],
    ),
    dict(
        name="memfd-inherited",
        breaks="the guest RAM file is close-on-exec: helpers the VMM runs do not inherit it",
        file=BACKEND,
        old="unsigned int flags = MFD_CLOEXEC | MFD_ALLOW_SEALING;",
        new="unsigned int flags = MFD_ALLOW_SEALING;",
        tests=["mem_backend_test"],
    ),
    dict(
        name="hugetlb-noreserve",
        breaks="mmap(2) MAP_NORESERVE: huge pages must be reserved at startup, not at first touch",
        file=BACKEND,
        old="    int r = open_and_map(b, size, 0, hva, fd);",
        new="    int r = open_and_map(b, size, MAP_NORESERVE, hva, fd);",
        tests=["mem_backend_test"],
    ),
    dict(
        name="hugetlb-size-unchecked",
        breaks="--mem not a multiple of the huge page size is reported as such, not as a bare EINVAL",
        file=BACKEND,
        old="        if (size % (uint64_t)st.st_blksize) {",
        new="        if (0) {",
        tests=["mem_backend_test"],
    ),
    dict(
        name="hugetlb-lock-accepted",
        breaks="mem_backend.h: combinations without effect are rejected at parse time",
        file=BACKEND,
        old="    if (b->hugetlb && b->lock) {",
        new="    if (0) {",
        tests=["mem_backend_test"],
    ),
    dict(
        name="map-failure-leaks-fd",
        breaks="mem_backend_alloc leaves no fd behind when it fails",
        file=BACKEND,
        old="        if (f >= 0)\n            close(f);\n        return VMM_ERR_NOMEM;",
        new="        return VMM_ERR_NOMEM;",
        tests=["mem_backend_test"],
    ),
    dict(
        name="prealloc-ignored",
        breaks="prealloc=on: every page is allocated before the guest runs",
        file=BACKEND,
        old="    if (prealloc && madvise(p, size, MADV_POPULATE_WRITE) < 0) {",
        new="    if (0) {",
        tests=["mem_backend_test"],
    ),
    dict(
        name="destroy-keeps-file",
        breaks="mem_destroy releases the backing file with the slots",
        file=MEM,
        old="    if (m->ram_fd >= 0)\n        close(m->ram_fd);\n",
        new="",
        tests=["mem_test"],
    ),
    dict(
        name="lock-ignored",
        breaks="lock=on: all guest RAM is mlocked, so a RLIMIT_MEMLOCK one page short fails startup",
        file=BACKEND,
        old="    if (b->lock && mlock(p, size) < 0) {",
        new="    if (0) {",
        suite="mem-backend",
        case="软限制差一页时启动失败，报出限制值",
    ),
]
