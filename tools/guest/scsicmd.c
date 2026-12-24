/* tools/guest/scsicmd.c — 在 guest 里向 SCSI 设备发一条自己写的命令，或者复位它
 *
 * 走 SG_IO，命令和结果都不经过 sd 驱动，所以能看到设备原样的回答，也能发 sd 不会发的
 * 命令。BusyBox 没有对应的 applet（发行版里是 sg_raw 和 sg_reset）。
 *
 * 用法：
 *   scsicmd DEVICE LEN CDB...    CDB 逐个字节写成十六进制，最多收 LEN 字节的数据
 *   scsicmd DEVICE reset         LOGICAL UNIT RESET，由 SCSI 控制器的驱动发出
 *
 * 输出一行 "status S sense K/ASC/ASCQ len N"，再把数据按每行 16 字节打印成十六进制和
 * 字符。命令送到了设备就返回 0，不管 status 是什么。
 */
#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <scsi/sg.h>

/* 失败时不换成范围更大的复位。glibc 的头文件里没有，取值来自内核的 include/scsi/sg.h */
#ifndef SG_SCSI_RESET_NO_ESCALATE
#define SG_SCSI_RESET_NO_ESCALATE 0x100
#endif

static void dump(const unsigned char *p, int len)
{
    int i, j;

    for (i = 0; i < len; i += 16) {
        printf("%04x ", i);
        for (j = i; j < i + 16; j++)
            printf(j < len ? " %02x" : "   ", j < len ? p[j] : 0);
        printf("  ");
        for (j = i; j < i + 16 && j < len; j++)
            putchar(isprint(p[j]) ? p[j] : '.');
        putchar('\n');
    }
}

int main(int argc, char **argv)
{
    static unsigned char data[65536];
    unsigned char cdb[16], sense[32] = { 0 };
    struct sg_io_hdr h = {
        .interface_id = 'S', .dxfer_direction = SG_DXFER_NONE, .cmdp = cdb,
        .sbp = sense, .mx_sb_len = sizeof(sense), .dxferp = data, .timeout = 20000,
    };
    int fd, i, how = SG_SCSI_RESET_DEVICE | SG_SCSI_RESET_NO_ESCALATE;
    const int reset = argc == 3 && !strcmp(argv[2], "reset");
    const long len = argc > 2 ? strtol(argv[2], NULL, 0) : 0;

    if (!reset && (argc < 4 || argc > 3 + 16 || len < 0 || len > (long)sizeof(data))) {
        fprintf(stderr, "usage: scsicmd DEVICE LEN CDB...\n       scsicmd DEVICE reset\n");
        return 2;
    }
    fd = open(argv[1], O_RDWR | O_NONBLOCK);
    if (fd < 0 && !reset)
        fd = open(argv[1], O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        perror(argv[1]);
        return 1;
    }
    if (reset) {
        if (ioctl(fd, SG_SCSI_RESET, &how) < 0) {
            perror("SG_SCSI_RESET");
            return 1;
        }
        puts("reset done");
        return 0;
    }
    for (i = 3; i < argc; i++)
        cdb[i - 3] = (unsigned char)strtol(argv[i], NULL, 16);
    h.cmd_len = (unsigned char)(argc - 3);
    if (len) {
        h.dxfer_direction = SG_DXFER_FROM_DEV;
        h.dxfer_len = (unsigned)len;
    }
    if (ioctl(fd, SG_IO, &h) < 0) {
        perror("SG_IO");
        return 1;
    }
    if (h.host_status) {
        printf("not delivered: host status %u\n", h.host_status);
        return 1;
    }
    printf("status %u sense %x/%02x/%02x len %d\n", h.status, sense[2], sense[12], sense[13],
           (int)len - h.resid);
    dump(data, (int)len - h.resid);
    return 0;
}
