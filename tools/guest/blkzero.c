/* tools/guest/blkzero.c — 在 guest 里清零块设备的一段，走块层的 write zeroes
 *
 * BusyBox 没有能发 REQ_OP_WRITE_ZEROES 的 applet（blkdiscard 没有 -z，fallocate
 * 没有 --zero-range）。块设备上的 fallocate 由 block/fops.c 的 blkdev_fallocate
 * 转成它：ZERO_RANGE 带 NOUNMAP，要求保留分配；PUNCH_HOLE 允许设备释放空间。
 *
 * 用法：blkzero zero|punch DEVICE OFFSET LENGTH   （字节，须对齐逻辑块）
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int fd, mode = FALLOC_FL_KEEP_SIZE;

    if (argc != 5 || (strcmp(argv[1], "zero") && strcmp(argv[1], "punch"))) {
        fprintf(stderr, "usage: blkzero zero|punch DEVICE OFFSET LENGTH\n");
        return 2;
    }
    mode |= strcmp(argv[1], "zero") ? FALLOC_FL_PUNCH_HOLE : FALLOC_FL_ZERO_RANGE;
    fd = open(argv[2], O_RDWR);
    if (fd < 0 || fallocate(fd, mode, strtoll(argv[3], NULL, 0), strtoll(argv[4], NULL, 0)) ||
        fsync(fd)) {
        perror(argv[2]);
        return 1;
    }
    return 0;
}
