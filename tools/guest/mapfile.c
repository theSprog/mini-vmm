/* tools/guest/mapfile.c — 在 guest 里经 MAP_SHARED 映射读写一个文件
 *
 * 共享文件系统的读写和映射走两条路：read、write 每次都有机会向 host 核对，映射
 * 好的页面直接由 guest 的页缓存提供。BusyBox 没有写映射或盯着映射看的 applet。
 *
 * 用法：mapfile write FILE TEXT          把 TEXT 写进映射的开头并 msync
 *       mapfile store FILE TEXT          同上，但不 msync：只有几条 store 指令
 *       mapfile wait FILE TEXT SECONDS [nostat]
 *         打印映射开头和 TEXT 等长的内容，等它变成 TEXT 后再打印一次；到时间还
 *         没变，打印 stale 并返回 3。每次查看之前 fstat 一次，内核借此发现文件变
 *         了；nostat 不这样做，用来观察只看映射时的结果
 *       mapfile todisk FILE DISK
 *       mapfile fromdisk FILE DISK
 *         在 DISK 开头和 FILE 之间拷贝整个文件，FILE 这边用映射，DISK 用 O_DIRECT，
 *         于是磁盘的 DMA 直接发生在映射的那些页上。FILE 的大小是 512 的倍数
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int wait_for(int fd, const volatile char *map, const char *text, int seconds, int use_stat)
{
    time_t end = time(NULL) + seconds;
    size_t len = strlen(text);
    int first = 1;
    char seen[256];
    struct stat st;

    for (;;) {
        size_t i;

        if (use_stat && fstat(fd, &st) != 0) {
            perror("fstat");
            return 1;
        }
        for (i = 0; i < len; i++)
            seen[i] = map[i];
        if (first || !memcmp(seen, text, len)) {
            printf("mapped %.*s\n", (int)len, seen);
            fflush(stdout);
        }
        if (!memcmp(seen, text, len))
            return 0;
        first = 0;
        if (time(NULL) >= end) {
            printf("stale %.*s\n", (int)len, seen);
            return 3;
        }
        usleep(50000);
    }
}

/* 映射 path 的整个文件，长度放进 *len */
static char *map_all(const char *path, size_t *len)
{
    int fd = open(path, O_RDWR);
    struct stat st;
    char *map;

    if (fd < 0 || fstat(fd, &st) != 0) {
        perror(path);
        return NULL;
    }
    *len = (size_t)st.st_size;
    map = mmap(NULL, *len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        perror("mmap");
        return NULL;
    }
    return map;
}

static int disk_copy(const char *path, const char *disk, int to_disk)
{
    size_t len = 0, done = 0;
    char *map = map_all(path, &len);
    int fd = open(disk, O_RDWR | O_DIRECT);
    ssize_t n;

    if (fd < 0)
        perror(disk);
    if (!map || fd < 0)
        return 1;
    while (done < len) {
        n = to_disk ? write(fd, map + done, len - done) : read(fd, map + done, len - done);
        if (n <= 0) {
            perror(to_disk ? "write" : "read");
            return 1;
        }
        done += (size_t)n;
    }
    if (fsync(fd) != 0 || msync(map, len, MS_SYNC) != 0) {
        perror("sync");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int sync = argc == 4 && !strcmp(argv[1], "write");
    int writing = sync || (argc == 4 && !strcmp(argv[1], "store")), fd;
    size_t len = argc > 3 ? strlen(argv[3]) : 0;
    char *map;

    if (argc == 4 && (!strcmp(argv[1], "todisk") || !strcmp(argv[1], "fromdisk")))
        return disk_copy(argv[2], argv[3], argv[1][0] == 't');
    if (!writing && (argc < 5 || argc > 6 || strcmp(argv[1], "wait") ||
                     (argc == 6 && strcmp(argv[5], "nostat")))) {
        fprintf(stderr, "usage: mapfile write|store FILE TEXT | mapfile wait FILE TEXT SECONDS [nostat] | "
                "mapfile todisk|fromdisk FILE DISK\n");
        return 2;
    }
    if (len == 0 || len > 256) {
        fprintf(stderr, "TEXT must be 1 to 256 bytes\n");
        return 2;
    }
    fd = open(argv[2], writing ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        perror(argv[2]);
        return 1;
    }
    map = mmap(NULL, len, writing ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    if (!writing)
        return wait_for(fd, map, argv[3], atoi(argv[4]), argc == 5);
    memcpy(map, argv[3], len);
    if (sync && msync(map, len, MS_SYNC) != 0) {
        perror("msync");
        return 1;
    }
    return 0;
}
