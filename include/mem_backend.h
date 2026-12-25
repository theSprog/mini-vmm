/* include/mem_backend.h — guest RAM 由哪种 host 内存承载（--mem-backend）
 *
 *   anon                  私有匿名映射，默认。按需分配，能用透明大页
 *   memfd                 memfd_create 得到的 shmem 文件，MAP_SHARED 映射。
 *                         fd 可以交给别的进程（vhost-user 后端、调试工具），
 *                         对方 mmap 同一个文件就看到同一份 guest RAM
 *   memfd,hugetlb=on      同上，文件建在 hugetlbfs 上，用系统默认大小的大页
 *
 * 公共属性：
 *   prealloc=on   启动时把全部 RAM 分配好。host 内存不够时在启动阶段报错，
 *                 而不是运行中 guest 碰到一页时 VMM 被 SIGBUS 或 OOM 杀掉
 *   lock=on       mlock 整块 RAM，guest 内存不会被换出（实时性、不想让
 *                 guest 数据落到 swap 上）。受 RLIMIT_MEMLOCK 限制
 *
 * 语法和报错规则沿用 opts.h；属性写错、组合无意义都在解析时报错。
 */
#ifndef VMM_MEM_BACKEND_H
#define VMM_MEM_BACKEND_H

#include <stdint.h>
#include <stdbool.h>

enum mem_backend_type {
    MEM_BACKEND_ANON = 0,      /* 零值即默认，不写 --mem-backend 时就是它 */
    MEM_BACKEND_MEMFD,
};

struct mem_backend {
    enum mem_backend_type type;
    bool hugetlb;              /* 只对 memfd 有效 */
    bool prealloc;
    bool lock;
};

/* 解析 --mem-backend 的参数值。失败时打印原因，返回 VMM_ERR_INVAL */
int mem_backend_parse(const char *arg, struct mem_backend *b);

/* 按 b 分配 size 字节（4KiB 对齐）guest RAM 并做好 prealloc、lock。
 * 成功时 *hva 是映射起点，*fd 是承载文件（anon 为 -1），所有权交给调用方；
 * 失败时打印原因、不留下任何映射或 fd。 */
int mem_backend_alloc(const struct mem_backend *b, uint64_t size,
                      void **hva, int *fd);

/* 给以后一段段使用的内存占好地址，其余同上，但是不分配任何页，hugetlb 也不从大页池里预留。
 * 每一段使用之前 mem_backend_commit，它按 b 分配页或锁住；hugetlb 的页在这里就分配，因为
 * 池子空了时 guest 碰到一页就是 VMM 的 SIGBUS。失败时可能已经分配了一部分。
 * mem_backend_uncommit 撤销锁定，页由调用方释放 */
int  mem_backend_reserve(const struct mem_backend *b, uint64_t size, void **hva, int *fd);
int  mem_backend_commit(const struct mem_backend *b, void *hva, uint64_t len);
void mem_backend_uncommit(const struct mem_backend *b, void *hva, uint64_t len);

#endif /* VMM_MEM_BACKEND_H */
