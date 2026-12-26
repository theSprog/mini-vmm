/* tools/guest/udpwho.c — UDP 服务端：把每个数据报送回去，前面加上发送者的地址
 *
 * 用法：udpwho PORT
 * 收到 TEXT，回答 "CLIENT-ADDRESS:PORT TEXT"，直到被杀掉。
 *
 * BusyBox 的 udpsvd 做不了这件事：它为每个客户端派生一个进程，把当时的 socket 连同里面排着的、别的
 * 客户端发来的数据报一起交给它，几个客户端同时发问时，后面几个得不到回答。
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>

int main(int argc, char **argv)
{
    static char text[2048], answer[sizeof(text) + 64];
    struct sockaddr_in addr = { .sin_family = AF_INET };
    int fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (argc != 2) {
        fprintf(stderr, "usage: udpwho PORT\n");
        return 2;
    }
    addr.sin_port = htons((uint16_t)atoi(argv[1]));
    if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        perror("udpwho");
        return 1;
    }
    for (;;) {
        struct sockaddr_in from;
        socklen_t len = sizeof(from);
        ssize_t n = recvfrom(fd, text, sizeof(text), 0, (struct sockaddr *)&from, &len);

        if (n < 0)
            continue;       /* ICMP 错误说的是以前某个客户端，和下一个无关 */
        n = snprintf(answer, sizeof(answer), "CLIENT-%s:%u %.*s", inet_ntoa(from.sin_addr),
                     ntohs(from.sin_port), (int)n, text);
        sendto(fd, answer, (size_t)n, 0, (struct sockaddr *)&from, len);
    }
}
