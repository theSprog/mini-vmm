/* src/net/xdp_load_main.c — build/xdp-load：替没有特权的 VMM 做 AF_XDP 里要权限的几件事 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <net/if.h>
#include <sys/socket.h>

#include "vmm.h"
#include "net/xdp_prog.h"

static void usage(FILE *f)
{
    fputs("Usage: xdp-load attach IFNAME COMMAND [ARG...]\n"
          "       xdp-load prog COMMAND [ARG...]\n"
          "\n"
          "Do for --netdev af-xdp what needs privileges, then run COMMAND, which needs none.\n"
          "\n"
          "  attach  put an XDP program on IFNAME, open an AF_XDP socket and set XSK_FDS to the\n"
          "          value for the fds= property of --netdev af-xdp. The program gives a queue\n"
          "          to the VMM that uses it and leaves the others to the host. It goes away\n"
          "          with the last process that COMMAND started. Needs CAP_BPF, CAP_NET_ADMIN\n"
          "          and CAP_NET_RAW.\n"
          "  prog    only load the program. An 'xdp-load attach' inside COMMAND uses it and\n"
          "          then needs CAP_NET_RAW only. The kernel loads programs only for the\n"
          "          privileges of the initial user namespace, so this comes before unshare.\n"
          "\n"
          "The interface must receive the frames for the MAC address of the guest (ip link set\n"
          "IFNAME promisc on), and on the queue the VMM uses (ethtool -L IFNAME combined 1).\n"
          "If it is a veth, turn off transmit checksum offload on the other end: the kernel\n"
          "leaves checksums unfinished between the two ends, and the guest would drop the\n"
          "packets.\n"
          "\n"
          "EXAMPLE\n"
          "  # attach as root, run the VMM as an ordinary user\n"
          "  # build/xdp-load attach eth0 \\\n"
          "      sh -c 'exec setpriv --reuid=1000 --regid=1000 --init-groups --inh-caps=-all \\\n"
          "      build/vmm --netdev af-xdp,id=n0,ifname=eth0,fds=$XSK_FDS ...'\n", f);
}

static int fail(const char *what, const char *hint)
{
    const int err = errno;

    fprintf(stderr, "xdp-load: %s: %s%s\n", what, strerror(err), err == EPERM ? hint : "");
    return 1;
}

/* 让 COMMAND 继承 a 和 b，并在环境变量 name 里告诉它号码 */
static int pass_on(const char *name, int a, int b)
{
    char v[32];

    snprintf(v, sizeof(v), "%d:%d", a, b);
    return fcntl(a, F_SETFD, 0) < 0 || fcntl(b, F_SETFD, 0) < 0 ? -1 : setenv(name, v, 1);
}

static int run(char **argv)
{
    execvp(argv[0], argv);
    fprintf(stderr, "xdp-load: %s: %s\n", argv[0], strerror(errno));
    return 127;
}

static int cmd_prog(char **command)
{
    int prog, map;

    if (xdp_prog_load(&prog, &map) != VMM_OK)
        return fail("cannot load the program", " (CAP_BPF and CAP_NET_ADMIN are needed)");
    if (pass_on("XDP_FDS", prog, map) < 0)
        return fail("cannot pass on the program", "");
    return run(command);
}

/* 从外层的 xdp-load prog 接过程序，没有时自己装 */
static int get_prog(int *prog, int *map)
{
    const char *v = getenv("XDP_FDS");
    char end;

    if (!v)
        return xdp_prog_load(prog, map) == VMM_OK ? 0 :
               fail("cannot load the program", " (CAP_BPF and CAP_NET_ADMIN are needed)");
    if (sscanf(v, "%d:%d%c", prog, map, &end) != 2 || fcntl(*prog, F_SETFD, FD_CLOEXEC) < 0) {
        fprintf(stderr, "xdp-load: XDP_FDS=%s does not name two open files\n", v);
        return 1;
    }
    unsetenv("XDP_FDS");
    return 0;
}

static int cmd_attach(const char *ifname, char **command)
{
    const unsigned ifindex = if_nametoindex(ifname);
    int prog, map, sock, link;

    if (!ifindex)
        return fail(ifname, "");
    if (get_prog(&prog, &map) != 0)
        return 1;
    /* 先建 socket：没有它的话，挂上程序也没有用处 */
    sock = socket(AF_XDP, SOCK_RAW | SOCK_CLOEXEC, 0);
    if (sock < 0)
        return fail("cannot open an AF_XDP socket", " (CAP_NET_RAW is needed)");
    /* 拿到 socket 的进程只能把它绑在这个接口上 */
    if (setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE, ifname, (socklen_t)strlen(ifname)) < 0)
        return fail("SO_BINDTODEVICE", "");
    link = xdp_prog_attach(prog, ifindex);
    if (link < 0) {
        fprintf(stderr, "xdp-load: cannot attach the program to %s: %s%s\n", ifname,
                strerror(errno), errno == EBUSY ? " (it has another XDP program)" : "");
        return 1;
    }
    /* link 也由 COMMAND 继承，它的所有后代都退出之后内核才取下程序 */
    if (pass_on("XSK_FDS", sock, map) < 0 || fcntl(link, F_SETFD, 0) < 0)
        return fail("cannot pass on the socket", "");
    return run(command);
}

int main(int argc, char **argv)
{
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(stdout);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "prog"))
        return cmd_prog(argv + 2);
    if (argc >= 4 && !strcmp(argv[1], "attach"))
        return cmd_attach(argv[2], argv + 3);
    usage(stderr);
    return 2;
}
