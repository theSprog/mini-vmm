/* src/net/rss_load_main.c — build/rss-load：替没有 CAP_BPF 的 VMM 装好 RSS 程序 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vmm.h"
#include "net/rss_steer.h"

static void usage(FILE *f)
{
    fputs("Usage: rss-load COMMAND [ARG...]\n"
          "\n"
          "Load the eBPF program that a virtio-net device with rss=on needs in the TAP, then\n"
          "run COMMAND with the program and its map as open files. Needs CAP_BPF in the\n"
          "initial user namespace; COMMAND does not. The environment variable RSS_FDS holds\n"
          "the value for the rss-fds= property of --netdev. One netdev needs one program.\n"
          "\n"
          "EXAMPLE\n"
          "  # load as root, run the VMM as an ordinary user\n"
          "  # build/rss-load sh -c 'exec setpriv --reuid=1000 --regid=1000 --init-groups \\\n"
          "      build/vmm --netdev tap,id=n0,ifname=tap0,queues=4,rss-fds=$RSS_FDS ...'\n", f);
}

static char verifier_log[1 << 20];

int main(int argc, char **argv)
{
    int prog, map;
    char v[32];

    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(stdout);
        return 0;
    }
    if (argc < 2 || argv[1][0] == '-') {
        usage(stderr);
        return 2;
    }
    if (rss_steer_load(&prog, &map, verifier_log, sizeof(verifier_log)) != VMM_OK) {
        fprintf(stderr, "rss-load: cannot load the program: %s%s\n", strerror(errno),
                errno == EPERM ? " (CAP_BPF is needed)" : "");
        fputs(verifier_log, stderr);
        return 1;
    }
    /* bpf() 给的 fd 总是带 O_CLOEXEC */
    prog = dup(prog);
    map = dup(map);
    snprintf(v, sizeof(v), "%d:%d", prog, map);
    if (prog < 0 || map < 0 || setenv("RSS_FDS", v, 1) < 0) {
        fprintf(stderr, "rss-load: %s\n", strerror(errno));
        return 1;
    }
    execvp(argv[1], argv + 1);
    fprintf(stderr, "rss-load: %s: %s\n", argv[1], strerror(errno));
    return 127;
}
