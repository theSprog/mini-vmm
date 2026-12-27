/* include/net/bpf_sys.h — bpf(2)，glibc 没有给它封装 */
#ifndef NET_BPF_SYS_H
#define NET_BPF_SYS_H

#include <unistd.h>
#include <linux/bpf.h>
#include <sys/syscall.h>

/* 返回的 fd 总是带 O_CLOEXEC */
static inline int sys_bpf(enum bpf_cmd cmd, union bpf_attr *attr)
{
    return (int)syscall(SYS_bpf, cmd, attr, sizeof(*attr));
}

#endif /* NET_BPF_SYS_H */
