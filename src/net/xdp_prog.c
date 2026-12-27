/* src/net/xdp_prog.c — 装载和挂上 XDP 程序，说明见 include/net/xdp_prog.h */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

#include "vmm.h"
#include "net/bpf_sys.h"
#include "net/xdp_prog.h"

int xdp_prog_load(int *prog_fd, int *map_fd)
{
    union bpf_attr m = {
        .map_type    = BPF_MAP_TYPE_XSKMAP,
        .key_size    = sizeof(uint32_t),
        .value_size  = sizeof(uint32_t),
        .max_entries = XDP_MAX_QUEUES,
        .map_name    = "minivmm_xsk",
    };
    int map = sys_bpf(BPF_MAP_CREATE, &m);
    /* return bpf_redirect_map(&map, ctx->rx_queue_index, XDP_PASS);
     * 最后一个参数是 map 里没有这一项时的结果 */
    const struct bpf_insn insns[] = {
        { .code = BPF_LDX | BPF_MEM | BPF_W, .dst_reg = BPF_REG_2, .src_reg = BPF_REG_1,
          .off = offsetof(struct xdp_md, rx_queue_index) },
        { .code = BPF_LD | BPF_IMM | BPF_DW, .dst_reg = BPF_REG_1, .src_reg = BPF_PSEUDO_MAP_FD,
          .imm = map },
        { 0 },                      /* 上一条的 64 位立即数占两格 */
        { .code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_3, .imm = XDP_PASS },
        { .code = BPF_JMP | BPF_CALL, .imm = BPF_FUNC_redirect_map },
        { .code = BPF_JMP | BPF_EXIT },
    };
    union bpf_attr p = {
        .prog_type = BPF_PROG_TYPE_XDP,
        .insn_cnt  = sizeof(insns) / sizeof(insns[0]),
        .insns     = (uintptr_t)insns,
        .license   = (uintptr_t)"",
        .prog_name = "minivmm_xsk",
    };
    int prog, err;

    if (map < 0)
        return VMM_ERR_SYS;
    prog = sys_bpf(BPF_PROG_LOAD, &p);
    if (prog < 0) {
        err = errno;
        close(map);
        errno = err;
        return VMM_ERR_SYS;
    }
    *prog_fd = prog;
    *map_fd = map;
    return VMM_OK;
}

int xdp_prog_attach(int prog_fd, unsigned ifindex)
{
    /* 不指定模式：驱动支持 XDP 时在驱动里运行，否则内核改用通用模式 */
    union bpf_attr a = {
        .link_create = {
            .prog_fd = (uint32_t)prog_fd, .target_ifindex = ifindex, .attach_type = BPF_XDP,
        },
    };

    return sys_bpf(BPF_LINK_CREATE, &a);
}

int xdp_prog_set_socket(int map_fd, unsigned queue, int xsk_fd)
{
    const uint32_t key = queue, value = (uint32_t)xsk_fd;
    union bpf_attr a = {
        .map_fd = (uint32_t)map_fd, .key = (uintptr_t)&key, .value = (uintptr_t)&value,
    };

    return sys_bpf(BPF_MAP_UPDATE_ELEM, &a);
}
