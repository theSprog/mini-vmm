/* src/net/rss_steer.c — 装载和更新 TAP 的 RSS 程序，说明见 include/net/rss_steer.h */
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <linux/bpf.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#include "vmm.h"
#include "net/rss_steer.h"

static const uint64_t insns[] = {
#include "net/rss_steer_insns.h"
};

_Static_assert(sizeof(struct bpf_insn) == sizeof(insns[0]), "one instruction per element");

static int sys_bpf(enum bpf_cmd cmd, union bpf_attr *attr)
{
    return (int)syscall(SYS_bpf, cmd, attr, sizeof(*attr));
}

static int create_map(void)
{
    union bpf_attr a = {
        .map_type    = BPF_MAP_TYPE_ARRAY,
        .key_size    = sizeof(uint32_t),
        .value_size  = sizeof(struct rss_shared),
        .max_entries = 1,
        .map_flags   = BPF_F_MMAPABLE,
        .map_name    = "minivmm_rss",
    };

    return sys_bpf(BPF_MAP_CREATE, &a);
}

/* 把“装入 map 地址”的占位指令换成对 map_fd 的引用。它占两条指令的位置，64 位立即数分在
 * 两条的 imm 里 */
static void patch_map(struct bpf_insn *p, size_t n, int map_fd)
{
    size_t i;

    for (i = 0; i + 1 < n; i++)
        if (p[i].code == (BPF_LD | BPF_IMM | BPF_DW) &&
            (uint32_t)p[i].imm == (uint32_t)RSS_MAP_PLACEHOLDER &&
            (uint32_t)p[i + 1].imm == (uint32_t)(RSS_MAP_PLACEHOLDER >> 32)) {
            p[i].src_reg = BPF_PSEUDO_MAP_VALUE;
            p[i].imm = map_fd;
            p[i + 1].imm = 0;
        }
}

int rss_steer_load(int *prog_fd, int *map_fd, char *log, uint32_t log_len)
{
    struct bpf_insn prog[sizeof(insns) / sizeof(insns[0])];
    union bpf_attr a = {
        .prog_type = BPF_PROG_TYPE_SOCKET_FILTER,
        .insn_cnt  = sizeof(insns) / sizeof(insns[0]),
        .insns     = (uintptr_t)prog,
        .license   = (uintptr_t)"",
        .prog_name = "minivmm_rss",
    };
    int e;

    if (log)
        log[0] = '\0';
    *map_fd = create_map();
    if (*map_fd < 0)
        return VMM_ERR_SYS;
    memcpy(prog, insns, sizeof(prog));
    patch_map(prog, a.insn_cnt, *map_fd);
    *prog_fd = sys_bpf(BPF_PROG_LOAD, &a);
    if (*prog_fd >= 0)
        return VMM_OK;
    e = errno;
    /* 再装一次只为拿到说明。第一次不要它，因为给了缓冲之后，缓冲太小也算装载失败 */
    if (log && e != EPERM) {
        a.log_level = 1;
        a.log_buf = (uintptr_t)log;
        a.log_size = log_len;
        sys_bpf(BPF_PROG_LOAD, &a);
    }
    close(*map_fd);
    errno = e;
    return VMM_ERR_SYS;
}

int rss_steer_open(struct rss_steer *s, const char *who, int prog_fd, int map_fd)
{
    void *p = mmap(NULL, sizeof(*s->shared), PROT_READ | PROT_WRITE, MAP_SHARED, map_fd, 0);
    int e = errno;

    /* 映射自己拿着 map 的引用 */
    close(map_fd);
    if (p == MAP_FAILED) {
        vmm_err("%s: cannot map the RSS rules: %s", who, strerror(e));
        close(prog_fd);
        return VMM_ERR_SYS;
    }
    s->prog_fd = prog_fd;
    s->shared = p;
    return VMM_OK;
}

/* 程序在一次运行里只读一次 active，所以写没在用的那份、写完再切，它看不到半份规则。连着更新
 * 两次时，比两次更新运行得更久的那一次程序可能读到正在写的规则，那一帧会进错队列；不去等它，
 * 因为内核没有给出一个 socket 过滤程序何时不再运行的信号，而进错队列的帧仍会送到 guest */
void rss_steer_update(struct rss_steer *s, const struct rss_config *c)
{
    uint32_t next = !(s->shared->active & 1);

    s->shared->cfg[next] = *c;
    __atomic_store_n(&s->shared->active, next, __ATOMIC_RELEASE);
}

void rss_steer_close(struct rss_steer *s)
{
    if (!s->shared)
        return;
    munmap(s->shared, sizeof(*s->shared));
    close(s->prog_fd);
    s->shared = NULL;
}
